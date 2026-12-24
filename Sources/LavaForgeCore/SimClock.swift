/// The clock everything that moves by itself goes by: whole ticks of 1/60 s,
/// counted, however long the frames are. What happens at a tick follows from
/// the one before it and what was asked for since, and from no frame, so that
/// it can be repeated, and be the same for everybody who is in it.
public struct SimClock: Sendable {
    public static let rate = 60
    public static let step = 1.0 / Double(rate)
    /// The most a frame makes up for, ticks: after a longer stall time went
    /// slower rather than the next frame taking as long again.
    public static let most = 6

    /// How many there have been.
    public private(set) var tick = 0
    /// Time passed that is not a whole tick yet, seconds: what is drawn is
    /// that far on from the last one.
    public private(set) var owed = 0.0

    public init() {}

    /// The ticks due after another `delta` seconds, by number.
    public mutating func advance(by delta: Double) -> Range<Int> {
        let first = tick
        guard delta > 0 else { return first..<first }
        // A display of about that rate has one a frame, not now and then none
        // or two.
        owed += abs(delta - Self.step) < 0.15 * Self.step ? Self.step : min(delta, Double(Self.most) * Self.step)
        while owed > Self.step - 1e-9, tick - first < Self.most {
            owed = max(0, owed - Self.step)
            tick += 1
        }
        if owed > Self.step - 1e-9 { owed = 0 }
        return first..<tick
    }

    /// Whether something done every `n` ticks is due in `ticks`.
    public static func due(every n: Int, in ticks: Range<Int>) -> Bool {
        !ticks.isEmpty && (ticks.upperBound - 1) / n * n >= ticks.lowerBound
    }
}
