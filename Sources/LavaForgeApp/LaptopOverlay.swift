import Foundation
import LavaForgeCore
import LavaUI
import Observation

/// Decoded snapshot of one PLC controller returned by `ForgeEngine.PlcAction`.
struct PLCControllerSnapshot: Identifiable, Equatable {
    var id: String
    var name: String
    var running: Bool
    var powered: Bool
    var status: String
    var scanCount: Int
    var lastSteps: Int
    var source: String
    var diagnostics: String
    var console: [String]
}

/// Decoded live device (gate or turbine) shown in the Laptop's Connected Devices sidebar.
struct PLCDeviceSnapshot: Identifiable, Equatable {
    var id: String { "\(kind):\(constructId):\(partId)" }
    var kind: String
    var partId: Int
    var constructId: Int
    var name: String
    var value: String
    var snippet: String
}

/// Client-side UI state for the engineer's in-game Laptop PLC IDE.
@Observable
final class LaptopState {
    var controllers: [PLCControllerSnapshot] = []
    var devices: [PLCDeviceSnapshot] = []
    var activeControllerId: String = "laptop"
    var source: String = """
    VAR_GLOBAL
        scans : INT := 0;
    END_VAR

    PROGRAM Main
    VAR
        made, used : REAL;
    END_VAR
        scans := scans + 1;
        made := POWER_MADE();
        used := POWER_USED();
        IF scans MOD 10 = 1 THEN
            PRINT_REAL(made);
        END_IF;
    END_PROGRAM
    """
    var compilerReady: Bool = true
    var powerMadeWatts: Double = 0
    var powerUsedWatts: Double = 0
    var busy: Bool = false
    var lastError: String?

    var activeController: PLCControllerSnapshot? {
        controllers.first(where: { $0.id == activeControllerId }) ?? controllers.first
    }

    func selectController(_ id: String) {
        activeControllerId = id
        if let ctrl = controllers.first(where: { $0.id == id }) {
            source = ctrl.source
        }
    }

    func applySnapshotJSON(_ json: String, adoptSource: Bool) {
        guard let data = json.data(using: .utf8),
              let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any]
        else {
            lastError = "Invalid PLC status response"
            return
        }

        compilerReady = (obj["compilerReady"] as? Bool) ?? true
        powerMadeWatts = (obj["powerMadeWatts"] as? NSNumber)?.doubleValue ?? 0
        powerUsedWatts = (obj["powerUsedWatts"] as? NSNumber)?.doubleValue ?? 0
        lastError = obj["error"] as? String

        if let rawControllers = obj["controllers"] as? [[String: Any]] {
            controllers = rawControllers.compactMap { c in
                guard let id = c["id"] as? String else { return nil }
                return PLCControllerSnapshot(
                    id: id,
                    name: (c["name"] as? String) ?? id,
                    running: (c["running"] as? Bool) ?? false,
                    powered: (c["powered"] as? Bool) ?? true,
                    status: (c["status"] as? String) ?? "STOPPED",
                    scanCount: (c["scanCount"] as? Int) ?? 0,
                    lastSteps: (c["lastSteps"] as? Int) ?? 0,
                    source: (c["source"] as? String) ?? "",
                    diagnostics: (c["diagnostics"] as? String) ?? "",
                    console: (c["console"] as? [String]) ?? []
                )
            }
        }

        if let rawDevices = obj["devices"] as? [[String: Any]] {
            devices = rawDevices.compactMap { d in
                guard let kind = d["kind"] as? String,
                      let partId = d["partId"] as? Int,
                      let constructId = d["constructId"] as? Int
                else { return nil }
                return PLCDeviceSnapshot(
                    kind: kind,
                    partId: partId,
                    constructId: constructId,
                    name: (d["name"] as? String) ?? "Part #\(partId)",
                    value: (d["value"] as? String) ?? "",
                    snippet: (d["snippet"] as? String) ?? ""
                )
            }
        }

        if let active = controllers.first(where: { $0.id == activeControllerId }) {
            if adoptSource && !active.source.isEmpty {
                source = active.source
            }
        } else if let first = controllers.first {
            activeControllerId = first.id
            if adoptSource && !first.source.isEmpty {
                source = first.source
            }
        }
    }
}

/// In-game Laptop PLC IDE overlay built with LavaUI's `EditorView`.
///
/// Decoupled from `ForgeSession` via callbacks so it can move directly into
/// standalone `LavaForgeEngine` once `canvas/` is integrated.
struct LaptopOverlay: View {
    @Bindable var state: LaptopState
    let onDeploy: () -> Void
    let onStop: () -> Void
    let onRefresh: () -> Void
    let onClearConsole: () -> Void
    let onClose: () -> Void

    private static func makeCodeStyle() -> CodeStyle {
        var s = CodeStyle()
        s.text = Color(r: 0.90, g: 0.92, b: 0.95)
        s.gutterText = Color(r: 0.48, g: 0.52, b: 0.60)
        s.gutterBackground = Color(r: 0.08, g: 0.09, b: 0.12)
        s.currentLine = Color(r: 0.16, g: 0.19, b: 0.25).opacity(0.65)
        s.palette = [
            Color(r: 0.78, g: 0.54, b: 0.96), // 0: keywords
            Color(r: 0.38, g: 0.80, b: 0.92), // 1: types
            Color(r: 0.95, g: 0.78, b: 0.40), // 2: builtins
            Color(r: 0.92, g: 0.62, b: 0.38), // 3: numbers
            Color(r: 0.56, g: 0.85, b: 0.52), // 4: strings
            Color(r: 0.48, g: 0.54, b: 0.60), // 5: comments
        ]
        return s
    }

    private static let stRules: [HighlightRule] = [
        HighlightRule(
            pattern: "\\b(PROGRAM|END_PROGRAM|FUNCTION|END_FUNCTION|VAR|VAR_INPUT|VAR_GLOBAL|VAR_EXTERNAL|END_VAR|IF|THEN|ELSIF|ELSE|END_IF|WHILE|DO|END_WHILE|REPEAT|UNTIL|END_REPEAT|FOR|TO|BY|END_FOR|RETURN|EXIT|AND|OR|XOR|NOT|MOD|TRUE|FALSE|QUALIFIED|REMOTE)\\b",
            styleIndex: 0, priority: 2
        ),
        HighlightRule(
            pattern: "\\b(BOOL|INT|DINT|REAL)\\b",
            styleIndex: 1, priority: 2
        ),
        HighlightRule(
            pattern: "\\b(PRINT_INT|PRINT_REAL|PRINT_BOOL|TICKS_MS|POWER_MADE|POWER_USED|TURBINE_FLOW|TURBINE_HEAD|GATE_OPEN|SET_GATE|SET_TURBINE|SET_PUMP|TANK_LEVEL|WATER_DEPTH|PUBLISH_REAL|PUBLISH_BOOL|VALUE_OR|HOLD_LAST|IS_GOOD|IS_BAD|IS_UNCERTAIN|QUALITY_OF|WITH_QUALITY|ABS|MIN|MAX|SQRT)\\b",
            styleIndex: 2, priority: 3
        ),
        HighlightRule(pattern: "\\b[0-9]+(\\.[0-9]+)?\\b", styleIndex: 3, priority: 1),
        HighlightRule(pattern: "'[^']*'", styleIndex: 4, priority: 4),
        HighlightRule(pattern: "//.*$", styleIndex: 5, priority: 5),
        HighlightRule(pattern: "\\(\\*.*\\*\\)", styleIndex: 5, priority: 5),
    ]

    var body: some View {
        let ctrl = state.activeController
        let isRunning = ctrl?.running ?? false
        let isPowered = ctrl?.powered ?? true
        let statusLabel = ctrl?.status ?? "STOPPED"
        let statusColor: Color = !isPowered
            ? Color(r: 0.92, g: 0.62, b: 0.24)
            : (isRunning
                ? Color(r: 0.28, g: 0.82, b: 0.46)
                : (statusLabel.hasPrefix("FAULT") || statusLabel.hasPrefix("COMPILE")
                    ? Color(r: 0.92, g: 0.34, b: 0.32)
                    : Theme.current.textSecondary))
        let errorDecorations = Self.parseDecorations(diagnostics: ctrl?.diagnostics ?? "", in: state.source)

        let titleFont = FontStore.default.map { FontStore.derived(from: $0, pixelSize: 13.5) }
        let bodyFont = FontStore.default.map { FontStore.derived(from: $0, pixelSize: 12) }
        let smallFont = FontStore.default.map { FontStore.derived(from: $0, pixelSize: 11) }
        let microFont = FontStore.default.map { FontStore.derived(from: $0, pixelSize: 10) }

        let tabBtn = ButtonStyle(
            background: Color(r: 0.16, g: 0.18, b: 0.23),
            hover: Color(r: 0.22, g: 0.25, b: 0.32),
            foreground: Theme.current.textPrimary,
            cornerRadius: 4,
            padding: 5
        )
        let tabActive = ButtonStyle(
            background: Theme.current.accent,
            hover: Theme.current.accent,
            foreground: Color(r: 1, g: 1, b: 1),
            cornerRadius: 4,
            padding: 5
        )
        let runBtn = ButtonStyle(
            background: Color(r: 0.16, g: 0.56, b: 0.30),
            hover: Color(r: 0.20, g: 0.66, b: 0.36),
            foreground: Color(r: 1, g: 1, b: 1),
            cornerRadius: 5,
            padding: 5
        )
        let stopBtn = ButtonStyle(
            background: Color(r: 0.64, g: 0.22, b: 0.22),
            hover: Color(r: 0.76, g: 0.28, b: 0.28),
            foreground: Color(r: 1, g: 1, b: 1),
            cornerRadius: 5,
            padding: 5
        )

        return VStack(spacing: 0) {
            // ── Header Bar ──────────────────────────────────────────────
            HStack(alignment: .center, spacing: 8) {
                Text("Engineer Laptop · PLC IDE", color: Theme.current.textPrimary, font: titleFont)

                Spacer()

                Button(state.busy ? "Compiling…" : "▶ Run", style: runBtn) {
                    onDeploy()
                }
                .agentId("plc-run")

                if isRunning {
                    Button("■ Stop", style: stopBtn) {
                        onStop()
                    }
                    .agentId("plc-stop")
                }

                Button("↻", style: tabBtn) {
                    onRefresh()
                }
                .agentId("plc-refresh")

                Button("✕", style: tabBtn) {
                    onClose()
                }
                .agentId("plc-close")
            }
            .padding(EdgeInsets(top: 8, leading: 12, bottom: 8, trailing: 12))
            .background(Color(r: 0.11, g: 0.13, b: 0.17))

            // A row of their own: beside the buttons, a running program's
            // counters pushed the close button out of a narrow viewport.
            HStack(alignment: .center, spacing: 8) {
                // Controller tabs
                HStack(spacing: 4) {
                    ForEach(state.controllers) { c in
                        let active = c.id == state.activeControllerId
                        let dot = !c.powered ? "⚡ " : (c.running ? "● " : "○ ")
                        Button(dot + c.name, style: active ? tabActive : tabBtn) {
                            state.selectController(c.id)
                        }
                    }
                }

                Spacer()

                // Live status badge
                Text(
                    isRunning
                        ? "\(statusLabel) · \(ctrl?.scanCount ?? 0) scans · \(ctrl?.lastSteps ?? 0) insns"
                        : statusLabel,
                    color: statusColor,
                    font: smallFont
                )
            }
            .padding(EdgeInsets(top: 0, leading: 12, bottom: 8, trailing: 12))
            .background(Color(r: 0.11, g: 0.13, b: 0.17))

            // ── Main Content: Editor + Console (left) | Hardware Sidebar (right) ──
            HStack(flexGrow: 1, spacing: 0) {
                // Left column: ST Code Editor + Console/Diagnostics
                VStack(flexGrow: 1, spacing: 0) {
                    EditorView(
                        text: $state.source,
                        rules: Self.stRules,
                        indentationFormat: EditorIndentationFormat(tabSize: 4, insertSpaces: true),
                        style: Self.makeCodeStyle(),
                        showLineNumbers: true,
                        visibleLines: 17,
                        decorations: errorDecorations,
                        onKey: { event in
                            if event.control && event.key == KeyCode.enter {
                                onDeploy()
                                return true
                            }
                            if event.key == KeyCode.escape {
                                onClose()
                                return true
                            }
                            return false
                        }
                    )
                    .frame(minHeight: 280)
                    .flexGrow(1)
                    .background(Color(r: 0.09, g: 0.10, b: 0.13))

                    // Bottom Console & Compiler Diagnostics
                    VStack(spacing: 4) {
                        HStack(alignment: .center, spacing: 8) {
                            Text("Console & Diagnostics", color: Theme.current.textSecondary, font: smallFont)
                            Spacer()
                            Button("Clear", style: tabBtn) {
                                onClearConsole()
                            }
                        }

                        ScrollView(.vertical) {
                            VStack(spacing: 2) {
                                if !state.compilerReady {
                                    Text("stc compiler not found — run ./scripts/prebuild-llvm-opt.sh",
                                         color: Color(r: 0.95, g: 0.55, b: 0.30), font: smallFont)
                                }
                                if let diag = ctrl?.diagnostics, !diag.isEmpty {
                                    Text(diag, color: Color(r: 0.95, g: 0.40, b: 0.38), font: smallFont)
                                } else if let err = state.lastError, !err.isEmpty {
                                    Text(err, color: Color(r: 0.95, g: 0.40, b: 0.38), font: smallFont)
                                }
                                let lines = ctrl?.console ?? []
                                if lines.isEmpty && (ctrl?.diagnostics.isEmpty ?? true) {
                                    Text("No console output yet. Press ▶ Run (or Ctrl+Enter) to compile via LLVM -O2 and start 10 Hz scan.",
                                         color: Theme.current.textSecondary, font: smallFont)
                                } else {
                                    ForEach(Array(lines.enumerated()), id: \.offset) { _, line in
                                        Text(line, color: Color(r: 0.78, g: 0.92, b: 0.80), font: smallFont)
                                    }
                                }
                            }
                        }
                        .frame(height: .pt(110))
                    }
                    .padding(EdgeInsets(top: 6, leading: 10, bottom: 8, trailing: 10))
                    .background(Color(r: 0.07, g: 0.08, b: 0.11))
                }
                .frame(width: .pt(580))
                .flexShrink(1)

                // Right column: Connected Devices & Quick API Reference
                VStack(spacing: 10) {
                    VStack(spacing: 3) {
                        Text("POWER GRID", color: Theme.current.textSecondary, font: microFont)
                        Text(
                            String(format: "%.2f kW made · %.2f kW used",
                                   state.powerMadeWatts / 1000.0, state.powerUsedWatts / 1000.0),
                            color: Color(r: 0.50, g: 0.86, b: 0.96),
                            font: bodyFont
                        )
                    }

                    VStack(spacing: 4) {
                        Text("CONNECTED DEVICES (click to insert)", color: Theme.current.textSecondary, font: microFont)
                        ScrollView(.vertical) {
                            VStack(spacing: 4) {
                                if state.devices.isEmpty {
                                    Text("Place Sluice Gates or Turbines in Build mode to control them here.",
                                         color: Theme.current.textSecondary, font: smallFont)
                                } else {
                                    ForEach(state.devices) { dev in
                                        // Two lines, which a Button's one label cannot draw.
                                        VStack(spacing: 2, onClick: { insertSnippet(dev.snippet) }) {
                                            Text(dev.name, color: tabBtn.foreground, font: bodyFont)
                                            Text(dev.value, color: Theme.current.textSecondary, font: smallFont)
                                        }
                                        .padding(EdgeInsets(top: 5, leading: 8, bottom: 5, trailing: 8))
                                        .background(tabBtn.background)
                                        .hoverBackground(tabBtn.hover)
                                        .cornerRadius(tabBtn.cornerRadius)
                                        .agentId("plc-device-\(dev.id)")
                                    }
                                }
                            }
                        }
                        .frame(height: .pt(200))
                    }

                    VStack(spacing: 3) {
                        Text("BUILTINS (ST)", color: Theme.current.textSecondary, font: microFont)
                        Text("POWER_MADE() / POWER_USED()", color: Theme.current.textSecondary, font: microFont)
                        Text("TURBINE_HEAD(id) / TURBINE_FLOW(id)", color: Theme.current.textSecondary, font: microFont)
                        Text("GATE_OPEN(id) / SET_GATE(id, 0..1)", color: Theme.current.textSecondary, font: microFont)
                        Text("SET_TURBINE(id, TRUE|FALSE)", color: Theme.current.textSecondary, font: microFont)
                        Text("SET_PUMP(id, TRUE|FALSE)", color: Theme.current.textSecondary, font: microFont)
                        Text("TANK_LEVEL(id) / WATER_DEPTH(id)", color: Theme.current.textSecondary, font: microFont)
                        Text("PUBLISH_REAL(ch, v) / REMOTE('ch1')", color: Theme.current.textSecondary, font: microFont)
                        Text("VALUE_OR(q, fallback) / IS_BAD(q)", color: Theme.current.textSecondary, font: microFont)
                    }
                    Spacer()
                }
                .padding(EdgeInsets(top: 10, leading: 10, bottom: 10, trailing: 10))
                .frame(width: .pt(240))
                .background(Color(r: 0.10, g: 0.11, b: 0.15))
            }
        }
        // As wide as its columns, 820, or as the viewport where that is
        // narrower: a width set here would stop the overlay narrowing it.
        .frame(height: .pt(540))
        .background(Color(r: 0.09, g: 0.10, b: 0.13))
        .cornerRadius(8)
        .border(Theme.current.accent.opacity(0.65), width: 1.5)
    }

    private func insertSnippet(_ snippet: String) {
        if let range = state.source.range(of: "END_PROGRAM", options: .caseInsensitive) {
            state.source.insert(contentsOf: "    \(snippet)\n", at: range.lowerBound)
        } else {
            state.source += "\n    \(snippet)\n"
        }
    }

    /// Parses `program.st:<line>:<col>: error|warning: <msg>` compiler diagnostics into
    /// `EditorDecoration` underlines + gutter icons.
    private static func parseDecorations(diagnostics: String, in text: String) -> [EditorDecoration] {
        guard !diagnostics.isEmpty else { return [] }
        // Build 1-based line -> character offset table.
        var lineStarts: [Int] = [0]
        var offset = 0
        for ch in text {
            offset += 1
            if ch == "\n" { lineStarts.append(offset) }
        }
        let totalChars = offset
        var out: [EditorDecoration] = []

        for rawLine in diagnostics.split(separator: "\n") {
            let parts = rawLine.split(separator: ":", maxSplits: 4, omittingEmptySubsequences: false)
            guard parts.count >= 4,
                  let lineNum = Int(parts[1].trimmingCharacters(in: .whitespaces)),
                  lineNum >= 1, lineNum <= lineStarts.count
            else { continue }

            let colNum = max(1, Int(parts[2].trimmingCharacters(in: .whitespaces)) ?? 1)
            let kind = parts[3].trimmingCharacters(in: .whitespaces).lowercased()
            let severity: DiagnosticSeverity = kind.contains("warning") ? .warning : .error
            let msg = parts.count >= 5 ? String(parts[4]).trimmingCharacters(in: .whitespaces) : String(rawLine)

            let lineStart = lineStarts[lineNum - 1]
            let lineEnd = lineNum < lineStarts.count ? max(lineStart, lineStarts[lineNum] - 1) : totalChars
            let start = min(lineEnd, lineStart + max(0, colNum - 1))
            let end = min(totalChars, max(start + 1, lineEnd))
            guard start < end else { continue }
            out.append(EditorDecoration(range: start..<end, severity: severity, underline: .wavy, message: msg))
        }
        return out
    }
}
