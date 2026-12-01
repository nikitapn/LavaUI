#if os(WASI)
@_spi(ExperimentalCustomExecutors) @_spi(ExperimentalScheduling) import _Concurrency
import CLavaModelHost

/// Swift concurrency on one thread, driven by the workspace host (ADR 004).
///
/// Installed via SE-0471's `_createExecutors(factory:)` before the first task.
/// Every job queues here and runs to quiescence before each host entry point
/// returns; `Task.sleep` parks on `lava_model_timer_start`.
final class ModelHostExecutor: MainExecutor, TaskExecutor, SchedulingExecutor, @unchecked Sendable {
    static let shared = ModelHostExecutor()

    private var queue: [UnownedJob] = []
    private var head = 0
    private var sleeping: [Int32: UnownedJob] = [:]
    private var installed = false

    func enqueue(_ job: consuming ExecutorJob) {
        queue.append(UnownedJob(job))
    }

    func enqueue<C: Clock>(_ job: consuming ExecutorJob, after delay: C.Duration,
                           tolerance: C.Duration?, clock: C) {
        let timer = lava_model_timer_start(Self.nanoseconds(delay))
        sleeping[timer] = UnownedJob(job)
    }

    func enqueue<C: Clock>(_ job: consuming ExecutorJob, at instant: C.Instant,
                           tolerance: C.Duration?, clock: C) {
        enqueue(job, after: clock.now.duration(to: instant), tolerance: tolerance, clock: clock)
    }

    private static func nanoseconds<D: DurationProtocol>(_ duration: D) -> UInt64 {
        guard let duration = duration as? Duration else { return 0 }
        let (seconds, attoseconds) = duration.components
        guard seconds >= 0 else { return 0 }
        return UInt64(seconds) &* 1_000_000_000 &+ UInt64(max(attoseconds, 0) / 1_000_000_000)
    }

    func asUnownedSerialExecutor() -> UnownedSerialExecutor {
        UnownedSerialExecutor(ordinary: self)
    }

    func run() throws { drain() }
    func stop() {}

    func drain() {
        while head < queue.count {
            let job = queue[head]
            head += 1
            job.runSynchronously(isolatedTo: asUnownedSerialExecutor(), taskExecutor: asUnownedTaskExecutor())
        }
        queue.removeAll(keepingCapacity: true)
        head = 0
    }

    func wake(timer: Int32) {
        if let job = sleeping.removeValue(forKey: timer) { queue.append(job) }
    }

    func install() {
        guard !installed else { return }
        installed = true
        _createExecutors(factory: ModelHostExecutorFactory.self)
    }
}

enum ModelHostExecutorFactory: ExecutorFactory {
    static var mainExecutor: any MainExecutor { ModelHostExecutor.shared }
    static var defaultExecutor: any TaskExecutor { ModelHostExecutor.shared }
}
#endif
