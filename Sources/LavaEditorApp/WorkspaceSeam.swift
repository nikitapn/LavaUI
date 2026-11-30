import Foundation
import LavaGitCore
import LavaLSPCore
import LavaProjectCore
import LavaTerminal
#if canImport(LavaEditorRemote)
import LavaEditorRemote
#endif

/// Everything a window does to its folder, chosen once for the window: this
/// machine's `Local…` implementations, or a host's (docs/lavaeditor-remote.md).
struct WorkspaceSeam {
    var files: any WorkspaceFiles
    var search: any WorkspaceSearch
    var git: any WorkspaceGit
    var processes: any WorkspaceProcesses
    var terminals: any WorkspaceTerminals
    /// The host's name, for a remote folder.
    var host: String?

    static var local: WorkspaceSeam {
        WorkspaceSeam(files: LocalWorkspaceFiles(), search: LocalWorkspaceSearch(), git: LocalWorkspaceGit(),
                      processes: LocalWorkspaceProcesses(), terminals: LocalWorkspaceTerminals(), host: nil)
    }

    #if canImport(LavaEditorRemote)
    /// A folder on `host`. Language servers and shells are not on the host
    /// yet (phase 3), and never fall back to this machine.
    static func remote(_ workspace: RemoteWorkspace, host: String) -> WorkspaceSeam {
        WorkspaceSeam(files: workspace.files, search: workspace.search, git: workspace.git,
                      processes: RemoteWorkspaceProcesses(host: host), terminals: NoTerminals(),
                      host: host)
    }
    #endif
}

/// A window whose shells cannot run anywhere yet: the panel opens none.
struct NoTerminals: WorkspaceTerminals {
    func shell(
        cols: Int, rows: Int, directory: String?,
        onData: @escaping @Sendable (Data) -> Void,
        onExit: @escaping @Sendable (Int32) -> Void
    ) -> (any WorkspaceTerminal)? {
        nil
    }
}
