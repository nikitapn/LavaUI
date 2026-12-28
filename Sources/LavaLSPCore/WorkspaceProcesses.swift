import Foundation
import LavaSystem
#if os(Linux)
import Glibc
#else
import Darwin
#endif

/// Starting the language servers of the folder the editor has open.
///
/// The fourth piece of the seam remote workspaces need, beside
/// `WorkspaceFiles`, `WorkspaceSearch` and `WorkspaceGit`
/// (docs/lavaeditor-remote.md). A language server reads the project's files
/// and its build, so for a remote folder it runs on the host. What crosses is
/// bytes: the client — framing, requests and replies, restarts, the
/// semantic-token cache — stays in the editor, and talks JSON-RPC to these
/// bytes as it does to a local pipe.
public protocol WorkspaceProcesses: Sendable {
    /// Starts `command` in `directory` with its standard streams piped.
    ///
    /// `output` and `diagnostics` hear stdout and stderr in order, each from
    /// a thread of its own. `failed` hears a read that went wrong. `exited`
    /// comes once, after the process ended and its output was delivered — or
    /// half a second after it ended, since a child it left behind can hold
    /// the pipe open.
    func languageServer(
        command: [String], directory: URL,
        output: @escaping @Sendable (Data) -> Void,
        diagnostics: @escaping @Sendable (Data) -> Void,
        failed: @escaping @Sendable (String) -> Void,
        exited: @escaping @Sendable (ServerExit) -> Void
    ) throws -> any WorkspaceProcess
}

/// A process started by `WorkspaceProcesses`.
public protocol WorkspaceProcess: AnyObject, Sendable {
    /// Writes to its stdin. Blocks until the bytes are taken; throws once
    /// the process can no longer read them.
    func write(_ data: Data) throws
    /// Closes its stdin, which is how a server is told no more is coming.
    func closeInput()
    /// Ends it now.
    func kill()
}

/// Processes on this machine.
public struct LocalWorkspaceProcesses: WorkspaceProcesses {
    /// What servers start with; nil for this process's own. A remote host
    /// passes a login shell's, since it was started by `ssh` with a
    /// non-login `PATH` that has no toolchain on it.
    public var environment: [String: String]?

    public init(environment: [String: String]? = nil) {
        self.environment = environment
    }

    public func languageServer(
        command: [String], directory: URL,
        output: @escaping @Sendable (Data) -> Void,
        diagnostics: @escaping @Sendable (Data) -> Void,
        failed: @escaping @Sendable (String) -> Void,
        exited: @escaping @Sendable (ServerExit) -> Void
    ) throws -> any WorkspaceProcess {
        try LocalProcess(command: command, directory: directory, environment: environment, output: output,
                         diagnostics: diagnostics, failed: failed, exited: exited)
    }
}

final class LocalProcess: WorkspaceProcess, @unchecked Sendable {
    private let process = Process()
    private let input = Pipe()
    private let stdout = Pipe()
    private let stderr = Pipe()

    init(command: [String], directory: URL, environment: [String: String]? = nil,
         output: @escaping @Sendable (Data) -> Void,
         diagnostics: @escaping @Sendable (Data) -> Void,
         failed: @escaping @Sendable (String) -> Void,
         exited: @escaping @Sendable (ServerExit) -> Void) throws {
        guard let executable = command.first, !executable.isEmpty else { throw LSPClientError.emptyCommand }
        if executable.contains("/") {
            process.setCommand(URL(fileURLWithPath: executable, relativeTo: directory).absoluteURL,
                               Array(command.dropFirst()))
        } else {
            process.setCommand(URL(fileURLWithPath: "/usr/bin/env"), command)
        }
        process.currentDirectoryURL = directory
        if var environment {
            // `/usr/bin/env` looks the command up on this PATH.
            environment["PWD"] = directory.path
            process.environment = environment
        }
        #if os(macOS)
        // SIGPIPE goes to the whole process here, so blocking it on the
        // writing thread, as `write` does, leaves another one to die of it.
        _ = fcntl(input.fileHandleForWriting.fileDescriptor, F_SETNOSIGPIPE, 1)
        #endif
        process.standardInput = input
        process.standardOutput = stdout
        process.standardError = stderr
        let readers = DispatchGroup()
        readers.enter()
        readers.enter()
        process.terminationHandler = { process in
            let status = ServerExit(status: process.terminationStatus,
                                    signaled: process.terminationReason == .uncaughtSignal)
            Thread.detachNewThread {
                // Deliver replies already in the pipe before failing pending requests.
                // A descendant may have inherited a pipe, so EOF gets a deadline.
                _ = readers.wait(timeout: .now() + .milliseconds(500))
                exited(status)
            }
        }
        try process.run()

        let out = stdout.fileHandleForReading
        Thread.detachNewThread {
            defer {
                try? out.close()
                readers.leave()
            }
            do {
                try Self.read(out, receive: output)
            } catch {
                failed(String(describing: error))
            }
        }
        let err = stderr.fileHandleForReading
        Thread.detachNewThread {
            defer {
                try? err.close()
                readers.leave()
            }
            try? Self.read(err, receive: diagnostics)
        }
    }

    func write(_ data: Data) throws {
        // A server can exit between queuing a write and reaching the pipe:
        // SIGPIPE is blocked for this write, and one it raised is consumed
        // (on macOS the pipe raises none),
        // so the failure is an error here rather than the editor's death.
        var blocked = sigset_t()
        var previous = sigset_t()
        sigemptyset(&blocked)
        sigaddset(&blocked, SIGPIPE)
        pthread_sigmask(SIG_BLOCK, &blocked, &previous)
        defer {
            var pending = sigset_t()
            sigpending(&pending)
            if sigismember(&pending, SIGPIPE) == 1 && sigismember(&previous, SIGPIPE) == 0 {
                var signal: Int32 = 0
                sigwait(&blocked, &signal)
            }
            pthread_sigmask(SIG_SETMASK, &previous, nil)
        }
        try input.fileHandleForWriting.write(contentsOf: data)
    }

    func closeInput() {
        try? input.fileHandleForWriting.close()
    }

    func kill() {
        if process.isRunning {
            #if os(Linux)
            _ = Glibc.kill(process.processIdentifier, SIGKILL)
            #else
            _ = Darwin.kill(process.processIdentifier, SIGKILL)
            #endif
        }
    }

    private static func read(_ handle: FileHandle, receive: (Data) throws -> Void) throws {
        var buffer = [UInt8](repeating: 0, count: 16 * 1024)
        while true {
            #if os(Linux)
            let count = Glibc.read(handle.fileDescriptor, &buffer, buffer.count)
            #else
            let count = Darwin.read(handle.fileDescriptor, &buffer, buffer.count)
            #endif
            if count > 0 {
                try receive(Data(buffer.prefix(count)))
            } else if count == 0 {
                return
            } else if errno != EINTR {
                throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO)
            }
        }
    }
}
