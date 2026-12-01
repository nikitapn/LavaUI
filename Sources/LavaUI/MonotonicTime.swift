#if canImport(Dispatch)
import Dispatch
#endif

/// Seconds on a monotonic clock: the time base `FrameScheduler`'s deadlines
/// and click counting share. `DispatchTime` where Dispatch exists, as always;
/// a WASI guest has no Dispatch and reads `ContinuousClock` — its deadlines
/// are its own and never compared with the editor's.
enum MonotonicTime {
    static func seconds() -> Double {
        #if canImport(Dispatch)
        Double(DispatchTime.now().uptimeNanoseconds) / 1_000_000_000
        #else
        let elapsed = origin.duration(to: .now).components
        return Double(elapsed.seconds) + Double(elapsed.attoseconds) / 1e18
        #endif
    }

    #if !canImport(Dispatch)
    private static let origin = ContinuousClock.now
    #endif
}
