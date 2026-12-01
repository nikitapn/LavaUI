import LavaUIGuest
import SwiftTestProtocol

/// Interactive Swift Test Runner tab (`view.wasm`).
///
/// Renders snapshots streamed from `model.wasm` (which runs either locally
/// inside LavaEditor or remotely on LavaEditorHost over NPRPC).
struct SwiftTestRunnerView: View {
    let bold: UIFont
    let connected: Bool
    let snapshot: RunnerSnapshot

    @State private var filter = ""
    @State private var expanded: Set<String> = []
    @State private var showLog = false

    private var theme: Theme { Theme.current }

    private var passedColor: Color {
        let t = theme.textPrimary
        return Color(r: 0.22 * 0.8 + t.r * 0.2, g: 0.76 * 0.8 + t.g * 0.2, b: 0.42 * 0.8 + t.b * 0.2)
    }

    private var failedColor: Color {
        let t = theme.textPrimary
        return Color(r: 0.90 * 0.8 + t.r * 0.2, g: 0.26 * 0.8 + t.g * 0.2, b: 0.26 * 0.8 + t.b * 0.2)
    }

    private var runningColor: Color {
        let t = theme.textPrimary
        return Color(r: 0.92 * 0.8 + t.r * 0.2, g: 0.68 * 0.8 + t.g * 0.2, b: 0.22 * 0.8 + t.b * 0.2)
    }

    var body: some View {
        let query = filter.lowercased()
        let shown = snapshot.tests.filter {
            query.isEmpty || $0.id.lowercased().contains(query)
        }
        let passedCount = snapshot.tests.filter { $0.status == .passed }.count
        let failedCount = snapshot.tests.filter { $0.status == .failed }.count
        let workspaceName = Self.baseName(snapshot.workspaceRoot)

        return VStack(spacing: 8) {
            // Header
            HStack(spacing: 8) {
                Text("Swift Test Runner", color: theme.textPrimary, lineLimit: 1).font(bold)
                if !workspaceName.isEmpty {
                    Text("· \(workspaceName)", color: theme.textSecondary, lineLimit: 1)
                }
                Spacer()
                if !snapshot.tests.isEmpty {
                    Text("\(passedCount) passed", color: passedCount > 0 ? passedColor : theme.textSecondary,
                         lineLimit: 1)
                    if failedCount > 0 {
                        Text("· \(failedCount) failed", color: failedColor, lineLimit: 1).font(bold)
                    }
                    Text("/ \(snapshot.tests.count)", color: theme.textMuted, lineLimit: 1)
                }
            }
            .flexShrink(0)

            // Toolbar
            HStack(spacing: 8) {
                Button("Refresh", isEnabled: connected && !snapshot.busy) {
                    GuestChannel.send(ViewToModel.discover)
                }
                Button("Run All", isEnabled: connected && !snapshot.busy && !shown.isEmpty) {
                    GuestChannel.send(ViewToModel.runAll(filter: filter))
                }
                Button("Cancel", isEnabled: connected && snapshot.busy) {
                    GuestChannel.send(ViewToModel.cancel)
                }
                Spacer()
                Text(connected ? snapshot.phase : "Starting model…",
                     color: snapshot.busy ? runningColor : theme.textSecondary, lineLimit: 1)
            }
            .flexShrink(0)

            TextField(text: $filter, placeholder: "Filter tests (suite or name)…")
                .flexShrink(0)

            if !snapshot.error.isEmpty {
                VStack(spacing: 4) {
                    Text(snapshot.error, color: failedColor)
                }
                .padding(8)
                .background(theme.panel)
                .cornerRadius(theme.cornerRadius)
                .flexShrink(0)
            }

            // Test list
            if !connected {
                VStack(spacing: 4) {
                    Text("Waiting for extension model…", color: theme.textSecondary)
                }
                .padding(12)
                .flexGrow(1)
            } else if shown.isEmpty {
                VStack(spacing: 4) {
                    Text(snapshot.tests.isEmpty
                         ? (snapshot.busy ? "Building & listing SwiftPM tests…" : "No tests discovered yet.")
                         : "No tests match \"\(filter)\".",
                         color: theme.textSecondary)
                }
                .padding(12)
                .flexGrow(1)
            } else {
                ScrollView(.vertical) {
                    VStack(spacing: 4) {
                        ForEach(shown, id: \.id) { test in
                            testRow(test)
                        }
                    }
                    .padding(.vertical, 4)
                }
                .flexGrow(1)
            }

            if !snapshot.logTail.isEmpty {
                VStack(spacing: 4) {
                    HStack(spacing: 6) {
                        Text((showLog ? "▾ " : "▸ ") + "Build & test log",
                             color: theme.textSecondary, lineLimit: 1, onClick: { showLog.toggle() })
                            .font(bold)
                        Spacer()
                    }
                    if showLog {
                        Text(snapshot.logTail, color: theme.textMuted)
                            .padding(8)
                            .background(theme.inset)
                            .cornerRadius(theme.cornerRadius)
                    }
                }
                .flexShrink(0)
            }
        }
        .padding(12)
        .background(theme.background)
    }

    private func testRow(_ test: TestEntry) -> some View {
        let isExpanded = expanded.contains(test.id)
        let (icon, iconColor) = statusVisual(test.status)
        return VStack(spacing: 3) {
            HStack(spacing: 8) {
                Text(icon, color: iconColor, lineLimit: 1).font(bold)
                Text(test.name, color: test.status == .failed ? failedColor : theme.textPrimary,
                     lineLimit: 1, onClick: {
                         if isExpanded { expanded.remove(test.id) } else { expanded.insert(test.id) }
                     })
                Text(test.suite, color: theme.textMuted, lineLimit: 1)
                Spacer()
                if !test.duration.isEmpty {
                    Text(test.duration, color: theme.textSecondary, lineLimit: 1)
                }
                if test.status == .failed {
                    Button("Go to", isEnabled: connected) {
                        GuestChannel.send(ViewToModel.openFailure(id: test.id))
                    }
                }
                Button("Run", isEnabled: connected && !snapshot.busy) {
                    GuestChannel.send(ViewToModel.runOne(id: test.id))
                }
            }
            if isExpanded && !test.output.isEmpty {
                Text(test.output, color: theme.textSecondary)
                    .padding(.leading, 20)
                    .padding(.vertical, 4)
            }
        }
        .padding(.horizontal, 8)
        .padding(.vertical, 4)
        .background(theme.panel)
        .cornerRadius(theme.cornerRadius)
    }

    private func statusVisual(_ status: TestStatus) -> (String, Color) {
        switch status {
        case .idle: ("○", theme.textMuted)
        case .running: ("◌", runningColor)
        case .passed: ("✓", passedColor)
        case .failed: ("✗", failedColor)
        case .skipped: ("–", theme.textSecondary)
        }
    }

    private static func baseName(_ path: String) -> String {
        guard !path.isEmpty else { return "" }
        var s = path[...]
        while s.count > 1 && s.last == "/" { s = s.dropLast() }
        if let slash = s.lastIndex(of: "/") {
            return String(s[s.index(after: slash)...])
        }
        return String(s)
    }
}
