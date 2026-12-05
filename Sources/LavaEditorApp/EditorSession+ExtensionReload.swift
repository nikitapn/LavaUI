import Foundation
import LavaExplorerCore
import LavaUI

/// The watch on the extensions folder: what lets an extension's author
/// rebuild a `view.wasm` and see it in the open tab without Extensions →
/// Reload Extensions.
final class ExtensionFiles {
    var watcher: FolderWatcher?
    /// Each watched folder, and the extension folder it stands for: the
    /// folder itself, or the folder a file in it links to (an extension
    /// installed as symlinks into its build output). The extensions folder
    /// itself maps to "".
    var watched: [String: String] = [:]
    /// Extension folders changed since the last reload, gathered while the
    /// UI loop catches up.
    var changed: Set<String> = []
    var scheduled = false

    deinit { watcher?.stop() }
}

private final class ExtensionSessionRef: @unchecked Sendable {
    weak var session: EditorSession?
    init(_ session: EditorSession) { self.session = session }
}

extension EditorSession {
    /// Starts watching the installed extensions; a change reloads them, and
    /// restarts the open views of the extensions that changed.
    func startExtensionWatcher() {
        let owner = ExtensionSessionRef(self)
        let models = ModelCommands(
            runtime: workspaceExtensions, log: extensionLog.sink, actions: extensionActionHandler,
            notices: { id, notice in MainQueue.async { owner.session?.sectionNotice(notice, from: id) } },
            restarted: { id in MainQueue.async { owner.session?.sectionModelRestarted(id) } },
            intent: extensionSettingsRelay.intent)
        modelCommands = models
        // Already on the main queue: the relay hops there before calling.
        extensionSettingsRelay.onPrompt { extensionID, request, allowed, respond in
            guard let session = owner.session else { return respond(nil) }
            session.showPrompt(request, from: extensionID, allowed: allowed, respond: respond)
        }
        languageServers.processes = SettingsServerProcesses(
            base: ModelLanguageServerProcesses(base: processes, models: models), context: settingsServerContext)
        let terminal = self.terminal
        extensionLog.isShown = { [weak terminal] in terminal?.isOpen == true && terminal?.content == .extensions }
        // Long enough quiet for a linker or a `cp` to finish writing; a
        // module read half-written fails and the next event reloads again.
        extensionFiles.watcher = FolderWatcher(quiet: 0.4, patience: 2.0) { folders in
            MainQueue.async { owner.session?.extensionFoldersChanged(folders) }
        }
        watchExtensionFolders()
        for problem in extensions.errors { extensionLog.sink.failure(problem, from: "extensions") }
    }

    private func watchExtensionFolders() {
        let root = ExtensionCatalog.directory.path
        var watched = [root: ""]
        let files = FileManager.default
        for bundle in (try? files.contentsOfDirectory(atPath: root)) ?? [] where !bundle.hasPrefix(".") {
            let folder = root + "/" + bundle
            let real = URL(fileURLWithPath: folder).resolvingSymlinksInPath().path
            watched[real] = folder
            for name in (try? files.contentsOfDirectory(atPath: real)) ?? []
            where name.hasSuffix(".wasm") || name == "extension.json" {
                let target = URL(fileURLWithPath: real + "/" + name).resolvingSymlinksInPath()
                let parent = target.deletingLastPathComponent().path
                if parent != real, watched[parent] == nil { watched[parent] = folder }
            }
        }
        extensionFiles.watched = watched
        extensionFiles.watcher?.watch(Set(watched.keys))
    }

    private func extensionFoldersChanged(_ folders: Set<String>) {
        for folder in folders {
            guard let bundle = extensionFiles.watched[folder] else { continue }
            extensionFiles.changed.insert(bundle)
        }
        guard !extensionFiles.scheduled, !extensionFiles.changed.isEmpty else { return }
        extensionFiles.scheduled = true
        let owner = ExtensionSessionRef(self)
        MainQueue.async {
            guard let self = owner.session else { return }
            let bundles = self.extensionFiles.changed
            self.extensionFiles.changed.removeAll()
            self.extensionFiles.scheduled = false
            self.reloadExtensions(changedFolders: bundles)
        }
    }

    /// The folder a model serving commands runs in: the open folder, else
    /// the workspace file's, else the front tab's.
    var extensionWorkspaceRoot: String {
        project?.tree.root.path ?? workspaceURL?.deletingLastPathComponent().path
            ?? active.url?.deletingLastPathComponent().path ?? FileManager.default.currentDirectoryPath
    }

    /// Extensions → Reload Extensions, or a change on disk (`changedFolders`,
    /// the extension folders that changed; "" for the extensions folder
    /// itself — one added or removed). Reads the catalog again and starts
    /// again every open WASM view of a changed extension — all of them when
    /// asked from the menu — so it runs the module as it is now.
    func reloadExtensions(changedFolders: Set<String>? = nil) {
        let before = Dictionary(extensions.commands.map { ($0.extensionID, $0.library.deletingLastPathComponent().path) },
                                uniquingKeysWith: { first, _ in first })
        let listedBefore = Set(extensions.installed.map(\.folder.lastPathComponent))
        modelCommands?.stopAll()
        extensions = ExtensionCatalog.discover(isEnabled: isExtensionEnabled)
        // A reloaded model sets its overlays again when it starts.
        serverOverlays.removeAll()
        // Declarations may have changed; running models get the new values.
        refreshExtensionSettings()
        languageServers.extensionsReloaded()
        problems.clearExtensions()
        refreshSettingsServer()
        watchExtensionFolders()

        var folderOf = before
        for installed in extensions.commands {
            folderOf[installed.extensionID] = installed.library.deletingLastPathComponent().path
        }
        func changed(_ id: String) -> Bool {
            guard let changedFolders else { return true }
            return folderOf[id].map(changedFolders.contains) ?? true
        }
        var restarted = Set<String>()
        for preview in documents.compactMap(\.preview) + [sidePreview].compactMap({ $0 }) {
            if let id = preview.guestExtensionID, changed(id) {
                preview.restartGuest()
                restarted.insert(id)
            } else if changedFolders == nil {
                preview.invalidate()
            }
        }
        restarted.formUnion(restartSidebarGuests(where: changed))
        // The models behind them were stopped above; the next body makes the
        // sections again, from the catalog as it is now.
        sectionModels.removeAll()
        // Marks of an extension gone go now; the rest are asked again.
        mergeDecorations()
        refreshDecorations()
        refreshActivePreview()
        actionSnapshot = nil
        refreshLineActions()
        scheduleLanguageSync()

        // A shortcut the editor already uses stays the editor's; say so,
        // or the extension's author is left wondering why the key is dead.
        let builtIn = Set(commandMenu().resolve().model.menus
            .filter { $0.id.raw != "extensions" }
            .flatMap(\.allItems).compactMap(\.shortcut))
        let clashes = extensions.commands.compactMap { installed -> String? in
            guard let shortcut = installed.command.keyShortcut, builtIn.contains(shortcut) else { return nil }
            return "\(installed.command.title): \(shortcut.label) is the editor's own, so it was left off."
        }
        // A reload of some extensions reports theirs: one broken extension
        // should not speak up every time another is turned on, off or
        // removed. The folder itself changing ("") is one added or removed:
        // what is new is what to report.
        var reported = Set((changedFolders ?? []).filter { !$0.isEmpty }
            .map { URL(fileURLWithPath: $0).lastPathComponent })
        if changedFolders?.contains("") == true {
            reported.formUnion(extensions.installed.map(\.folder.lastPathComponent).filter { !listedBefore.contains($0) })
        }
        let errors = changedFolders == nil ? extensions.errors
            : extensions.errors.filter { error in reported.contains(where: { error.hasPrefix($0 + ": ") }) }
        let problems = errors + clashes
        let log = extensionLog.sink
        for problem in problems { log.failure(problem, from: "extensions") }

        let changedIDs = Set(folderOf.keys.filter(changed))
        let what = changedFolders == nil ? "Reloaded \(extensions.commands.count) extension commands"
            : "Reloaded " + (changedIDs.isEmpty ? "extensions" : changedIDs.sorted().joined(separator: ", "))
        log.info(restarted.isEmpty ? what : what + "; restarted " + restarted.sorted().joined(separator: ", "))
        notice = problems.isEmpty ? what : problems.joined(separator: "\n")
    }
}
