/// The app's book of which engine buffers the compositor holds, by generation.
///
/// A resize is a new set of buffers, and the old set must stay attached until
/// the window has presented a frame from the new one: detaching discards the
/// textures, and the window's last draw list still names one of them. That is
/// what LavaPlayer learnt the hard way (its video went black for a frame or two
/// on every resize), and this is the same rule in a form a test can hold.
///
/// It also keeps the compositor's cap honest: a connection may hold eight video
/// buffers, a set is three, so at most one resize may be in flight. A size
/// asked for while one is pending is asked for again once it settles — the
/// viewport calls `request` on every paint, so the newest size always wins.
public struct BufferSets: Equatable, Sendable {
    public struct Set: Equatable, Sendable {
        public var generation: UInt32
        /// The compositor's handles, by buffer index.
        public var handles: [UInt32]
        public var width: UInt32
        public var height: UInt32

        public init(generation: UInt32, handles: [UInt32], width: UInt32, height: UInt32) {
            self.generation = generation
            self.handles = handles
            self.width = width
            self.height = height
        }
    }

    public private(set) var current: Set?
    /// Older sets still attached, waiting for a newer frame on screen.
    public private(set) var retiring: [Set] = []
    public private(set) var pending: (width: UInt32, height: UInt32)?

    public init() {}

    public static func == (a: BufferSets, b: BufferSets) -> Bool {
        a.current == b.current && a.retiring == b.retiring
            && a.pending?.width == b.pending?.width && a.pending?.height == b.pending?.height
    }

    /// The size to ask the engine for now, if any: nil when this is already
    /// the size, or when a resize is still settling.
    public mutating func request(width: UInt32, height: UInt32) -> (width: UInt32, height: UInt32)? {
        guard width > 0, height > 0, pending == nil, retiring.isEmpty else { return nil }
        if let current, current.width == width, current.height == height { return nil }
        pending = (width, height)
        return (width, height)
    }

    /// The engine could not make the set; the next paint asks again.
    public mutating func requestFailed() { pending = nil }

    /// A new set is attached and is now the one frames come from.
    public mutating func arrived(_ set: Set) {
        if let current { retiring.append(current) }
        current = set
        pending = nil
    }

    /// The compositor's handle for a frame, if it is of the current set. The
    /// engine switches sets in order on one socket, so a frame of an older
    /// set cannot arrive after the newer set has.
    public func handle(generation: UInt32, index: UInt32) -> UInt32? {
        guard let current, current.generation == generation, Int(index) < current.handles.count
        else { return nil }
        return current.handles[Int(index)]
    }

    /// A frame of `generation` is on screen: every older set can go. Returns
    /// the handles to detach.
    public mutating func presented(generation: UInt32) -> [UInt32] {
        let gone = retiring.filter { $0.generation < generation }
        retiring.removeAll { $0.generation < generation }
        return gone.flatMap(\.handles)
    }

    /// The engine is gone: everything goes, once the window no longer draws
    /// any of it.
    public mutating func reset() -> [UInt32] {
        let all = retiring.flatMap(\.handles) + (current?.handles ?? [])
        current = nil
        retiring = []
        pending = nil
        return all
    }
}
