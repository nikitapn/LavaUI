import Foundation
import LavaEditorSettings
import LavaFontCore
import LavaLSPCore
import LavaSettingsLanguageServer
import LavaUI

/// The editor's own settings files — `editor.json` and a folder's
/// `.lava/settings.json` — served by `SettingsLanguageServer` in this
/// process, through the same client as clangd: completion, hover and the
/// settings check as you type.
///
/// The client starts it as a "command" this wrapper catches before any
/// process is spawned; anything else goes on to `base`. Settings files are
/// always this machine's, so a remote window runs it here too.
struct SettingsServerProcesses: WorkspaceProcesses {
    static let marker = "\u{0}lava-settings-lsp"

    let base: any WorkspaceProcesses
    let context: SettingsServerContextBox

    func languageServer(
        command: [String], directory: URL,
        output: @escaping @Sendable (Data) -> Void,
        diagnostics: @escaping @Sendable (Data) -> Void,
        failed: @escaping @Sendable (String) -> Void,
        exited: @escaping @Sendable (ServerExit) -> Void
    ) throws -> any WorkspaceProcess {
        guard command == [Self.marker] else {
            return try base.languageServer(command: command, directory: directory, output: output,
                                           diagnostics: diagnostics, failed: failed, exited: exited)
        }
        let context = self.context
        let server = SettingsLanguageServer.make(context: { context.value })
        // `languageServer` is synchronous; connecting the server is not, and
        // takes no time.
        let box = ProcessBox()
        let ready = DispatchSemaphore(value: 0)
        Task {
            box.process = SettingsServerProcess(await InProcessLanguageServer(server, output: output), exited: exited)
            ready.signal()
        }
        ready.wait()
        return box.process!
    }

    static var config: LanguageServerConfig {
        LanguageServerConfig(name: SettingsLanguageServer.name, command: [marker],
                             languages: [SettingsLanguageServer.languageID])
    }

    /// Whether `url` is one of the files this server takes.
    static func serves(_ url: URL) -> Bool {
        let path = url.standardizedFileURL.path
        return path == AppSettings.directoryURL.appendingPathComponent("editor.json").standardizedFileURL.path
            || path.hasSuffix("/.lava/settings.json")
    }

    private final class ProcessBox: @unchecked Sendable { var process: SettingsServerProcess? }
}

private final class SettingsServerProcess: WorkspaceProcess, @unchecked Sendable {
    private let server: InProcessLanguageServer
    private let exited: @Sendable (ServerExit) -> Void
    private let lock = NSLock()
    private var ended = false

    init(_ server: InProcessLanguageServer, exited: @escaping @Sendable (ServerExit) -> Void) {
        self.server = server
        self.exited = exited
    }

    func write(_ data: Data) throws { server.write(data) }

    /// The client closes stdin after `exit`; a process would end then.
    func closeInput() {
        server.closeInput()
        end()
    }

    func kill() {
        server.kill()
        end()
    }

    private func end() {
        guard lock.withLock({ () -> Bool in
            defer { ended = true }
            return !ended
        }) else { return }
        exited(ServerExit(status: 0, signaled: false))
    }
}

/// What the settings server reads for each request, replaced whenever the
/// editor reads its settings or extensions again.
final class SettingsServerContextBox: @unchecked Sendable {
    private let lock = NSLock()
    private var current: SettingsServerContext

    init(userFile: URL) { current = SettingsServerContext(userFile: userFile) }

    var value: SettingsServerContext { lock.withLock { current } }
    func set(_ context: SettingsServerContext) { lock.withLock { current = context } }
}

extension EditorSession {
    /// Hands the settings server what it cannot read from the file itself:
    /// the other settings file, extensions' declarations, language ids and
    /// fonts. After every settings load and extension reload.
    func refreshSettingsServer() {
        let folderFile = (project?.tree.root ?? workspaceURL?.deletingLastPathComponent())
            .map { $0.appendingPathComponent(".lava/settings.json") }
        let extensionSettings = extensions.installed.compactMap { installed -> SettingsServerContext.ExtensionSettings? in
            guard let declarations = extensions.settings[installed.id], !declarations.isEmpty else { return nil }
            return .init(id: installed.id, name: installed.name, settings: declarations.map {
                .init(key: $0.key, type: $0.type.rawValue, title: $0.title, description: $0.description,
                      defaultValue: $0.defaultValue.flatMap(Self.settingsJSON), scope: $0.scope?.rawValue)
            })
        }
        let languages = Set(Language.builtIn.map(\.rawValue) + DeclaredLanguages.all.map(\.rawValue)
                            + ["cpp", "objective-c", "typescript", "typescriptreact", "javascriptreact"])
            .subtracting(["plain"])
        settingsServerContext.set(SettingsServerContext(
            userFile: settingsFiles.user, folderFile: folderFile,
            userDocument: settingsFiles.loader.document(at: settingsFiles.user),
            folderDocument: folderFile.flatMap { settingsFiles.loader.document(at: $0) },
            extensions: extensionSettings,
            languageIDs: languages.sorted(),
            fontFamilies: FontCatalog.installed.families.map(\.name).sorted()))
    }

    /// A manifest's default, in the settings files' own JSON type.
    private static func settingsJSON(_ value: JSON) -> LavaEditorSettings.JSONValue? {
        guard let data = try? JSONEncoder().encode(value),
              let document = try? SettingsDocument.parse(Data("{\"v\": ".utf8) + data + Data("}".utf8),
                                                        at: URL(fileURLWithPath: "/"))
        else { return nil }
        return document.value.fields?["v"]
    }
}
