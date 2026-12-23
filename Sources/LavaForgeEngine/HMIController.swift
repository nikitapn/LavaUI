import CLavaForgeRender
import CLavaForgeSTVM
import Foundation
import LavaForgeCore
import LavaForgeMath

/// Manages placed 3D `logic.hmi` touchscreen panels: each panel owns a GPU-sampled
/// `512 × 384` Canvas surface on `LFRenderer`'s shared `VkDevice`, an unlit
/// `LFMaterial` sampling that surface directly, and 3D ray-cast UV hover/click handling.
final class HMIManager {
    static let screenWidth: UInt32 = 512
    static let screenHeight: UInt32 = 384
    static let refreshInterval: Double = 0.1 // 10 Hz live telemetry redraw

    final class PanelRuntime {
        let ref: PartRef
        var renderer: OpaquePointer
        var surfaceId: Int32 = -1
        var textureSlot: Int32 = -1
        var materialHandle: UInt32 = 0
        var layout: HMILayout
        var powered: Bool = true
        var hoveredWidgetId: String?
        var pressedWidgetId: String?
        var pressedUntil: Double = 0
        var needsRedraw: Bool = true

        init(ref: PartRef, renderer: OpaquePointer, layout: HMILayout) {
            self.ref = ref
            self.renderer = renderer
            self.layout = layout
        }
    }

    private var panels: [PartRef: PanelRuntime] = [:]
    /// What each touchscreen's buttons sent last, by channel. Apart from the
    /// panels, which go with their renderer.
    private var published: [PartRef: [Int32: SignalBoard.Value]] = [:]
    /// Those that sent something, the latest first.
    private var senders: [PartRef] = []
    private var lastRenderer: OpaquePointer?
    private var accum: Double = 0

    func materialMap() -> [PartRef: UInt32] {
        var out: [PartRef: UInt32] = [:]
        for (ref, p) in panels where p.materialHandle != 0 {
            out[ref] = p.materialHandle
        }
        return out
    }

    /// Adds each touchscreen under its part's label, `5:4`. The one pressed
    /// last comes first, so of two for the same thing the last press counts.
    func addSignals(to board: inout SignalBoard, engine: Engine) {
        for ref in senders {
            board.add(
                names: [ref.label], online: (engine.power.level[ref] ?? 0) >= 0.5, channels: published[ref] ?? [:]
            )
        }
    }

    private func publish(_ value: SignalBoard.Value, on channel: Int32, from ref: PartRef) {
        published[ref, default: [:]][channel] = value
        senders.removeAll { $0 == ref }
        senders.insert(ref, at: 0)
        // Its own readouts may show it.
        for panel in panels.values { panel.needsRedraw = true }
    }

    func material(for ref: PartRef) -> UInt32 {
        panels[ref]?.materialHandle ?? 0
    }

    /// Reconciles placed `logic.hmi` parts with GPU Canvas surfaces and redraws at 10 Hz.
    func advance(engine: Engine, delta: Double) {
        guard let renderer = engine.renderer else { return }
        if lastRenderer != renderer {
            // Renderer was rebuilt (e.g. ray-tracing switch): drop old handles.
            panels.removeAll()
            lastRenderer = renderer
        }

        // Collect gates/turbines once for default dashboard auto-wiring.
        let devices = engine.devices
        guard !devices.hmis.isEmpty || !panels.isEmpty || !senders.isEmpty else { return }
        let gateIds = devices.gates.map(\.ref)
        let turbineIds = devices.turbines.map(\.ref)
        let activeRefs = Set(devices.hmis.map(\.ref))
        if !senders.allSatisfy(activeRefs.contains) {
            senders.removeAll { !activeRefs.contains($0) }
            published = published.filter { activeRefs.contains($0.key) }
        }

        var changedMaterials = false
        for ref in Array(panels.keys) where !activeRefs.contains(ref) {
            if let old = panels.removeValue(forKey: ref) {
                destroyPanel(old)
                changedMaterials = true
            }
        }

        let now = ProcessInfo.processInfo.systemUptime
        for device in devices.hmis {
            let ref = device.ref, part = device.part
            let isPowered = (engine.power.level[ref] ?? 0) >= 0.5
            let layout = part.state?.hmiLayout?.editable ?? HMILayout.defaultDashboard(gates: gateIds, turbines: turbineIds)

            if let existing = panels[ref] {
                if existing.powered != isPowered {
                    existing.powered = isPowered
                    existing.needsRedraw = true
                }
                if existing.layout != layout {
                    existing.layout = layout
                    existing.needsRedraw = true
                }
                if existing.pressedWidgetId != nil && now >= existing.pressedUntil {
                    existing.pressedWidgetId = nil
                    existing.needsRedraw = true
                }
            } else if let created = createPanel(ref: ref, renderer: renderer, layout: layout, powered: isPowered) {
                panels[ref] = created
                changedMaterials = true
            }
        }

        if changedMaterials { engine.dirty = true }

        accum += delta
        let periodic = accum >= Self.refreshInterval
        if periodic { accum = min(accum - Self.refreshInterval, Self.refreshInterval) }

        var anyDrawn = false
        for panel in panels.values {
            if panel.needsRedraw || (periodic && panel.powered) {
                redraw(panel: panel, engine: engine)
                panel.needsRedraw = false
                anyDrawn = true
            }
        }
        if anyDrawn { engine.dirty = true }
    }

    // MARK: - 3D Ray-Cast UV Hover & Click

    /// Projects a world-space ray onto `logic.hmi`'s `+Z` screen quad and returns
    /// `(px, py)` in `0...512 × 0...384` if it hits the screen face.
    func screenPixel(
        worldRay: (origin: SIMD3<Double>, dir: SIMD3<Double>),
        hit: ConstructPartHit,
        engine: Engine
    ) -> (px: Float, py: Float)? {
        let ref = PartRef(construct: hit.constructId, part: hit.partInstanceId)
        guard let (construct, part) = engine.scene.part(ref), part.partId == "logic.hmi" else {
            return nil
        }

        let ray = engine.rayInHostSpace(worldRay: worldRay, hostNodeId: construct.hostNodeId)
        return construct.hmiScreenPoint(of: part, origin: ray.origin, dir: ray.dir).map { ($0.x, $0.y) }
    }

    func updateHover(worldRay: (origin: SIMD3<Double>, dir: SIMD3<Double>), hit: ConstructPartHit?, engine: Engine) {
        var activeRef: PartRef?
        var activeWidget: String?
        if let hit, let (px, py) = screenPixel(worldRay: worldRay, hit: hit, engine: engine) {
            let ref = PartRef(construct: hit.constructId, part: hit.partInstanceId)
            if let panel = panels[ref], panel.powered {
                activeRef = ref
                activeWidget = panel.layout.hitTestButton(px: px, py: py)?.id
            }
        }
        for (ref, panel) in panels {
            let want = (ref == activeRef) ? activeWidget : nil
            if panel.hoveredWidgetId != want {
                panel.hoveredWidgetId = want
                panel.needsRedraw = true
                engine.dirty = true
            }
        }
    }

    /// Executes a 3D click on `logic.hmi`. Returns `true` if handled.
    @discardableResult
    func handleClick(worldRay: (origin: SIMD3<Double>, dir: SIMD3<Double>), hit: ConstructPartHit, engine: Engine) -> Bool {
        let ref = PartRef(construct: hit.constructId, part: hit.partInstanceId)
        guard let panel = panels[ref] else { return false }
        guard let (px, py) = screenPixel(worldRay: worldRay, hit: hit, engine: engine) else {
            return false
        }
        guard panel.powered else { return true }
        guard let widget = panel.layout.hitTestButton(px: px, py: py),
              let action = widget.action
        else { return true }

        panel.pressedWidgetId = widget.id
        panel.pressedUntil = ProcessInfo.processInfo.systemUptime + 0.16
        panel.needsRedraw = true
        engine.dirty = true

        execute(action: action, panelRef: ref, engine: engine)
        return true
    }

    private func execute(action: HMIAction, panelRef: PartRef, engine: Engine) {
        switch action {
        case .setGate(let gate, let opening):
            engine.setGate(gate.construct, gate.part, opening)
        case .stepGate(let gate, let delta):
            if let (_, part) = engine.scene.part(gate) {
                engine.setGate(gate.construct, gate.part, (part.state?.openFraction ?? 0) + delta)
            }
        case .toggleTurbine(let turbine):
            engine.toggleTurbine(turbine)
        case .publishBool(let channel, let value):
            publish(.bool(value), on: channel, from: panelRef)
        case .publishReal(let channel, let value):
            publish(.real(value), on: channel, from: panelRef)
        case .openBuilder:
            let pid = "\(panelRef.construct):\(panelRef.part)"
            engine.outbox?.sendUnreliable { $0.openHmi(panelId: pid) }
        }
    }

    // MARK: - RPC / Builder Persistence

    func handleAction(engine: Engine, action: String, panelId: String, payload: String) -> String {
        let parts = panelId.split(separator: ":")
        guard parts.count == 2, let cid = UInt32(parts[0]), let pid = UInt32(parts[1]) else {
            return #"{"ok":false,"error":"invalid panelId"}"#
        }
        let ref = PartRef(construct: cid, part: pid)

        if action == "save" {
            guard let data = payload.data(using: .utf8),
                  let layout = (try? JSONDecoder().decode(HMILayout.self, from: data))?.editable
            else {
                return #"{"ok":false,"error":"invalid HMILayout JSON"}"#
            }
            engine.authored.updateConstruct(cid) { c in
                guard let k = c.parts.firstIndex(where: { $0.id == pid }) else { return }
                var st = c.parts[k].state ?? PartState()
                st.hmiLayout = layout
                c.parts[k].state = st
            }
            engine.scene.constructs = engine.authored.constructs
            if let panel = panels[ref] {
                panel.layout = layout
                panel.needsRedraw = true
            }
            engine.dirty = true
        } else if action == "reset" {
            engine.authored.updateConstruct(cid) { c in
                guard let k = c.parts.firstIndex(where: { $0.id == pid }) else { return }
                var st = c.parts[k].state ?? PartState()
                st.hmiLayout = nil
                c.parts[k].state = st
            }
            engine.scene.constructs = engine.authored.constructs
            panels[ref]?.needsRedraw = true
            engine.dirty = true
        }

        // Return current layout JSON + live device IDs for the HMI Builder.
        let gateIds = engine.devices.gates.map(\.ref)
        let turbineIds = engine.devices.turbines.map(\.ref)
        let layout = panels[ref]?.layout
            ?? engine.scene.part(ref)?.1.state?.hmiLayout?.editable
            ?? HMILayout.defaultDashboard(
                gates: gateIds, turbines: turbineIds
            )
        let layoutStr = (try? JSONEncoder().encode(layout)).flatMap { String(data: $0, encoding: .utf8) } ?? "{}"
        let response: [String: Any] = [
            "ok": true,
            "panelId": panelId,
            "powered": panels[ref]?.powered ?? false,
            "layoutJson": layoutStr,
            "gates": gateIds.map(\.label),
            "turbines": turbineIds.map(\.label),
        ]
        guard let data = try? JSONSerialization.data(withJSONObject: response),
              let str = String(data: data, encoding: .utf8)
        else { return #"{"ok":false,"error":"encode failed"}"# }
        return str
    }

    // MARK: - GPU Surface & Canvas Drawing

    private func createPanel(
        ref: PartRef, renderer: OpaquePointer, layout: HMILayout, powered: Bool
    ) -> PanelRuntime? {
        var err = [CChar](repeating: 0, count: 256)
        var texSlot: Int32 = -1
        let surfId = lf_renderer_canvas_create_surface(
            renderer, Self.screenWidth, Self.screenHeight, 0, &texSlot, &err, err.count
        )
        guard surfId > 0, texSlot >= 0 else { return nil }

        var mat = LFMaterial()
        mat.color = (1, 1, 1, 1)
        mat.metallic = 0
        mat.roughness = 0.25
        mat.emissive = 1.0
        mat.shading_model = LF_SHADING_UNLIT
        mat.albedo_tex = texSlot
        mat.normal_tex = -1
        mat.mr_tex = -1
        mat.emissive_tex = texSlot

        let matHandle = lf_renderer_create_material(renderer, &mat, &err, err.count)
        guard matHandle != 0 else {
            lf_renderer_canvas_destroy_surface(renderer, surfId)
            return nil
        }

        let runtime = PanelRuntime(ref: ref, renderer: renderer, layout: layout)
        runtime.surfaceId = surfId
        runtime.textureSlot = texSlot
        runtime.materialHandle = matHandle
        runtime.powered = powered
        runtime.needsRedraw = true
        return runtime
    }

    private func destroyPanel(_ panel: PanelRuntime) {
        if panel.materialHandle != 0 {
            lf_renderer_destroy_material(panel.renderer, panel.materialHandle)
            panel.materialHandle = 0
        }
        if panel.surfaceId > 0 {
            lf_renderer_canvas_destroy_surface(panel.renderer, panel.surfaceId)
            panel.surfaceId = -1
        }
    }

    /// Evaluates a binding into `(formattedText, numericValue, qualityBadge)`.
    private func sampleBinding(_ binding: HMIBinding, engine: Engine) -> (text: String, value: Float, bad: Bool) {
        switch binding {
        case .powerMadeKw:
            let kw = engine.power.madeWatts / 1000.0
            return (String(format: "%.2f", kw), kw, false)
        case .powerUsedKw:
            let kw = engine.power.usedWatts / 1000.0
            return (String(format: "%.2f", kw), kw, false)
        case .turbineHead(let turbine):
            let head = Float(engine.turbines[turbine]?.head ?? 0)
            return (String(format: "%.2f", head), head, false)
        case .turbineFlow(let turbine):
            let flow = Float(engine.turbines[turbine]?.flow ?? 0)
            return (String(format: "%.2f", flow), flow, false)
        case .gateOpen(let gate):
            let open = engine.gatesAt[gate.construct]?[gate.part] ?? engine.scene.part(gate)?.1.state?.openFraction ?? 0
            return (String(format: "%.0f", open * 100), open * 100, false)
        case .plcSignal(let path):
            if let sig = engine.plc.signals(engine: engine)[path] {
                let value = sig.value.number
                return (sig.online ? String(format: "%.2f", value) : "BAD COMM", value, !sig.online)
            }
            return ("NO SIGNAL", 0, true)
        }
    }

    private func redraw(panel: PanelRuntime, engine: Engine) {
        // Keep C strings alive for the duration of lf_renderer_canvas_draw_items.
        var ownedStrings: [UnsafeMutablePointer<CChar>] = []
        defer { for ptr in ownedStrings { free(ptr) } }

        var items: [LFCanvasItem] = []
        func pushRect(_ x: Float, _ y: Float, _ w: Float, _ h: Float, color: UInt32, radius: Float = 0) {
            items.append(LFCanvasItem(
                kind: radius > 0 ? 1 : 0, x: x, y: y, w: w, h: h,
                color: color, aux: radius, param: 0, text: nil
            ))
        }
        func pushBorder(_ x: Float, _ y: Float, _ w: Float, _ h: Float, color: UInt32, width: UInt32 = 1) {
            items.append(LFCanvasItem(
                kind: 2, x: x, y: y, w: w, h: h,
                color: color, aux: 0, param: width, text: nil
            ))
        }
        func pushText(_ s: String, _ x: Float, _ y: Float, _ w: Float, _ h: Float,
                      size: Float, color: UInt32, align: UInt32 = 0) {
            let dup = strdup(s)!
            ownedStrings.append(dup)
            items.append(LFCanvasItem(
                kind: 3, x: x, y: y, w: w, h: h,
                color: color, aux: size, param: align, text: dup
            ))
        }

        // RGBA8 little-endian helper (R in low byte, A in high byte).
        func rgba(_ r: UInt32, _ g: UInt32, _ b: UInt32, _ a: UInt32 = 255) -> UInt32 {
            (r & 0xFF) | ((g & 0xFF) << 8) | ((b & 0xFF) << 16) | ((a & 0xFF) << 24)
        }

        let W = HMILayout.width
        let H = HMILayout.height

        if !panel.powered {
            pushRect(0, 0, W, H, color: rgba(14, 16, 20))
            pushBorder(8, 8, W - 16, H - 16, color: rgba(45, 50, 60), width: 2)
            pushText("NO POWER (400 V)", 0, H * 0.42, W, 36, size: 24, color: rgba(190, 90, 60), align: 1)
            pushText("Connect cable to top terminal in Cable mode", 0, H * 0.54, W, 24, size: 14, color: rgba(120, 130, 145), align: 1)
            items.withUnsafeBufferPointer { buf in
                _ = lf_renderer_canvas_draw_items(panel.renderer, panel.surfaceId, buf.baseAddress, UInt32(buf.count))
            }
            return
        }

        // Background + Header Bar
        pushRect(0, 0, W, H, color: rgba(18, 22, 30))
        pushRect(0, 0, W, 50, color: rgba(26, 33, 46))
        pushRect(0, 49, W, 2, color: rgba(58, 130, 214))
        pushText(panel.layout.title, 16, 8, 340, 34, size: 20, color: rgba(235, 242, 250), align: 0)

        // Live online indicator dot
        pushRect(376, 18, 12, 12, color: rgba(54, 218, 124), radius: 6)
        pushText("RUN", 392, 12, 36, 24, size: 13, color: rgba(140, 230, 175), align: 0)

        // Render widgets
        for w in panel.layout.widgets {
            let accent = w.color ?? rgba(66, 154, 232)
            switch w.kind {
            case .label:
                pushText(w.title, w.x, w.y, w.w, w.h, size: 14, color: rgba(165, 178, 198), align: 1)

            case .readout:
                pushRect(w.x, w.y, w.w, w.h, color: rgba(28, 34, 46), radius: 8)
                pushBorder(w.x, w.y, w.w, w.h, color: rgba(52, 64, 84), width: 1)
                pushText(w.title, w.x + 12, w.y + 8, w.w - 24, 18, size: 12, color: rgba(155, 168, 190), align: 0)
                if let b = w.binding {
                    let s = sampleBinding(b, engine: engine)
                    let display = (!s.bad && !w.unit.isEmpty) ? "\(s.text) \(w.unit)" : s.text
                    let valColor = s.bad ? rgba(242, 86, 82) : accent
                    pushText(display, w.x + 12, w.y + 28, w.w - 24, w.h - 34, size: 26, color: valColor, align: 0)
                }

            case .gauge:
                pushRect(w.x, w.y, w.w, w.h, color: rgba(28, 34, 46), radius: 8)
                pushBorder(w.x, w.y, w.w, w.h, color: rgba(52, 64, 84), width: 1)
                pushText(w.title, w.x + 12, w.y + 8, w.w - 24, 18, size: 12, color: rgba(155, 168, 190), align: 0)
                let s: (text: String, value: Float, bad: Bool) =
                    w.binding.map { sampleBinding($0, engine: engine) } ?? (text: "0", value: 0, bad: false)
                let display = (!s.bad && !w.unit.isEmpty) ? "\(s.text) \(w.unit)" : s.text
                let valColor = s.bad ? rgba(242, 86, 82) : rgba(235, 242, 250)
                pushText(display, w.x + 12, w.y + 26, w.w - 24, 28, size: 22, color: valColor, align: 0)

                // Progress bar track + fill
                let barX = w.x + 12, barY = w.y + w.h - 24, barW = w.w - 24, barH: Float = 14
                pushRect(barX, barY, barW, barH, color: rgba(16, 20, 28), radius: 5)
                let span = max(0.0001, w.maxValue - w.minValue)
                let frac = min(max((s.value - w.minValue) / span, 0), 1)
                if frac > 0.01 {
                    pushRect(barX, barY, max(8, barW * frac), barH, color: s.bad ? rgba(242, 86, 82) : accent, radius: 5)
                }

            case .button:
                let isPressed = (panel.pressedWidgetId == w.id)
                let isHovered = (panel.hoveredWidgetId == w.id)
                let fill: UInt32 = isPressed
                    ? rgba(255, 255, 255)
                    : (isHovered ? brighten(accent, by: 36) : accent)
                let textCol: UInt32 = isPressed ? rgba(18, 22, 30) : rgba(250, 252, 255)
                pushRect(w.x, w.y, w.w, w.h, color: fill, radius: 7)
                if isHovered {
                    pushBorder(w.x, w.y, w.w, w.h, color: rgba(255, 255, 255), width: 2)
                }
                pushText(w.title, w.x + 6, w.y + 2, w.w - 12, w.h - 4, size: w.h <= 36 ? 13 : 16, color: textCol, align: 1)
            }
        }

        items.withUnsafeBufferPointer { buf in
            _ = lf_renderer_canvas_draw_items(panel.renderer, panel.surfaceId, buf.baseAddress, UInt32(buf.count))
        }
    }

    private func brighten(_ c: UInt32, by delta: UInt32) -> UInt32 {
        let r = min(255, (c & 0xFF) + delta)
        let g = min(255, ((c >> 8) & 0xFF) + delta)
        let b = min(255, ((c >> 16) & 0xFF) + delta)
        let a = (c >> 24) & 0xFF
        return r | (g << 8) | (b << 16) | (a << 24)
    }
}
