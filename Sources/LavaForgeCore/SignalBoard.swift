/// What PLC programs and touchscreens have published, looked up as a program
/// names it in `REMOTE('…')`: `5:4.ch1` for one sender's channel, or `ch1`
/// for whichever sends on it.
public struct SignalBoard: Sendable {
    public enum Value: Equatable, Sendable {
        case real(Float)
        case bool(Bool)

        public var number: Float {
            switch self {
            case .real(let v): v
            case .bool(let on): on ? 1 : 0
            }
        }
    }

    public struct Signal: Equatable, Sendable {
        public var value: Value
        /// Whether its sender is running and has power. What one that is not
        /// sent last is still here, but not to be trusted.
        public var online: Bool
    }

    private var signals: [String: Signal] = [:]

    public init() {}

    /// Adds a sender under each of its names. Where two share a name, the one
    /// that is online has it, or else the one added first.
    public mutating func add(names: Set<String>, online: Bool, channels: [Int32: Value]) {
        for (channel, value) in channels {
            let signal = Signal(value: value, online: online)
            for path in names.map({ "\($0).ch\(channel)" }) + ["ch\(channel)"] {
                if let first = signals[path], first.online || !online { continue }
                signals[path] = signal
            }
        }
    }

    public subscript(path: String) -> Signal? { signals[path] }
}
