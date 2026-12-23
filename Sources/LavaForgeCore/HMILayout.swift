import Foundation
import LavaForgeMath

/// Data source bound to an HMI readout or gauge widget.
public enum HMIBinding: Equatable, Codable, Sendable {
    case powerMadeKw
    case powerUsedKw
    case turbineHead(part: PartRef)
    case turbineFlow(part: PartRef)
    case gateOpen(part: PartRef)
    case plcSignal(path: String)
}

/// Action executed when a player clicks a button directly on a 3D HMI touchscreen.
public enum HMIAction: Equatable, Codable, Sendable {
    case setGate(part: PartRef, opening: Float)
    case stepGate(part: PartRef, delta: Float)
    case toggleTurbine(part: PartRef)
    case publishBool(channel: Int32, value: Bool)
    case publishReal(channel: Int32, value: Float)
    case openBuilder
}

/// One visual widget on a `512 × 384` logical HMI touchscreen panel.
public struct HMIWidget: Identifiable, Equatable, Codable, Sendable {
    public enum Kind: String, Codable, Sendable {
        case label
        case readout
        case gauge
        case button
    }

    public var id: String
    public var kind: Kind
    /// Position & size in logical `512 × 384` screen pixels (origin top-left).
    public var x: Float
    public var y: Float
    public var w: Float
    public var h: Float
    public var title: String
    public var binding: HMIBinding?
    public var action: HMIAction?
    public var minValue: Float
    public var maxValue: Float
    public var unit: String
    /// Optional RGBA8 little-endian accent color (R in low byte).
    public var color: UInt32?

    /// `0xRRGGBB` as `color` stores it.
    public static func rgb(_ hex: UInt32) -> UInt32 {
        0xFF00_0000 | (hex & 0xFF) << 16 | (hex & 0xFF00) | (hex >> 16) & 0xFF
    }

    public init(
        id: String = UUID().uuidString,
        kind: Kind,
        x: Float, y: Float, w: Float, h: Float,
        title: String,
        binding: HMIBinding? = nil,
        action: HMIAction? = nil,
        minValue: Float = 0,
        maxValue: Float = 100,
        unit: String = "",
        color: UInt32? = nil
    ) {
        self.id = id
        self.kind = kind
        self.x = x
        self.y = y
        self.w = w
        self.h = h
        self.title = title
        self.binding = binding
        self.action = action
        self.minValue = minValue
        self.maxValue = maxValue
        self.unit = unit
        self.color = color
    }

    /// The channel its button publishes on, if it does.
    public var sendsOn: Int32? {
        switch action {
        case .publishBool(let channel, _), .publishReal(let channel, _): kind == .button ? channel : nil
        default: nil
        }
    }

    public var opensBuilder: Bool { kind == .button && action == .openBuilder }

    public func contains(px: Float, py: Float) -> Bool {
        px >= x && px <= x + w && py >= y && py <= y + h
    }
}

/// Persisted screen layout for a placed `logic.hmi` touchscreen panel.
public struct HMILayout: Equatable, Codable, Sendable {
    public static let width: Float = 512
    public static let height: Float = 384

    public var title: String
    public var widgets: [HMIWidget]

    public init(title: String = "PLANT CONTROL HMI", widgets: [HMIWidget] = []) {
        self.title = title
        self.widgets = widgets
    }

    /// Opens the builder, which nothing else does.
    static let editButton = HMIWidget(
        id: "btn-edit", kind: .button, x: 432, y: 10, w: 68, h: 32,
        title: "EDIT", action: .openBuilder, color: HMIWidget.rgb(0x3E4C63)
    )

    /// The layout with a way back into the builder: one saved without EDIT
    /// would leave its panel as it is for good.
    public var editable: HMILayout {
        guard !widgets.contains(where: \.opensBuilder) else { return self }
        var out = self
        out.widgets.append(Self.editButton)
        return out
    }

    /// Takes a widget away, unless it is the last one that opens the builder.
    public mutating func remove(_ id: String) {
        guard canRemove(id) else { return }
        widgets.removeAll { $0.id == id }
    }

    public func canRemove(_ id: String) -> Bool {
        widgets.contains { $0.id != id && $0.opensBuilder }
    }

    /// Returns the topmost interactive widget (`.button`) under `(px, py)`.
    public func hitTestButton(px: Float, py: Float) -> HMIWidget? {
        // EDIT wins over a button placed on top of it.
        if let edit = widgets.first(where: { $0.opensBuilder && $0.contains(px: px, py: py) }) { return edit }
        for widget in widgets.reversed() where widget.kind == .button {
            if widget.contains(px: px, py: py) { return widget }
        }
        return nil
    }

    /// Generates a ready-to-use SCADA dashboard wired to the first available
    /// gates and turbines in the scene (or power + PLC channels when none exist yet).
    public static func defaultDashboard(gates: [PartRef], turbines: [PartRef]) -> HMILayout {
        var w: [HMIWidget] = []

        // Top-right Edit button to open the HMI Builder overlay
        w.append(editButton)

        // Row 1: Power grid readouts
        w.append(HMIWidget(
            id: "pwr-made", kind: .readout, x: 16, y: 60, w: 234, h: 72,
            title: "POWER MADE", binding: .powerMadeKw, unit: "kW", color: HMIWidget.rgb(0x36D37C)
        ))
        w.append(HMIWidget(
            id: "pwr-used", kind: .readout, x: 262, y: 60, w: 234, h: 72,
            title: "POWER USED", binding: .powerUsedKw, unit: "kW", color: HMIWidget.rgb(0xF2B649)
        ))

        // Row 2: Turbine head gauge + Gate opening gauge (or PLC ch1/ch2 readouts)
        if let turbine = turbines.first {
            w.append(HMIWidget(
                id: "turb-head", kind: .gauge, x: 16, y: 146, w: 234, h: 92,
                title: "TURBINE #\(turbine.label) HEAD", binding: .turbineHead(part: turbine),
                minValue: 0, maxValue: 10, unit: "m", color: HMIWidget.rgb(0xE8A438)
            ))
        } else {
            w.append(HMIWidget(
                id: "plc-ch1", kind: .readout, x: 16, y: 146, w: 234, h: 92,
                title: "PLC SIGNAL CH1", binding: .plcSignal(path: "ch1"),
                unit: "", color: HMIWidget.rgb(0xE8A438)
            ))
        }

        if let gate = gates.first {
            w.append(HMIWidget(
                id: "gate-open", kind: .gauge, x: 262, y: 146, w: 234, h: 92,
                title: "GATE #\(gate.label) OPENING", binding: .gateOpen(part: gate),
                minValue: 0, maxValue: 100, unit: "%", color: HMIWidget.rgb(0xEB9B34)
            ))
        } else {
            w.append(HMIWidget(
                id: "plc-ch2", kind: .readout, x: 262, y: 146, w: 234, h: 92,
                title: "PLC SIGNAL CH2", binding: .plcSignal(path: "ch2"),
                unit: "", color: HMIWidget.rgb(0xEB9B34)
            ))
        }

        // Row 3: Interactive 3D pushbuttons!
        if let gate = gates.first {
            w.append(HMIWidget(
                id: "btn-gate-open", kind: .button, x: 16, y: 256, w: 150, h: 52,
                title: "OPEN GATE", action: .setGate(part: gate, opening: 1.0), color: HMIWidget.rgb(0x28A85A)
            ))
            w.append(HMIWidget(
                id: "btn-gate-half", kind: .button, x: 181, y: 256, w: 150, h: 52,
                title: "50% GATE", action: .setGate(part: gate, opening: 0.5), color: HMIWidget.rgb(0xCC8A26)
            ))
            w.append(HMIWidget(
                id: "btn-gate-close", kind: .button, x: 346, y: 256, w: 150, h: 52,
                title: "CLOSE GATE", action: .setGate(part: gate, opening: 0.0), color: HMIWidget.rgb(0xCC3B3B)
            ))
        } else {
            w.append(HMIWidget(
                id: "btn-ch1-on", kind: .button, x: 16, y: 256, w: 234, h: 52,
                title: "SEND CH1 = ON", action: .publishBool(channel: 1, value: true), color: HMIWidget.rgb(0x28A85A)
            ))
            w.append(HMIWidget(
                id: "btn-ch1-off", kind: .button, x: 262, y: 256, w: 234, h: 52,
                title: "SEND CH1 = OFF", action: .publishBool(channel: 1, value: false), color: HMIWidget.rgb(0xCC3B3B)
            ))
        }

        // Row 4: Turbine toggle or status footer
        if let turbine = turbines.first {
            w.append(HMIWidget(
                id: "btn-turb-toggle", kind: .button, x: 16, y: 320, w: 480, h: 48,
                title: "TOGGLE TURBINE #\(turbine.label)", action: .toggleTurbine(part: turbine), color: HMIWidget.rgb(0x3474C4)
            ))
        } else {
            w.append(HMIWidget(
                id: "lbl-hint", kind: .label, x: 16, y: 326, w: 480, h: 36,
                title: "Click EDIT (top-right) to customize widgets & bindings"
            ))
        }

        return HMILayout(title: "PLANT CONTROL HMI", widgets: w)
    }
}

extension Construct {
    /// Where a ray in the host's space meets the front of an HMI panel's
    /// screen, in its `512 × 384` pixels; nil beside it or from behind.
    public func hmiScreenPoint(
        of part: PlacedPart, origin: SIMD3<Double>, dir: SIMD3<Double>
    ) -> SIMD2<Float>? {
        // Out of the construct's own turn as well as the part's: on a planet
        // a construct stands upright by its orientation. The offset is taken
        // in Double, as the host's coordinates are thousands of metres.
        let unturn = part.rot.quat.conjugate.matrix
        func local(_ v: SIMD3<Double>) -> Vec3 {
            let l = rotateToLocal(v)
            return unturn.transformDirection(Vec3(Float(l.x), Float(l.y), Float(l.z)))
        }
        let from = local(origin - cellCenterInHost(part.cell))
        let along = local(dir)
        let rect = ProceduralPartMeshes.hmiScreenRect(cellSize: cellSize)
        guard along.z < -1e-6 else { return nil }
        let t = (rect.z - from.z) / along.z
        guard t > 0 else { return nil }
        let at = from + along * t
        let u = (at.x - rect.minX) / (rect.maxX - rect.minX)
        let v = (rect.maxY - at.y) / (rect.maxY - rect.minY)
        guard (0...1).contains(u), (0...1).contains(v) else { return nil }
        return SIMD2(u * HMILayout.width, v * HMILayout.height)
    }
}
