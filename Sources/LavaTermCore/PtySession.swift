import Foundation

#if canImport(Glibc)
import Glibc
#elseif canImport(Darwin)
import Darwin
#endif

/// Pseudo-terminal session: fork a shell, pump output, accept keystrokes.
///
/// Reader thread posts bytes to the main thread via a callback; the UI owns
/// the `TerminalScreen` and applies them under MainQueue.
public final class PtySession: @unchecked Sendable {
    public private(set) var masterFd: Int32 = -1
    public private(set) var childPid: pid_t = -1
    public private(set) var isRunning = false

    private var readerThread: Thread?
    private let onData: @Sendable (Data) -> Void
    private let onExit: @Sendable (Int32) -> Void
    private let lock = NSLock()

    public init(
        onData: @escaping @Sendable (Data) -> Void,
        onExit: @escaping @Sendable (Int32) -> Void = { _ in }
    ) {
        self.onData = onData
        self.onExit = onExit
    }

    deinit {
        stop()
    }

    /// Start a command or a login shell in a new session attached to a PTY,
    /// in `directory` when given, else wherever this process is.
    @discardableResult
    public func start(cols: Int = 80, rows: Int = 24, directory: String? = nil,
                      command: [String]? = nil) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        guard !isRunning else { return true }

        #if os(Linux) || os(macOS)
        var master: Int32 = -1
        var slave: Int32 = -1
        var win = winsize(
            ws_row: UInt16(clamping: rows),
            ws_col: UInt16(clamping: cols),
            ws_xpixel: 0,
            ws_ypixel: 0
        )

        // openpty(3) from libutil — linked via Package.swift linkerSettings
        // when available; fall back to posix_openpt.
        if openpty(&master, &slave, nil, nil, &win) != 0 {
            master = posix_openpt(O_RDWR | O_NOCTTY)
            guard master >= 0, grantpt(master) == 0, unlockpt(master) == 0 else {
                if master >= 0 { close(master) }
                return false
            }
            guard let name = ptsname(master) else {
                close(master)
                return false
            }
            slave = open(name, O_RDWR | O_NOCTTY)
            guard slave >= 0 else {
                close(master)
                return false
            }
            _ = ioctl(master, UInt(TIOCSWINSZ), &win)
        }

        // Made before the fork: the child of a threaded process may only make
        // async-signal-safe calls, and a Swift string conversion is not one.
        let workingDirectory = directory.flatMap { strdup($0) }
        defer { free(workingDirectory) }
        let shell = ProcessInfo.processInfo.environment["SHELL"] ?? "/bin/bash"
        let executable = command?.first ?? shell
        let arguments = command.flatMap { $0.isEmpty ? nil : $0 } ?? ["-\((shell as NSString).lastPathComponent)"]
        guard let program = strdup(executable) else {
            close(master)
            close(slave)
            return false
        }
        var argv = arguments.map { strdup($0) }
        defer {
            free(program)
            for arg in argv { free(arg) }
        }
        guard argv.allSatisfy({ $0 != nil }) else {
            close(master)
            close(slave)
            return false
        }
        argv.append(nil)

        #if os(macOS)
        let pid = Self.spawn(program, argv, on: slave, in: workingDirectory)
        #else
        let pid = fork()
        #endif
        if pid < 0 {
            close(master)
            close(slave)
            return false
        }

        #if !os(macOS)
        if pid == 0 {
            // Child
            close(master)
            _ = setsid()
            _ = ioctl(slave, UInt(TIOCSCTTY), 0 as Int32)
            _ = dup2(slave, STDIN_FILENO)
            _ = dup2(slave, STDOUT_FILENO)
            _ = dup2(slave, STDERR_FILENO)
            if slave > STDERR_FILENO { close(slave) }
            if let workingDirectory { _ = chdir(workingDirectory) }
            // A shell starts with every signal at its default and none
            // blocked. Ignored signals survive exec, and the app forking
            // this may ignore some — LavaEditor ignores SIGINT, SIGQUIT and
            // SIGPIPE — and then so does the shell and everything it runs:
            // Ctrl+C echoed `^C` and stopped nothing.
            for signal in 1..<Int32(NSIG) where signal != SIGKILL && signal != SIGSTOP {
                Foundation.signal(signal, SIG_DFL)
            }
            var none = sigset_t()
            sigemptyset(&none)
            sigprocmask(SIG_SETMASK, &none, nil)

            setenv("TERM", "xterm-256color", 1)
            setenv("COLORTERM", "truecolor", 1)

            execvp(program, &argv)
            _exit(127)
        }
        #endif

        // Parent
        close(slave)
        // Non-blocking master for clean shutdown
        let flags = fcntl(master, F_GETFL)
        _ = fcntl(master, F_SETFL, flags | O_NONBLOCK)

        masterFd = master
        childPid = pid
        isRunning = true

        let thread = Thread { [weak self] in
            self?.readerLoop()
        }
        thread.name = "LavaTerm.pty"
        thread.start()
        readerThread = thread
        return true
        #else
        return false
        #endif
    }

    #if os(macOS)
    /// What the child does for itself on Linux, asked of `posix_spawn`: Swift
    /// has no `fork` on macOS. Returns -1 when the program cannot be started.
    private static func spawn(
        _ program: UnsafeMutablePointer<CChar>, _ argv: [UnsafeMutablePointer<CChar>?],
        on slave: Int32, in directory: UnsafeMutablePointer<CChar>?
    ) -> pid_t {
        guard let terminal = ttyname(slave) else { return -1 }
        var actions: posix_spawn_file_actions_t?
        posix_spawn_file_actions_init(&actions)
        defer { posix_spawn_file_actions_destroy(&actions) }
        // Opened by name, in the new session and without O_NOCTTY: that is
        // what makes it the child's controlling terminal.
        posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, terminal, O_RDWR, 0)
        posix_spawn_file_actions_adddup2(&actions, STDIN_FILENO, STDOUT_FILENO)
        posix_spawn_file_actions_adddup2(&actions, STDIN_FILENO, STDERR_FILENO)
        if let directory, access(directory, X_OK) == 0 {
            posix_spawn_file_actions_addchdir_np(&actions, directory)
        }

        var attributes: posix_spawnattr_t?
        posix_spawnattr_init(&attributes)
        defer { posix_spawnattr_destroy(&attributes) }
        // Every signal at its default and none blocked, as on Linux.
        var all = sigset_t(), none = sigset_t()
        sigfillset(&all)
        sigemptyset(&none)
        posix_spawnattr_setsigdefault(&attributes, &all)
        posix_spawnattr_setsigmask(&attributes, &none)
        posix_spawnattr_setflags(&attributes, Int16(
            POSIX_SPAWN_SETSID | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_CLOEXEC_DEFAULT
        ))

        var environment = ProcessInfo.processInfo.environment
        environment["TERM"] = "xterm-256color"
        environment["COLORTERM"] = "truecolor"
        let variables = environment.map { strdup("\($0.key)=\($0.value)") } + [nil]
        defer { for variable in variables { free(variable) } }

        var pid: pid_t = -1
        return posix_spawnp(&pid, program, &actions, &attributes, argv, variables) == 0 ? pid : -1
    }
    #endif

    public func write(_ data: Data) {
        #if os(Linux) || os(macOS)
        guard isRunning, masterFd >= 0, !data.isEmpty else { return }
        data.withUnsafeBytes { raw in
            guard let base = raw.bindMemory(to: UInt8.self).baseAddress else { return }
            var written = 0
            let total = data.count
            while written < total {
                let n = Foundation.write(masterFd, base.advanced(by: written), total - written)
                if n < 0 {
                    if errno == EAGAIN || errno == EINTR { continue }
                    break
                }
                written += Int(n)
            }
        }
        #endif
    }

    public func write(_ string: String) {
        write(Data(string.utf8))
    }

    public func resize(cols: Int, rows: Int) {
        #if os(Linux) || os(macOS)
        guard masterFd >= 0 else { return }
        var win = winsize(
            ws_row: UInt16(clamping: rows),
            ws_col: UInt16(clamping: cols),
            ws_xpixel: 0,
            ws_ypixel: 0
        )
        _ = ioctl(masterFd, UInt(TIOCSWINSZ), &win)
        #endif
    }

    public func stop() {
        #if os(Linux) || os(macOS)
        lock.lock()
        let fd = masterFd
        let pid = childPid
        masterFd = -1
        childPid = -1
        isRunning = false
        lock.unlock()

        if fd >= 0 {
            close(fd)
        }
        if pid > 0 {
            kill(pid, SIGTERM)
            var status: Int32 = 0
            _ = waitpid(pid, &status, 0)
        }
        #else
        isRunning = false
        #endif
    }

    #if os(Linux) || os(macOS)
    private func readerLoop() {
        var buffer = [UInt8](repeating: 0, count: 8192)
        while true {
            lock.lock()
            let fd = masterFd
            let running = isRunning
            lock.unlock()
            guard running, fd >= 0 else { break }

            var pfd = pollfd(fd: fd, events: Int16(POLLIN), revents: 0)
            let pr = poll(&pfd, 1, 200)
            if pr < 0 {
                if errno == EINTR { continue }
                break
            }
            if pr == 0 { continue }

            let n = read(fd, &buffer, buffer.count)
            if n > 0 {
                onData(Data(buffer[0..<n]))
            } else if n == 0 {
                break
            } else {
                if errno == EAGAIN || errno == EINTR { continue }
                break
            }
        }

        var status: Int32 = 0
        lock.lock()
        guard isRunning else {
            lock.unlock()
            return
        }
        isRunning = false
        let pid = childPid
        childPid = -1
        lock.unlock()
        // Waited for, not polled: the end of the PTY's output comes as the
        // shell closes its side, which can be a moment before it has
        // exited — and a poll then read no status at all, so `exit 3`
        // was reported as 0.
        if pid > 0 {
            while waitpid(pid, &status, 0) < 0 && errno == EINTR {}
        }
        let code = (status & 0xff00) >> 8
        onExit(Int32(code))
    }
    #endif
}

// openpty lives in libutil; declare it so we can try it.
#if os(Linux)
@_silgen_name("openpty")
func openpty(
    _ amaster: UnsafeMutablePointer<Int32>,
    _ aslave: UnsafeMutablePointer<Int32>,
    _ name: UnsafeMutablePointer<CChar>?,
    _ termp: UnsafeMutableRawPointer?,
    _ winp: UnsafeMutablePointer<winsize>?
) -> Int32
#endif

// The fallback's calls. Glibc's module exposes them only to code built
// with C++ interop (which defines _XOPEN_SOURCE); this target has none, so
// that the host and other headless code can link it.
#if os(Linux)
@_silgen_name("posix_openpt")
func posix_openpt(_ flags: Int32) -> Int32
@_silgen_name("grantpt")
func grantpt(_ fd: Int32) -> Int32
@_silgen_name("unlockpt")
func unlockpt(_ fd: Int32) -> Int32
@_silgen_name("ptsname")
func ptsname(_ fd: Int32) -> UnsafeMutablePointer<CChar>?
#endif
