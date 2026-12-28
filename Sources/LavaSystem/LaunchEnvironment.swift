#if os(macOS)
import Darwin
import Foundation

/// What a terminal would have given an app that was started from Finder or the
/// Dock instead: the `PATH` of the user's login shell, and a UTF-8 locale.
///
/// launchd starts apps with `/usr/bin:/bin:/usr/sbin:/sbin`, so ripgrep and
/// language servers in `/opt/homebrew/bin` or `~/.local/bin` would not be
/// found. Shells can take a second to start, so the `PATH` is read on a thread
/// of its own; a worker about to look a program up calls `waitForPath` first.
package enum LaunchEnvironment {
    private static let reading = DispatchGroup()
    private static let marker = "lava-path-"

    /// Call once, before anything reads the environment. Does nothing when
    /// `PATH` is not launchd's: a terminal, or the user, already set it.
    package static func complete() {
        guard isLaunchdDefault(ProcessInfo.processInfo.environment["PATH"]) else { return }
        completeLanguage()
        reading.enter()
        Thread.detachNewThread {
            defer { reading.leave() }
            guard let path = loginPath(shell: shell()) else { return }
            setenv("PATH", merged(path, with: getenv("PATH").map { String(cString: $0) } ?? ""), 1)
        }
    }

    /// The locale alone, for an app that looks no programs up. Leaves one that
    /// is set.
    package static func completeLanguage() {
        let environment = ProcessInfo.processInfo.environment
        guard ["LC_ALL", "LC_CTYPE", "LANG"].allSatisfy({ environment[$0] == nil }) else { return }
        setenv("LANG", language(), 1)
    }

    /// Blocks until `PATH` is the user's, or their shell has had its time.
    /// Not for the main thread.
    package static func waitForPath() { reading.wait() }

    static func isLaunchdDefault(_ path: String?) -> Bool {
        guard let path else { return true }
        return Set(path.split(separator: ":")).isSubset(of: ["/usr/bin", "/bin", "/usr/sbin", "/sbin"])
    }

    /// The shell's directories, then any this process had that it lacks.
    static func merged(_ path: String, with own: String) -> String {
        var seen = Set<Substring>()
        return (path.split(separator: ":") + own.split(separator: ":"))
            .filter { $0.hasPrefix("/") && seen.insert($0).inserted }.joined(separator: ":")
    }

    /// `PATH` as `shell` has it when the user opens a terminal, or nil when it
    /// does not say within `timeout`.
    ///
    /// Interactive as well as login: many set `PATH` in `.zshrc`. Startup files
    /// print things of their own, hence the markers, and may leave a daemon
    /// holding the pipe, hence not waiting for its end.
    static func loginPath(shell: String, timeout: TimeInterval = 5) -> String? {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: shell)
        // Plain commands, which fish reads the same way.
        process.arguments = ["-l", "-i", "-c",
                             "echo \(marker)begin; /usr/bin/printenv PATH; echo \(marker)end"]
        process.currentDirectoryURL = FileManager.default.homeDirectoryForCurrentUser
        let output = Pipe()
        process.standardOutput = output
        process.standardError = FileHandle.nullDevice
        process.standardInput = FileHandle.nullDevice
        let answer = Answer()
        output.fileHandleForReading.readabilityHandler = { handle in
            let data = handle.availableData
            if answer.append(data) || data.isEmpty { handle.readabilityHandler = nil }
        }
        defer { output.fileHandleForReading.readabilityHandler = nil }
        do { try process.run() } catch { return nil }
        let path = answer.wait(timeout)
        // An interactive shell ignores SIGTERM.
        if path == nil, process.isRunning { kill(process.processIdentifier, SIGKILL) }
        return path
    }

    /// The shell's output so far, until it holds the answer or ends.
    private final class Answer: @unchecked Sendable {
        private let lock = NSLock()
        private let ended = DispatchSemaphore(value: 0)
        private var text = Data()
        private var path: String?

        /// Whether the answer is complete with `data`; empty data is the end.
        func append(_ data: Data) -> Bool {
            lock.withLock {
                text.append(data)
                let lines = String(decoding: text, as: UTF8.self).components(separatedBy: "\n")
                if let end = lines.lastIndex(of: marker + "end"),
                   let begin = lines[..<end].lastIndex(where: { $0.hasSuffix(marker + "begin") }),
                   begin + 1 < end, lines[begin + 1].contains("/") {
                    path = lines[begin + 1]
                }
                if path != nil || data.isEmpty { ended.signal() }
                return path != nil
            }
        }

        func wait(_ timeout: TimeInterval) -> String? {
            _ = ended.wait(timeout: .now() + timeout)
            return lock.withLock { path }
        }
    }

    private static func shell() -> String {
        if let shell = getenv("SHELL") { return String(cString: shell) }
        if let user = getpwuid(getuid()), let shell = user.pointee.pw_shell { return String(cString: shell) }
        return "/bin/zsh"
    }

    /// The user's language as a locale the C library has. Without one, a shell
    /// in the terminal takes accented letters for bytes.
    private static func language() -> String {
        let locale = Locale.current
        if let language = locale.language.languageCode?.identifier, let region = locale.region?.identifier {
            let name = "\(language)_\(region).UTF-8"
            if let known = newlocale(LC_CTYPE_MASK, name, nil) {
                freelocale(known)
                return name
            }
        }
        return "en_US.UTF-8"
    }
}
#endif
