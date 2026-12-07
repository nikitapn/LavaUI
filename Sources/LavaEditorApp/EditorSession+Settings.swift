import Foundation
import LavaEditorSettings
import LavaExplorerCore
import LavaLSPCore
import LavaProjectCore
import LavaUI

/// File I/O and diagnostics are driven by the frame loop, like the project tree.
final class EditorSettingsFiles {
    let user = AppSettings.directoryURL.appendingPathComponent("editor.json")
    var loader = EditorSettingsLoader()
    var effective = EditorSettings()
    var watcher: FolderWatcher?
    var reloadScheduled = false
    var migrationMessage: String?
    var activeMessages: [String] = []
    var pendingMessages: [String] = []

    deinit { watcher?.stop() }
}

private final class SettingsSessionRef: @unchecked Sendable {
    weak var session: EditorSession?
    init(_ session: EditorSession) { self.session = session }
}

extension EditorSession {
    private var folderSettingsURL: URL? {
        let root = project?.tree.root ?? workspaceURL?.deletingLastPathComponent()
        return root?.appendingPathComponent(".lava", isDirectory: true)
            .appendingPathComponent("settings.json")
    }

    func startEditorSettings() {
        let migrationKey = "editorPreferencesMigrated"
        if AppSettings.bool(forKey: migrationKey) != true {
            do {
                try UserSettingsFile.migrate(at: settingsFiles.user, legacyBool: AppSettings.bool(forKey:))
                AppSettings.set(true, forKey: migrationKey)
            } catch {
                settingsFiles.migrationMessage = "\(settingsFiles.user.path):1:1 — \(error.localizedDescription)"
            }
        }
        let owner = SettingsSessionRef(self)
        settingsFiles.watcher = FolderWatcher { _ in
            MainQueue.async { owner.session?.reloadEditorSettings() }
        }
        reloadEditorSettings()
    }

    /// A workspace switch can close one project and restore another in the same frame.
    func scheduleSettingsReload() {
        guard !settingsFiles.reloadScheduled else { return }
        settingsFiles.reloadScheduled = true
        let owner = SettingsSessionRef(self)
        MainQueue.async {
            guard let session = owner.session, session.settingsFiles.reloadScheduled else { return }
            session.reloadEditorSettings()
        }
    }

    func reloadEditorSettings() {
        settingsFiles.reloadScheduled = false
        let folder = folderSettingsURL
        let files = [settingsFiles.user] + [folder].compactMap { $0 }
        settingsFiles.watcher?.watch(Set(files.flatMap(Self.settingsWatchPaths)))
        let (settings, diagnostics) = settingsFiles.loader.load(user: settingsFiles.user, folder: folder)
        settingsFiles.effective = settings
        // Its file sits beside editor.json, so the same watch brings its
        // changes; a workspace switch comes through here too.
        syncExtensionEnablement()
        applyEditorPreferences(settings.editor)
        languageServers.settingsChanged()
        scheduleLanguageSync()

        var messages = [settingsFiles.migrationMessage].compactMap { $0 }
        do { try reloadProfiles() }
        catch { messages.append("\(profilesFile.path) — \(error.localizedDescription)") }
        messages += diagnostics.map(\.localizedDescription)
        messages += installFileAssociations(settings)
        messages += refreshExtensionSettings()
        if let warning = fontSettingsWarning {
            let location = settings.origin(at: ["editor", "fontFamily"])?.location?.description
                ?? "Built-in editor.fontFamily"
            messages.append("\(location) — warning: \(warning)")
        }
        reportSettingsMessages(messages)
        refreshSettingsServer()
    }

    /// Puts `editor.fileAssociations` into effect, and says which patterns
    /// name a language nothing here knows — no colours for it and no
    /// language server serving it.
    private func installFileAssociations(_ settings: EditorSettings) -> [String] {
        let patterns = settings.editor.fileAssociations
        LanguageAssociations.install(FileAssociations(patterns))
        let served = Set(settings.servers.values.flatMap(\.languages))
        return patterns.keys.sorted().compactMap { pattern in
            let id = patterns[pattern]!.lowercased()
            guard Language.named(id) == nil, !served.contains(id) else { return nil }
            let location = settings.origin(at: ["editor", "fileAssociations", pattern])?.location?.description
                ?? "editor.fileAssociations"
            return "\(location) — warning: no language '\(id)': \(pattern) files open as plain text"
        }
    }

    private static func settingsWatchPaths(for file: URL) -> [String] {
        // Watch ancestors to catch a settings directory created or replaced by another editor.
        [file, file.resolvingSymlinksInPath()].flatMap { file -> [String] in
            var directory = file.deletingLastPathComponent()
            // Settings are this machine's whatever folder the window has.
            while !LocalWorkspaceFiles().isDirectory(directory) {
                let parent = directory.deletingLastPathComponent()
                guard parent.path != directory.path else { return [] }
                directory = parent
            }
            return [directory.path, directory.deletingLastPathComponent().path]
        }
    }

    private func reportSettingsMessages(_ messages: [String]) {
        let pending = settingsFiles.pendingMessages
        settingsFiles.pendingMessages = messages.filter {
            pending.contains($0) || !settingsFiles.activeMessages.contains($0)
        }
        settingsFiles.activeMessages = messages
        guard pending.isEmpty, !settingsFiles.pendingMessages.isEmpty else { return }
        // Startup can open a file after loading settings, and opening a tab clears the notice.
        let owner = SettingsSessionRef(self)
        MainQueue.async {
            guard let session = owner.session else { return }
            let messages = session.settingsFiles.pendingMessages
            session.settingsFiles.pendingMessages = []
            guard !messages.isEmpty else { return }
            session.notice = ([session.notice].compactMap { $0 } + messages).joined(separator: " • ")
        }
    }

    /// Resolves every installed extension's settings from the files as
    /// last loaded and hands them to its running models. The problems, for
    /// the notice bar.
    @discardableResult
    func refreshExtensionSettings() -> [String] {
        let user = settingsFiles.loader.document(at: settingsFiles.user)
        let folder = folderSettingsURL.flatMap { settingsFiles.loader.document(at: $0) }
        var values: [String: [UInt8]] = [:]
        var problems: [String] = []
        for (id, declarations) in extensions.settings {
            let resolved = ExtensionSettings.resolve(declarations, extensionID: id, user: user, folder: folder)
            values[id] = ExtensionSettings.encoded(resolved.values)
            problems += resolved.problems
        }
        extensionSettingsRelay.update(values)
        return problems
    }

    /// `ModelSettings.set` from `extensionID`'s model: a key its manifest
    /// declares, a value of its type, a file its scope allows. Empty
    /// `value` bytes remove the key. Refusals go to the Extension Log.
    func setExtensionSetting(_ key: String, value bytes: [UInt8], inUserFile: Bool, from extensionID: String) {
        let origin = extensionID + "/model"
        guard let declaration = extensions.settings[extensionID]?.first(where: { $0.key == key }) else {
            extensionLog.sink.failure("Cannot set \(key): the manifest declares no such setting.", from: origin)
            return
        }
        guard declaration.allows(inUserFile ? .user : .folder) else {
            extensionLog.sink.failure("Cannot set \(key) in the \(inUserFile ? "user" : "folder") settings: "
                                      + "it is a \(declaration.scope?.rawValue ?? "") setting.", from: origin)
            return
        }
        var value: JSON?
        if !bytes.isEmpty {
            guard let decoded = try? JSONDecoder().decode(JSON.self, from: Data(bytes)), declaration.accepts(decoded) else {
                extensionLog.sink.failure("Cannot set \(key): it must be \(declaration.typeDescription).", from: origin)
                return
            }
            value = decoded
        }
        guard let file = inUserFile ? settingsFiles.user : folderSettingsURL else {
            extensionLog.sink.failure("Cannot set \(key) in the folder settings: no folder is open.", from: origin)
            return
        }
        do {
            try UserSettingsFile.setExtensionSetting(extensionID, key, to: value.map(ExtensionSettings.settingsValue),
                                                     at: file)
            extensionLog.sink.info("Set \(key) in \(file.path)", from: origin)
            reloadEditorSettings()
        } catch {
            extensionLog.sink.failure("Cannot set \(key) in \(file.path): \(error.localizedDescription)", from: origin)
        }
    }

    func setEditorSetting(_ key: EditorToggle, to value: Bool) {
        let user = settingsFiles.user
        do {
            try UserSettingsFile.set(key, to: value, at: user)
            reloadEditorSettings()
            if let location = settingsFiles.effective.folderOverride(for: key) {
                notice = "\(location) — The folder setting for \(key.path.joined(separator: ".")) wins. Updated \(user.path)."
            }
        } catch {
            showSettingsFileError(error, at: user)
        }
    }

    func setEditorFont(_ choice: FontChoice) {
        let user = settingsFiles.user
        do {
            try UserSettingsFile.setFont(family: choice.family, size: choice.size, at: user)
            scheduleSettingsReload()
            let overridden = ["fontFamily", "fontSize"].compactMap { key in
                settingsFiles.effective.folderEditorOverride(for: key).map {
                    "\($0) — The folder setting for editor.\(key) wins."
                }
            }
            if !overridden.isEmpty {
                notice = (overridden + ["Updated \(user.path)."]).joined(separator: " • ")
            }
        } catch {
            showSettingsFileError(error, at: user)
        }
    }

    func openUserSettings() { openSettingsFile(settingsFiles.user) }

    func openFolderSettings() {
        if let folder = folderSettingsURL { openSettingsFile(folder) }
    }

    private func openSettingsFile(_ file: URL) {
        do {
            try UserSettingsFile.createIfMissing(at: file)
            open([file])
            reloadEditorSettings()
        } catch {
            showSettingsFileError(error, at: file)
        }
    }

    private func showSettingsFileError(_ error: Error, at file: URL) {
        notice = (error as? SettingsDiagnostic)?.localizedDescription
            ?? "\(file.path):1:1 — \(error.localizedDescription)"
    }
}
