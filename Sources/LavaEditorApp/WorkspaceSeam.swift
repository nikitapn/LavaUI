import Foundation
import LavaGitCore
import LavaLSPCore
import LavaProjectCore
import LavaTermCore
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
    var extensions: any WorkspaceExtensions
    /// The host's name, for a remote folder.
    var host: String?

    static var local: WorkspaceSeam {
        WorkspaceSeam(files: LocalWorkspaceFiles(), search: LocalWorkspaceSearch(), git: LocalWorkspaceGit(),
                      processes: LocalWorkspaceProcesses(), terminals: LocalWorkspaceTerminals(),
                      extensions: LocalWorkspaceExtensions(), host: nil)
    }

    #if canImport(LavaEditorRemote)
    /// A folder on `host`, with its language servers, shells and extension
    /// models there too.
    static func remote(_ workspace: RemoteWorkspace, host: String) -> WorkspaceSeam {
        WorkspaceSeam(files: workspace.files, search: workspace.search, git: workspace.git,
                      processes: workspace.processes, terminals: workspace.terminals,
                      extensions: RemoteWorkspaceExtensionsAdapter(remote: workspace.extensions), host: host)
    }
    #endif
}
