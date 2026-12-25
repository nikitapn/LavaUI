import Foundation
import LavaForgeCore
import LavaUI
import Observation

/// Client-side state for the 3D HMI Panel Builder overlay.
@Observable
final class HMIBuilderState {
    var panelId: String = ""
    var powered: Bool = true
    var layout: HMILayout = HMILayout()
    var availableGates: [PartRef] = []
    var availableTurbines: [PartRef] = []
    var selectedWidgetId: String?
    var statusMessage: String?

    func applyResponseJSON(_ json: String) {
        guard let data = json.data(using: .utf8),
              let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any]
        else { return }

        if let pid = obj["panelId"] as? String { panelId = pid }
        powered = (obj["powered"] as? Bool) ?? true
        if let g = obj["gates"] as? [String] { availableGates = g.compactMap(PartRef.init(label:)) }
        if let t = obj["turbines"] as? [String] { availableTurbines = t.compactMap(PartRef.init(label:)) }

        if let layoutStr = obj["layoutJson"] as? String,
           let lData = layoutStr.data(using: .utf8),
           let decoded = try? JSONDecoder().decode(HMILayout.self, from: lData)
        {
            layout = decoded
            if selectedWidgetId == nil || !layout.widgets.contains(where: { $0.id == selectedWidgetId }) {
                selectFirst()
            }
        }
    }

    /// Not EDIT, which there is little to do with.
    private func selectFirst() {
        selectedWidgetId = (layout.widgets.first { !$0.opensBuilder } ?? layout.widgets.first)?.id
    }

    func encodedLayoutJSON() -> String {
        guard let data = try? JSONEncoder().encode(layout),
              let str = String(data: data, encoding: .utf8)
        else { return "{}" }
        return str
    }

    func addWidget(_ widget: HMIWidget) {
        layout.widgets.append(widget)
        selectedWidgetId = widget.id
    }

    func removeSelected() {
        guard let id = selectedWidgetId else { return }
        layout.remove(id)
        selectFirst()
    }

    func nudgeSelected(dx: Float, dy: Float, dw: Float = 0, dh: Float = 0) {
        guard let id = selectedWidgetId,
              let idx = layout.widgets.firstIndex(where: { $0.id == id })
        else { return }
        var w = layout.widgets[idx]
        w.x = min(max(0, w.x + dx), HMILayout.width - 24)
        w.y = min(max(52, w.y + dy), HMILayout.height - 24)
        w.w = min(max(48, w.w + dw), HMILayout.width - w.x)
        w.h = min(max(28, w.h + dh), HMILayout.height - w.y)
        layout.widgets[idx] = w
    }
}

/// Interactive HMI Screen Builder overlay opened when clicking `EDIT` on a 3D `logic.hmi` panel.
struct HMIBuilderOverlay: View {
    @Bindable var state: HMIBuilderState
    let onSave: () -> Void
    let onReset: () -> Void
    let onClose: () -> Void

    var body: some View {
        let titleFont = FontStore.default.map { FontStore.derived(from: $0, pixelSize: 13.5) }
        let smallFont = FontStore.default.map { FontStore.derived(from: $0, pixelSize: 11) }
        let microFont = FontStore.default.map { FontStore.derived(from: $0, pixelSize: 10) }

        let btn = ButtonStyle(
            background: Color(r: 0.16, g: 0.19, b: 0.25),
            hover: Color(r: 0.22, g: 0.26, b: 0.34),
            foreground: Theme.current.textPrimary,
            cornerRadius: 4,
            padding: 5
        )
        let activeBtn = ButtonStyle(
            background: Theme.current.accent,
            hover: Theme.current.accent,
            foreground: Color(r: 1, g: 1, b: 1),
            cornerRadius: 4,
            padding: 5
        )
        let saveBtn = ButtonStyle(
            background: Color(r: 0.16, g: 0.56, b: 0.30),
            hover: Color(r: 0.20, g: 0.66, b: 0.36),
            foreground: Color(r: 1, g: 1, b: 1),
            cornerRadius: 5,
            padding: 5
        )
        let dangerBtn = ButtonStyle(
            background: Color(r: 0.64, g: 0.22, b: 0.22),
            hover: Color(r: 0.76, g: 0.28, b: 0.28),
            foreground: Color(r: 1, g: 1, b: 1),
            cornerRadius: 4,
            padding: 5
        )

        let selIndex = state.selectedWidgetId.flatMap { id in
            state.layout.widgets.firstIndex(where: { $0.id == id })
        }

        return VStack(spacing: 0) {
            // Header
            HStack(alignment: .center, spacing: 8) {
                Text("HMI Screen Builder · \(state.panelId)", color: Theme.current.textPrimary, font: titleFont)
                Spacer()
                Button("Reset Default", style: btn) { onReset() }
                Button("Save to 3D Panel", style: saveBtn) { onSave() }
                    .agentId("hmi-save")
                Button("✕", style: btn) { onClose() }
                    .agentId("hmi-close")
            }
            .padding(EdgeInsets(top: 8, leading: 12, bottom: 8, trailing: 12))
            .background(Color(r: 0.11, g: 0.13, b: 0.17))

            HStack(flexGrow: 1, spacing: 0) {
                // Left: Widget list
                VStack(spacing: 6) {
                    Text("PANEL TITLE", color: Theme.current.textSecondary, font: microFont)
                    TextField(
                        text: Binding(
                            get: { state.layout.title },
                            set: { state.layout.title = $0 }
                        ),
                        placeholder: "PLANT CONTROL HMI"
                    )
                        .frame(height: .pt(26))

                    Text("WIDGETS (\(state.layout.widgets.count))", color: Theme.current.textSecondary, font: microFont)
                    ScrollView(.vertical) {
                        VStack(spacing: 4) {
                            ForEach(state.layout.widgets) { w in
                                let isSel = w.id == state.selectedWidgetId
                                Button("[\(w.kind.rawValue.uppercased())] \(w.title)", style: isSel ? activeBtn : btn) {
                                    state.selectedWidgetId = w.id
                                }
                            }
                        }
                    }
                    .frame(height: .pt(270))
                    Spacer()
                }
                .padding(EdgeInsets(top: 10, leading: 10, bottom: 10, trailing: 10))
                .frame(width: .pt(250))
                .flexShrink(1)
                .background(Color(r: 0.09, g: 0.11, b: 0.14))

                // Middle: Selected widget properties & layout nudge
                VStack(spacing: 8) {
                    Text("SELECTED WIDGET", color: Theme.current.textSecondary, font: microFont)
                    if let idx = selIndex {
                        let w = state.layout.widgets[idx]
                        Text("Kind: \(w.kind.rawValue)  ·  Rect: (\(Int(w.x)), \(Int(w.y))) \(Int(w.w))×\(Int(w.h))",
                             color: Theme.current.textSecondary, font: smallFont)

                        TextField(
                            text: Binding(
                                get: { state.layout.widgets.indices.contains(idx) ? state.layout.widgets[idx].title : "" },
                                set: { if state.layout.widgets.indices.contains(idx) { state.layout.widgets[idx].title = $0 } }
                            ),
                            placeholder: "Widget label"
                        )
                        .frame(height: .pt(26))

                        HStack(spacing: 4) {
                            Text("Move:", color: Theme.current.textSecondary, font: smallFont)
                            Button("←", style: btn) { state.nudgeSelected(dx: -16, dy: 0) }
                            Button("→", style: btn) { state.nudgeSelected(dx: 16, dy: 0) }
                            Button("↑", style: btn) { state.nudgeSelected(dx: 0, dy: -16) }
                            Button("↓", style: btn) { state.nudgeSelected(dx: 0, dy: 16) }
                        }
                        HStack(spacing: 4) {
                            Text("Size:", color: Theme.current.textSecondary, font: smallFont)
                            Button("W-", style: btn) { state.nudgeSelected(dx: 0, dy: 0, dw: -16, dh: 0) }
                            Button("W+", style: btn) { state.nudgeSelected(dx: 0, dy: 0, dw: 16, dh: 0) }
                            Button("H-", style: btn) { state.nudgeSelected(dx: 0, dy: 0, dw: 0, dh: -12) }
                            Button("H+", style: btn) { state.nudgeSelected(dx: 0, dy: 0, dw: 0, dh: 12) }
                        }

                        if let channel = w.sendsOn {
                            Text("PLC programs read this as", color: Theme.current.textSecondary, font: smallFont)
                            Text("REMOTE('\(state.panelId).ch\(channel)')", color: Theme.current.textPrimary, font: smallFont)
                        }

                        if state.layout.canRemove(w.id) {
                            Button("Delete Widget", style: dangerBtn) {
                                state.removeSelected()
                            }
                            .agentId("hmi-delete")
                        } else {
                            Text("EDIT stays: it opens this builder.",
                                 color: Theme.current.textSecondary, font: smallFont)
                        }
                    } else {
                        Text("Select a widget on the left or add one on the right.",
                             color: Theme.current.textSecondary, font: smallFont)
                    }

                    if let msg = state.statusMessage {
                        Text(msg, color: Color(r: 0.40, g: 0.88, b: 0.56), font: smallFont)
                    }
                    Spacer()
                }
                .padding(EdgeInsets(top: 10, leading: 12, bottom: 10, trailing: 12))
                .frame(width: .pt(300), minWidth: 225)
                // Gives way first, down to its rows of buttons: the columns
                // beside it are lists of labels, which wrap when narrowed.
                .flexShrink(20)
                .background(Color(r: 0.08, g: 0.09, b: 0.12))

                // Right: Add Widget Palette
                VStack(spacing: 6) {
                    Text("ADD WIDGET", color: Theme.current.textSecondary, font: microFont)
                    ScrollView(.vertical) {
                        VStack(spacing: 5) {
                            Button("+ Power Made Readout", style: btn) {
                                state.addWidget(HMIWidget(
                                    kind: .readout, x: 16, y: 60, w: 230, h: 70,
                                    title: "POWER MADE", binding: .powerMadeKw, unit: "kW", color: HMIWidget.rgb(0x36D37C)
                                ))
                            }
                            Button("+ Power Used Readout", style: btn) {
                                state.addWidget(HMIWidget(
                                    kind: .readout, x: 262, y: 60, w: 230, h: 70,
                                    title: "POWER USED", binding: .powerUsedKw, unit: "kW", color: HMIWidget.rgb(0xF2B649)
                                ))
                            }
                            Button("+ Grid Frequency Gauge", style: btn) {
                                state.addWidget(HMIWidget(
                                    kind: .gauge, x: 16, y: 146, w: 230, h: 90,
                                    title: "GRID FREQUENCY", binding: .gridHz,
                                    minValue: 45, maxValue: 55, unit: "Hz", color: HMIWidget.rgb(0x42A8E8)
                                ))
                            }
                            Button("+ PLC CH1 Readout", style: btn) {
                                state.addWidget(HMIWidget(
                                    kind: .readout, x: 16, y: 146, w: 230, h: 74,
                                    title: "PLC CH1", binding: .plcSignal(path: "ch1"), color: HMIWidget.rgb(0xE8A438)
                                ))
                            }
                            Button("+ Button: PLC CH1 ON", style: btn) {
                                state.addWidget(HMIWidget(
                                    kind: .button, x: 16, y: 256, w: 180, h: 48,
                                    title: "CH1 = ON", action: .publishBool(channel: 1, value: true), color: HMIWidget.rgb(0x28A85A)
                                ))
                            }
                            Button("+ Button: PLC CH1 OFF", style: btn) {
                                state.addWidget(HMIWidget(
                                    kind: .button, x: 210, y: 256, w: 180, h: 48,
                                    title: "CH1 = OFF", action: .publishBool(channel: 1, value: false), color: HMIWidget.rgb(0xCC3B3B)
                                ))
                            }
                            ForEach(state.availableGates, id: \.self) { gate in
                                Button("+ Gate #\(gate.label) Gauge", style: btn) {
                                    state.addWidget(HMIWidget(
                                        kind: .gauge, x: 262, y: 146, w: 230, h: 90,
                                        title: "GATE #\(gate.label)", binding: .gateOpen(part: gate),
                                        minValue: 0, maxValue: 100, unit: "%", color: HMIWidget.rgb(0xEB9B34)
                                    ))
                                }
                                Button("+ Open Gate #\(gate.label) Btn", style: btn) {
                                    state.addWidget(HMIWidget(
                                        kind: .button, x: 16, y: 256, w: 150, h: 48,
                                        title: "OPEN #\(gate.label)", action: .setGate(part: gate, opening: 1.0), color: HMIWidget.rgb(0x28A85A)
                                    ))
                                }
                                Button("+ Close Gate #\(gate.label) Btn", style: btn) {
                                    state.addWidget(HMIWidget(
                                        kind: .button, x: 180, y: 256, w: 150, h: 48,
                                        title: "CLOSE #\(gate.label)", action: .setGate(part: gate, opening: 0.0), color: HMIWidget.rgb(0xCC3B3B)
                                    ))
                                }
                            }
                            ForEach(state.availableTurbines, id: \.self) { turbine in
                                Button("+ Turbine #\(turbine.label) Head Gauge", style: btn) {
                                    state.addWidget(HMIWidget(
                                        kind: .gauge, x: 16, y: 146, w: 230, h: 90,
                                        title: "TURBINE #\(turbine.label) HEAD", binding: .turbineHead(part: turbine),
                                        minValue: 0, maxValue: 10, unit: "m", color: HMIWidget.rgb(0x42A8E8)
                                    ))
                                }
                                Button("+ Toggle Turbine #\(turbine.label)", style: btn) {
                                    state.addWidget(HMIWidget(
                                        kind: .button, x: 16, y: 316, w: 220, h: 48,
                                        title: "TOGGLE TURBINE #\(turbine.label)", action: .toggleTurbine(part: turbine), color: HMIWidget.rgb(0x3474C4)
                                    ))
                                }
                            }
                        }
                    }
                    .frame(height: .pt(320))
                    Spacer()
                }
                .padding(EdgeInsets(top: 10, leading: 10, bottom: 10, trailing: 10))
                .frame(width: .pt(210))
                .flexShrink(1)
                .background(Color(r: 0.10, g: 0.11, b: 0.15))
            }
        }
        // As wide as its columns, 760, or as the viewport where that is
        // narrower: a width set here would stop the overlay narrowing it.
        .frame(height: .pt(440))
        .background(Color(r: 0.09, g: 0.10, b: 0.13))
        .cornerRadius(8)
        .border(Theme.current.accent.opacity(0.65), width: 1.5)
    }
}
