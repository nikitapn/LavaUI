import Foundation
import LavaExplorerCore
import LavaProjectCore
import LavaUI

/// Turning extensions on and off, globally and per workspace, and
/// uninstalling them — what the extension manager asks for.
///
/// The choices live in `editor-extensions.json` beside `editor.json`, the
/// editor's own, never in the folder's `.lava/`: a repository must not turn
/// on code (`ExtensionEnablement`).
extension EditorSession {
    static var extensionEnablementURL: URL {
        AppSettings.directoryURL.appendingPathComponent("editor-extensions.json")
    }

    /// For the catalog a session starts with, before it knows its folder:
    /// the global choices. The folder's own arrive with the first settings
    /// load, which reloads only what they change.
    static func globallyEnabledExtensions() -> (String) -> Bool {
        let state = (try? ExtensionEnablement.load(from: extensionEnablementURL)) ?? ExtensionEnablement()
        return { state.isEnabled($0, in: nil) }
    }

    /// What this window is, for per-workspace choices: nil for a window with
    /// no folder, which has only the global ones.
    var extensionWorkspace: ExtensionEnablement.Workspace? {
        if let remoteHost {
            guard let root = project?.tree.root.standardizedFileURL.path else { return nil }
            return .remote(host: remoteHost, path: root)
        }
        switch sessionDestination {
        case .workspace(let url): return .workspaceFile(url.standardizedFileURL.path)
        case .folder(let url): return .folder(url.standardizedFileURL.path)
        case .implicit: return nil
        }
    }

    func isExtensionEnabled(_ id: String) -> Bool {
        extensionEnablement.isEnabled(id, in: extensionWorkspace)
    }

    func extensionState(_ id: String) -> ExtensionEnablement.State {
        extensionEnablement.state(of: id, in: extensionWorkspace)
    }

    /// Reads the choices again and reloads the extensions whose state for
    /// this window changed. Called with every settings load: on start, on a
    /// workspace switch, and when the file changes — from this window or
    /// another.
    func syncExtensionEnablement() {
        do {
            extensionEnablement = try ExtensionEnablement.load(from: Self.extensionEnablementURL)
        } catch {
            // Keep what was read last rather than turn everything on.
            extensionLog.sink.failure("\(Self.extensionEnablementURL.path): \(error.localizedDescription)",
                                      from: "extensions")
            return
        }
        let changed = extensions.installed.filter { $0.enabled != isExtensionEnabled($0.id) }
        guard !changed.isEmpty else { return }
        reloadExtensions(changedFolders: Set(changed.map(\.folder.path)))
    }

    enum ExtensionChoice {
        case enable, disable, enableInWorkspace, disableInWorkspace, useGlobal
    }

    /// The manager's status menu. Written to the file, then applied here at
    /// once; other windows follow through their watch.
    func setExtension(_ id: String, _ choice: ExtensionChoice) {
        var state = extensionEnablement
        switch (choice, extensionWorkspace) {
        case (.enable, _): state.setGlobal(id, enabled: true)
        case (.disable, _): state.setGlobal(id, enabled: false)
        case (.enableInWorkspace, let workspace?): state.setWorkspace(id, enabled: true, in: workspace)
        case (.disableInWorkspace, let workspace?): state.setWorkspace(id, enabled: false, in: workspace)
        case (.useGlobal, let workspace?): state.useGlobal(id, in: workspace)
        case (.enableInWorkspace, nil), (.disableInWorkspace, nil), (.useGlobal, nil): return
        }
        // A global choice under a workspace's own would change nothing
        // here, which reads as a broken button: the global one is what was
        // asked for, so it replaces this workspace's.
        if choice == .enable || choice == .disable, let workspace = extensionWorkspace {
            state.useGlobal(id, in: workspace)
        }
        save(state)
    }

    /// Moves the extension's folder to the Trash, or for one installed as a
    /// link to its build output, removes only the link. Forgets its choices.
    func uninstallExtension(_ id: String) {
        guard let installed = extensions.installed.first(where: { $0.id == id }) else { return }
        do {
            if installed.linkTarget != nil {
                try FileManager.default.removeItem(atPath: installed.folder.path)
            } else {
                try TrashCan().trash(installed.folder.path)
            }
        } catch {
            notice = "Could not uninstall \(installed.name): \(error.localizedDescription)"
            return
        }
        var state = extensionEnablement
        state.forget(id)
        save(state)
        extensionLog.sink.info(installed.linkTarget == nil
            ? "Uninstalled \(id): \(installed.folder.path) is in the Trash"
            : "Uninstalled \(id): removed the link to \(installed.linkTarget!.path)", from: "extensions")
        // The folder watch would notice too; do not leave its commands up
        // until then.
        reloadExtensions(changedFolders: [installed.folder.path])
        notice = "Uninstalled \(installed.name)"
    }

    private func save(_ state: ExtensionEnablement) {
        do {
            try state.save(to: Self.extensionEnablementURL)
        } catch {
            notice = "Could not save \(Self.extensionEnablementURL.path): \(error.localizedDescription)"
            return
        }
        extensionEnablement = state
        syncExtensionEnablement()
    }
}
