import Foundation

/// Starting the shells of the folder the editor has open.
///
/// The last piece of the seam remote workspaces need, beside the files,
/// search, git and language servers (docs/lavaeditor-remote.md). For a remote
/// folder the shell runs on the host, in a PTY there, and what crosses is
/// bytes both ways plus a size: the screen — parsing, scrollback, selection
/// — stays in the editor, which is what keeps typing in it instant.
public protocol WorkspaceTerminals: Sendable {
    /// `$SHELL` in a new PTY of `cols` × `rows`, in `directory` when given.
    /// `onData` hears what it writes, from a thread of its own; `onExit` its
    /// exit status, once. Nil when it could not be started.
    func shell(
        cols: Int, rows: Int, directory: String?,
        onData: @escaping @Sendable (Data) -> Void,
        onExit: @escaping @Sendable (Int32) -> Void
    ) -> (any WorkspaceTerminal)?
}

/// A shell started by `WorkspaceTerminals`.
public protocol WorkspaceTerminal: AnyObject, Sendable {
    /// The shell's process id, while it runs, when it runs on this machine —
    /// what telling which terminal a local program runs in needs. Nil for a
    /// shell elsewhere, whose pid means nothing here.
    var shellPid: pid_t? { get }
    func write(_ data: Data)
    func resize(cols: Int, rows: Int)
    /// Ends the shell and closes the PTY.
    func stop()
}

/// PTYs on this machine.
public struct LocalWorkspaceTerminals: WorkspaceTerminals {
    private let command: [String]?

    public init() { command = nil }

    /// Runs an executable directly in the PTY, with its arguments.
    public init(executable: String, arguments: [String]) {
        command = [executable] + arguments
    }

    public func shell(
        cols: Int, rows: Int, directory: String?,
        onData: @escaping @Sendable (Data) -> Void,
        onExit: @escaping @Sendable (Int32) -> Void
    ) -> (any WorkspaceTerminal)? {
        let session = PtySession(onData: onData, onExit: onExit)
        return session.start(cols: cols, rows: rows, directory: directory, command: command) ? session : nil
    }
}

extension PtySession: WorkspaceTerminal {
    public var shellPid: pid_t? { childPid > 0 ? childPid : nil }
}
