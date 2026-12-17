/// Tracks completed batches. Replace on wake so an edit or pour gets a fresh window.
public struct FloodRest {
    private var previous: (stored: Double, exchanged: Double, pending: Double)?
    private var quiet = 0
    private var samples = 0
    private var startStored = 0.0
    private var startExchange = 0.0
    private var startDispersed = 0.0
    private var rising = false
    private var falling = false

    public init() {}

    public mutating func observe(peak: Double, rms: Double, stored: Double, exchanged: Double,
                                 pending: Double, dispersed: Double) -> Bool {
        defer { previous = (stored, exchanged, pending) }
        guard let previous, abs(pending - previous.pending) < 1e-3 else {
            quiet = 0
            samples = 0
            return false
        }
        let change = stored - previous.stored
        let trade = exchanged - previous.exchanged
        if (peak < 0.5 || rms < 0.15) && abs(change) < 0.05 && abs(trade) < 0.05 {
            quiet += 1
            if quiet >= 15 { return true }
        } else {
            quiet = 0
        }

        // A large flooded tunnel can slosh a few cubic metres across its
        // mouth indefinitely. Require reversals, bounded excursions and
        // negligible net transfer. A steady trickle must stay awake.
        guard rms < 0.08, peak < 4, stored > 0 else {
            samples = 0
            return false
        }
        if samples == 0 {
            startStored = stored
            startExchange = exchanged
            startDispersed = dispersed
            rising = false
            falling = false
        } else {
            rising = rising || trade > 0.05
            falling = falling || trade < -0.05
        }
        let excursion = min(20, startStored * 0.0005)
        let drift = max(abs(stored - startStored), abs(exchanged - startExchange))
        guard drift <= excursion, dispersed - startDispersed < 0.05 else {
            samples = 0
            return false
        }
        samples += 1
        guard samples > 60 else { return false }
        samples = 0
        return rising && falling && drift < 0.75
    }
}
