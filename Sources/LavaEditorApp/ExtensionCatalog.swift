import Foundation
import LavaLSPCore
import LavaMenu

struct ExtensionCommand: Decodable, Sendable {
    enum Kind: String, Decodable {
        case command, selectionEdit, documentActions, markdownPreview, embeddedSurface
        /// A LavaUI view in a WASM store inside the editor: the manifest's
        /// `view` module, not its library (`GuestViewPreview`).
        case viewSurface
        /// The same kind of view, as a view of the sidebar of its own: an
        /// icon in the activity bar (`ActivityBar`), no document, running
        /// for the window rather than for a tab.
        case sidebarView
        /// Rows in a section of the Explorer or Source Control, which the
        /// model describes and the editor draws (`ExtensionSection`). Always
        /// the model's: there is nothing for a library or a view to do.
        case sidebarSection
        /// Colours and badges on the Explorer's own rows, which the model
        /// says (`ExtensionDecorations`). The model's too.
        case fileDecorations
        /// What to say about the code under the pointer, in the hover card
        /// a language server's answer goes in (`EditorSession+Assist`).
        /// The model's.
        case hover

        /// Answered by the model alone — no library, no view.
        var isModelOnly: Bool { self == .sidebarSection || self == .fileDecorations || self == .hover }

        /// Served by the manifest's `view` module rather than its library.
        var isView: Bool { self == .viewSurface || self == .sidebarView }
    }

    let id: String
    let title: String
    let kind: Kind
    let languages: [String]?
    let fileExtensions: [String]?
    /// `"Ctrl+Alt+J"`, as `KeyShortcut(label:)` reads it. Only for the kinds
    /// that are menu items — `command` and `selectionEdit`.
    let shortcut: String?
    /// The activity-bar glyph of a `sidebarView`: SVG path data in a 24-unit
    /// box, one string per path, stroked as Lucide's are — the editor's own
    /// icons are drawn the same way (`ActivityBar.glyph`). A single string
    /// is read as one path. Without it the view gets a generic glyph.
    let icon: [String]?
    /// Which panel a `sidebarSection` is in.
    let container: SectionContainer?

    enum SectionContainer: String, Decodable, Sendable {
        case explorer, sourceControl
    }

    private enum CodingKeys: String, CodingKey {
        case id, title, kind, languages, fileExtensions, shortcut, icon, container
    }

    init(from decoder: any Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        id = try c.decode(String.self, forKey: .id)
        title = try c.decode(String.self, forKey: .title)
        kind = try c.decode(Kind.self, forKey: .kind)
        languages = try c.decodeIfPresent([String].self, forKey: .languages)
        fileExtensions = try c.decodeIfPresent([String].self, forKey: .fileExtensions)
        shortcut = try c.decodeIfPresent(String.self, forKey: .shortcut)
        if let one = try? c.decodeIfPresent(String.self, forKey: .icon) {
            icon = [one]
        } else {
            icon = try c.decodeIfPresent([String].self, forKey: .icon)
        }
        container = try c.decodeIfPresent(SectionContainer.self, forKey: .container)
    }

    /// Whether it is a row of the Extensions menu, and so of Alt+X.
    var isMenuCommand: Bool { kind == .command || kind == .selectionEdit }

    var keyShortcut: KeyShortcut? { shortcut.flatMap(KeyShortcut.init(label:)) }

    /// Whether it applies to a tab with no document — a preview or a
    /// terminal: only a command that names no language or file type, since
    /// one that does is about a kind of document.
    var appliesWithoutDocument: Bool {
        kind == .command && languages == nil && fileExtensions == nil
    }

    func matches(language: String, url: URL?) -> Bool {
        if languages == nil && fileExtensions == nil { return true }
        if languages?.contains(language) == true { return true }
        guard let suffix = url?.pathExtension.lowercased(), !suffix.isEmpty else { return false }
        return fileExtensions?.contains { $0.lowercased() == suffix } == true
    }
}

struct InstalledCommand: Sendable {
    let extensionID: String
    /// The file that serves the command: the library for a native kind, the
    /// WASM module for `viewSurface` and `sidebarView`.
    let library: URL
    /// Optional paired `model.wasm` for a `viewSurface` extension (ADR 004):
    /// runs locally or on `LavaEditorHost` for remote workspaces. For any
    /// other kind, set when the model serves it instead of a library.
    let model: URL?
    let command: ExtensionCommand

    /// A `command`, `selectionEdit` or `documentActions` its `model.wasm`
    /// answers (`ModelCommands`), rather than a native library.
    var servedByModel: Bool { !command.kind.isView && model != nil }

    /// `extension/command`: how the editor names one command of one
    /// extension — a sidebar view, a section, a decoration provider — and
    /// what the saved session keeps for a `sidebarView`.
    var sidebarKey: String { "\(extensionID)/\(command.id)" }

    var menuID: String { "extensions.run.\(extensionID)/\(command.id)" }
}

/// A language server an extension provides: either a native command on the
/// workspace's machine or the extension's own `model.wasm`.
struct InstalledLanguageServer: Sendable, Equatable {
    enum Target: Sendable, Equatable {
        case command([String])
        case model(module: URL)
    }

    let extensionID: String
    let name: String
    let languages: [String]
    let target: Target
    let rootMarkers: [String]
    let initializationOptions: JSON?
    let settings: JSON?

    func config() -> LanguageServerConfig {
        let argv: [String] = switch target {
        case .command(let command): command
        case .model(let module): ModelLanguageServerCommand.encode(extensionID: extensionID, name: name, module: module)
        }
        return LanguageServerConfig(
            name: name, command: argv, languages: languages, rootMarkers: rootMarkers,
            initializationOptions: initializationOptions, settings: settings
        )
    }
}

/// Encodes a model-backed language server in `LanguageServerConfig.command`
/// so `LSPClient` and `LanguageServers` treat it like any other server,
/// while `ModelLanguageServerProcesses` routes it to `ModelCommands`.
enum ModelLanguageServerCommand {
    static let marker = "\u{0}lava-model-lsp"

    static func encode(extensionID: String, name: String, module: URL) -> [String] {
        [marker, extensionID, name, module.path]
    }

    static func parse(_ command: [String]) -> (extensionID: String, name: String, module: URL)? {
        guard command.count == 4, command[0] == marker else { return nil }
        return (command[1], command[2], URL(fileURLWithPath: command[3]))
    }
}

private struct ExtensionLanguageServer: Decodable {
    let name: String
    let languages: [String]
    let command: [String]?
    let server: String?
    let rootMarkers: [String]?
    let initializationOptions: JSON?
    let settings: JSON?
}

private struct ExtensionManifest: Decodable {
    let schemaVersion: Int
    let id: String
    /// A native library (`.so`), for every kind but the views — unless
    /// `model` serves them.
    let library: String?
    /// A WASM module (`.wasm`), for `viewSurface` and `sidebarView`.
    let view: String?
    /// A WASM model module (`.wasm`): paired with `view`, and serving
    /// `command`, `selectionEdit` and `documentActions` when there is no
    /// `library`.
    let model: String?
    /// Optional: an extension may only declare languages or language servers.
    let commandList: [ExtensionCommand]?
    /// Languages it declares — modes, in Emacs's terms (`DeclaredLanguage`).
    let languages: [LanguageManifest]?
    /// Language servers it provides — native commands or `"server": "model"`.
    let languageServerList: [ExtensionLanguageServer]?

    var commands: [ExtensionCommand] { commandList ?? [] }
    var languageServers: [ExtensionLanguageServer] { languageServerList ?? [] }

    private enum CodingKeys: String, CodingKey {
        case schemaVersion, id, library, view, model, commandList = "commands", languages
        case languageServerList = "languageServers"
    }

    func validate(in bundle: URL) throws -> (commands: [InstalledCommand], languageServers: [InstalledLanguageServer]) {
        func identifier(_ value: String) -> Bool {
            !value.isEmpty && value.utf8.allSatisfy {
                (97...122).contains($0) || (48...57).contains($0) || [45, 46, 95].contains($0)
            }
        }
        func file(_ name: String?, suffix: String) -> Bool {
            name.map { !$0.contains("/") && $0.hasSuffix(suffix) && $0 != suffix } ?? true
        }
        let native = commands.contains { !$0.kind.isView && !$0.kind.isModelOnly }
        let views = commands.contains { $0.kind.isView }
        let sections = commands.contains { $0.kind.isModelOnly }
        let modelServers = languageServers.contains { $0.server == "model" }
        guard schemaVersion == 1, identifier(id), file(library, suffix: ".so"), file(view, suffix: ".wasm"),
              file(model, suffix: ".wasm"),
              !native || library != nil || model != nil, !views || view != nil, !sections || model != nil,
              !modelServers || model != nil,
              model == nil || views || sections || modelServers || (native && library == nil),
              !commands.isEmpty || !(languages ?? []).isEmpty || !languageServers.isEmpty,
              Set(commands.map(\.id)).count == commands.count,
              Set(languageServers.map(\.name)).count == languageServers.count,
              commands.allSatisfy({ identifier($0.id) && !$0.title.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty })
        else { throw SelectionExtension.Failure(message: "Invalid extension ID, library, view, model, commands or schema version.") }
        for command in commands {
            guard (command.kind == .sidebarSection) == (command.container != nil) else {
                throw SelectionExtension.Failure(
                    message: "\(command.id): a sidebarSection names its container, explorer or sourceControl, and nothing else does.")
            }
            if let icon = command.icon {
                guard command.kind == .sidebarView else {
                    throw SelectionExtension.Failure(message: "\(command.id): only a sidebarView takes an icon.")
                }
                // A glyph is a handful of strokes; anything longer is not
                // an icon, and every distinct path stays in `IconPathCache`.
                guard !icon.isEmpty, icon.count <= 16,
                      icon.allSatisfy({ !$0.isEmpty && $0.utf8.count <= 2048 })
                else {
                    throw SelectionExtension.Failure(message: "\(command.id): an icon is 1–16 paths of SVG path data.")
                }
            }
            guard let shortcut = command.shortcut else { continue }
            guard command.isMenuCommand else {
                throw SelectionExtension.Failure(message: "\(command.id): only command and selectionEdit take a shortcut.")
            }
            guard KeyShortcut(label: shortcut) != nil else {
                throw SelectionExtension.Failure(message: "\(command.id): cannot read the shortcut \"\(shortcut)\".")
            }
        }
        func regularFile(_ name: String?) throws -> URL? {
            guard let name else { return nil }
            let url = bundle.appendingPathComponent(name)
            // A link to a file is fine — an extension being developed is
            // installed as links into its build output, so a rebuild is
            // what the editor runs (and what its watch notices).
            let target = url.resolvingSymlinksInPath()
            guard (try target.resourceValues(forKeys: [.isRegularFileKey])).isRegularFile == true else {
                throw SelectionExtension.Failure(message: "Expected a file named \(name).")
            }
            return url
        }
        let libraryURL = try regularFile(native ? library : nil)
        let viewURL = try regularFile(views ? view : nil)
        let modelURL = try regularFile(model)
        let installedServers: [InstalledLanguageServer] = try languageServers.map { entry in
            guard identifier(entry.name) else {
                throw SelectionExtension.Failure(message: "Invalid language server name \"\(entry.name)\".")
            }
            let langs = entry.languages.map { $0.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() }
            guard !langs.isEmpty, langs.allSatisfy({ !$0.isEmpty }) else {
                throw SelectionExtension.Failure(message: "\(entry.name): a language server names at least one language.")
            }
            let target: InstalledLanguageServer.Target
            switch (entry.command, entry.server) {
            case (let command?, nil):
                guard let first = command.first, !first.isEmpty else {
                    throw SelectionExtension.Failure(message: "\(entry.name): command must not be empty.")
                }
                target = .command(command)
            case (nil, "model"):
                target = .model(module: modelURL!)
            default:
                throw SelectionExtension.Failure(
                    message: "\(entry.name): a language server sets either \"command\" or \"server\": \"model\".")
            }
            return InstalledLanguageServer(
                extensionID: id, name: entry.name, languages: langs, target: target,
                rootMarkers: entry.rootMarkers ?? [],
                initializationOptions: entry.initializationOptions, settings: entry.settings
            )
        }
        // Without a library, the model serves the other kinds.
        let nativeModel = libraryURL == nil ? modelURL : nil
        let installedCommands = commands.map {
            if $0.kind.isView {
                return InstalledCommand(extensionID: id, library: viewURL!, model: modelURL, command: $0)
            }
            if $0.kind.isModelOnly {
                return InstalledCommand(extensionID: id, library: modelURL!, model: modelURL, command: $0)
            }
            return InstalledCommand(extensionID: id, library: (libraryURL ?? nativeModel)!, model: nativeModel,
                                    command: $0)
        }
        return (installedCommands, installedServers)
    }
}

struct ExtensionCatalog {
    var commands: [InstalledCommand] = []
    /// The languages extensions declare, in folder order. Installed for
    /// `Language.of` as the catalog is read.
    var languages: [DeclaredLanguage] = []
    /// Language servers extensions provide, in folder order.
    var languageServers: [InstalledLanguageServer] = []
    var errors: [String] = []

    /// Where extensions are installed: one folder each.
    static var directory: URL {
        let base = ProcessInfo.processInfo.environment["XDG_DATA_HOME"]
            .flatMap { $0.hasPrefix("/") ? URL(fileURLWithPath: $0) : nil }
            ?? FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent(".local/share")
        return base.appendingPathComponent("lavaeditor/extensions")
    }

    static func discover() -> Self {
        let catalog = read()
        DeclaredLanguages.install(catalog.languages)
        return catalog
    }

    private static func read() -> Self {
        let files = FileManager.default
        let directory = Self.directory
        var catalog = Self()
        let generation = DeclaredLanguages.nextGeneration()
        let bundles: [URL]
        do {
            bundles = try files.contentsOfDirectory(at: directory, includingPropertiesForKeys: nil,
                                                    options: .skipsHiddenFiles)
        } catch CocoaError.fileReadNoSuchFile { return catalog }
        catch { catalog.errors.append(error.localizedDescription); return catalog }

        var installed = Set<String>()
        for bundle in bundles.sorted(by: { $0.lastPathComponent < $1.lastPathComponent }) {
            let manifestURL = bundle.appendingPathComponent("extension.json")
            guard files.fileExists(atPath: manifestURL.path) else { continue }
            do {
                let manifest = try JSONDecoder().decode(ExtensionManifest.self, from: Data(contentsOf: manifestURL))
                let validated = try manifest.validate(in: bundle)
                let languages = try (manifest.languages ?? []).map {
                    try $0.validate(extensionID: manifest.id, generation: generation)
                }
                guard installed.insert(manifest.id).inserted else {
                    throw SelectionExtension.Failure(message: "Duplicate extension ID \(manifest.id).")
                }
                for language in languages {
                    if let other = catalog.languages.first(where: { $0.id == language.id }) {
                        throw SelectionExtension.Failure(
                            message: "language \(language.id) is declared by \(other.extensionID) already.")
                    }
                    // A suffix two languages claim stays with the first; say so.
                    for suffix in language.fileExtensions {
                        if let other = catalog.languages.first(where: { $0.fileExtensions.contains(suffix) }) {
                            catalog.errors.append("\(bundle.lastPathComponent): .\(suffix) stays \(other.title) "
                                + "(\(other.extensionID)), not \(language.title).")
                        }
                    }
                }
                var acceptedServers: [InstalledLanguageServer] = []
                for server in validated.languageServers {
                    if let other = catalog.languageServers.first(where: { $0.name == server.name }) {
                        catalog.errors.append("\(bundle.lastPathComponent): language server \(server.name) stays "
                            + "\(other.extensionID)'s.")
                    } else {
                        acceptedServers.append(server)
                    }
                }
                catalog.commands.append(contentsOf: validated.commands)
                catalog.languages.append(contentsOf: languages)
                catalog.languageServers.append(contentsOf: acceptedServers)
            } catch {
                catalog.errors.append("\(bundle.lastPathComponent): \(error.localizedDescription)")
            }
        }
        return catalog
    }
}
