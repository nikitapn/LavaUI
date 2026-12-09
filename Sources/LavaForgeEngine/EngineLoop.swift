import Foundation
import NPRPC

/// The engine's one thread, as somewhere NPRPC can run a servant.
///
/// The scene, the camera and the renderer belong to this thread and are
/// touched from no other, so the app's calls (`ForgeEngine`) are posted here
/// rather than run on NPRPC's transport threads: a call is then just a step
/// of the loop, between two frames, with nothing to lock.
///
/// `post` has to wake the loop (see `PoaExecutor`): the loop sleeps in `poll`
/// until the next frame's deadline, and a paused scene has none. A pipe is
/// what it sleeps on (eventfd does not import into Swift).
final class EngineLoop: PoaExecutor, @unchecked Sendable {
    private let lock = NSLock()
    private var pending: [@Sendable () -> Void] = []
    private let wakeRead: Int32
    private let wakeWrite: Int32
    /// Optional non-blocking fd (e.g. shader inotify) polled alongside `wakeRead`
    /// so external file saves wake a sleeping loop immediately.
    private var extraPollFd: Int32 = -1
    private let thread = pthread_self()

    /// Make it on the thread that will call `wait`.
    init() {
        var fds: [Int32] = [-1, -1]
        // Non-blocking both ends: a post never waits on a full pipe (one byte
        // already there wakes the loop as well as many), and the drain reads
        // until empty.
        _ = pipe2(&fds, O_CLOEXEC | O_NONBLOCK)
        wakeRead = fds[0]
        wakeWrite = fds[1]
    }

    func setExtraPollFd(_ fd: Int32) {
        extraPollFd = fd
    }

    func post(_ work: @escaping @Sendable () -> Void) {
        lock.lock()
        pending.append(work)
        lock.unlock()
        var one: UInt8 = 1
        _ = write(wakeWrite, &one, 1)
    }

    var isRunningOnExecutor: Bool { pthread_equal(pthread_self(), thread) != 0 }

    /// Sleeps until posted work arrives or `timeoutMs` passes, then runs
    /// whatever was posted, in order.
    func wait(timeoutMs: Int32) {
        if extraPollFd >= 0 {
            var fds = [
                pollfd(fd: wakeRead, events: Int16(POLLIN), revents: 0),
                pollfd(fd: extraPollFd, events: Int16(POLLIN), revents: 0),
            ]
            if poll(&fds, 2, timeoutMs) > 0, (fds[0].revents & Int16(POLLIN)) != 0 {
                var sink = [UInt8](repeating: 0, count: 256)
                while read(wakeRead, &sink, sink.count) > 0 {}
            }
        } else {
            var p = pollfd(fd: wakeRead, events: Int16(POLLIN), revents: 0)
            if poll(&p, 1, timeoutMs) > 0 {
                var sink = [UInt8](repeating: 0, count: 256)
                while read(wakeRead, &sink, sink.count) > 0 {}
            }
        }
        drain()
    }

    func drain() {
        lock.lock()
        let work = pending
        pending.removeAll()
        lock.unlock()
        for item in work { item() }
    }
}
