import Foundation
import LavaForgeMath

/// Data source bound to an HMI readout or gauge widget.
public enum HMIBinding: Equatable, Codable, Sendable {
    case powerMadeKw
    case powerUsedKw
    case gridHz
    case turbineHead(part: PartRef)
    case turbineFlow(part: PartRef)
    case gateOpen(part: PartRef)
    /// The rock that a core drill brought up.
    case core(part: PartRef)
    /// Of an oil rig or a wellhead: bar, l/s and kg/l.
    case wellPressure(part: PartRef)
    case wellFlow(part: PartRef)
    case mudWeight(part: PartRef)
    /// What a machine makes or draws, kW.
    case partPower(part: PartRef)
    /// How full it is, or the share of water in what it gives, %.
    case partShare(part: PartRef)
    /// The layers that a seismic thumper hears under its line.
    case line(part: PartRef)
    /// From which side of a radio mast another one is, in degrees, and how well
    /// that hears it, %.
    case bearing(part: PartRef, at: PartRef)
    case radio(part: PartRef, at: PartRef)
    case plcSignal(path: String)
}

/// Action executed when a player clicks a button directly on a 3D HMI touchscreen.
public enum HMIAction: Equatable, Codable, Sendable {
    case setGate(part: PartRef, opening: Float)
    case stepGate(part: PartRef, delta: Float)
    case toggleTurbine(part: PartRef)
    case togglePump(part: PartRef)
    /// Takes one of the letters of a radio mast's call sign further.
    case stepLetter(part: PartRef, index: Int32, by: Int32)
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
        case core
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

    /// Takes a widget away, unless it is the last one that opens the builder.
    public mutating func remove(_ id: String) {
        guard canRemove(id) else { return }
        widgets.removeAll { $0.id == id }
    }

    public func canRemove(_ id: String) -> Bool {
        widgets.contains { $0.id != id && $0.opensBuilder }
    }
}
