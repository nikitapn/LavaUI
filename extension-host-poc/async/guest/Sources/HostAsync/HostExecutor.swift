@_spi(ExperimentalCustomExecutors) @_spi(ExperimentalScheduling) import _Concurrency
import CHostAsync

/// Swift concurrency on one thread, run by the host.
///
/// A WASI guest has no threads, and a reactor has no `main` to run the
/// runtime's own queue, so nothing would ever run a task. This executor is
/// the guest's default and main executor (`_createExecutors`, SE-0471's
/// executor factory): every job — a new task, a resumed continuation — is
/// queued here, and `drain` runs them until none is left, which each of the
/// guest's exports does before it returns. A job scheduled for later —
/// `Task.sleep` — waits on a host timer, whose event queues it.
///
/// So the host drives everything: an event comes in, the continuation
/// waiting on it resumes, whatever that wakes runs, and the call returns
/// once the guest has nothing to do until the next event.
///
/// The runtime's older hooks (`swift_task_enqueueGlobal_hook` and its delay
/// and deadline siblings, which JavaScriptKit's event loop sets) see new
/// tasks but not, since Swift 6.2, `Task.sleep`: it asks the default
/// executor, which only the factory replaces.
final class HostExecutor: MainExecutor, TaskExecutor, SchedulingExecutor, @unchecked Sendable {
    static let shared = HostExecutor()

    private var queue: [UnownedJob] = []
    private var head = 0
    /// Jobs parked until a host timer fires, by timer.
    private var sleeping: [Int32: UnownedJob] = [:]
    private var installed = false

    func enqueue(_ job: consuming ExecutorJob) {
        queue.append(UnownedJob(job))
    }

    func enqueue<C: Clock>(_ job: consuming ExecutorJob, after delay: C.Duration,
                                  tolerance: C.Duration?, clock: C) {
        let timer = lava_timer_start(Self.nanoseconds(delay))
        sleeping[timer] = UnownedJob(job)
    }

    func enqueue<C: Clock>(_ job: consuming ExecutorJob, at instant: C.Instant,
                                  tolerance: C.Duration?, clock: C) {
        enqueue(job, after: clock.now.duration(to: instant), tolerance: tolerance, clock: clock)
    }

    /// The host's timers count nanoseconds; a clock whose duration is not
    /// `Duration` is woken at once.
    private static func nanoseconds<D: DurationProtocol>(_ duration: D) -> UInt64 {
        guard let duration = duration as? Duration else { return 0 }
        let (seconds, attoseconds) = duration.components
        guard seconds >= 0 else { return 0 }
        return UInt64(seconds) &* 1_000_000_000 &+ UInt64(max(attoseconds, 0) / 1_000_000_000)
    }

    func asUnownedSerialExecutor() -> UnownedSerialExecutor {
        UnownedSerialExecutor(ordinary: self)
    }

    // A main executor is a run loop; the host is this one's.
    func run() throws { drain() }
    func stop() {}

    /// Runs every queued job, and the jobs those queue, until none is left.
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

    /// Makes this the runtime's executors. Once, before the first task.
    func install() {
        guard !installed else { return }
        installed = true
        _createExecutors(factory: HostExecutorFactory.self)
    }
}

enum HostExecutorFactory: ExecutorFactory {
    static var mainExecutor: any MainExecutor { HostExecutor.shared }
    static var defaultExecutor: any TaskExecutor { HostExecutor.shared }
}
