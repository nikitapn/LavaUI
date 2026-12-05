import Foundation
import LavaLSPCore
import LavaMenu

struct ExtensionCommand: Decodable, Sendable {
    enum Kind: String, Decodable {
        case command, selectionEdit, documentActions
        /// A LavaUI view in a WASM store inside the editor (`GuestViewPreview`).
        case viewSurface
        /// The same kind of view, as a view of the sidebar of its own: an
        /// icon in the activity bar (`ActivityBar`), no document, running
        /// for the window rather than for a tab.
        case sidebarView
        /// Rows in a section of the Explorer or Source Control, which the
        /// model describes and the editor draws (`ExtensionSection`).
        case sidebarSection
        /// Colours and badges on the Explorer's own rows, which the model
        /// says (`ExtensionDecorations`).
        case fileDecorations
        /// A view of the sidebar of the extension's own — an icon in the
        /// activity bar — that the editor draws, holding the extension's
        /// sections that name it as their `container`. Sections, not a
        /// `view.wasm`: rows the editor draws as it draws its own.
        case sidebarContainer

        /// Served by the manifest's `view` module rather than its `model`.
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
    /// Which panel a `sidebarSection` is in: the Explorer, Source Control,
    /// or a `sidebarContainer` of its own extension, by that entry's id.
    let container: SectionContainer?

    struct SectionContainer: Hashable, Decodable, Sendable {
        let rawValue: String
        static let explorer = SectionContainer(rawValue: "explorer")
        static let sourceControl = SectionContainer(rawValue: "sourceControl")

        init(rawValue: String) { self.rawValue = rawValue }

        init(from decoder: any Decoder) throws {
            rawValue = try decoder.singleValueContainer().decode(String.self)
        }

        /// The Explorer or Source Control, rather than an extension's own.
        var isBuiltIn: Bool { self == .explorer || self == .sourceControl }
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
    /// The WASM module that serves the command: `view.wasm` for views,
    /// `model.wasm` for everything else.
    let library: URL
    /// `model.wasm`: paired with `view.wasm` for views (optional), or the
    /// module that serves every non-view command.
    let model: URL?
    let command: ExtensionCommand

    /// Non-view commands are served by `model.wasm` (`ModelCommands`).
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

/// An installed extension as the manager shows it: every folder with a
/// manifest, broken or turned off ones included, which the rest of the
/// catalog leaves out.
struct InstalledExtension: Identifiable, Equatable, Sendable {
    /// The manifest's id, or the folder's name when the manifest cannot be read.
    let id: String
    /// As listed in the extensions folder: maybe a link, for an extension
    /// being developed.
    let folder: URL
    /// Where `folder` points, when it is a link.
    let linkTarget: URL?
    let name: String
    let description: String?
    let version: String?
    let publisher: String?
    /// The publisher's address, for the card.
    let email: String?
    /// A PNG or SVG file in the folder.
    let icon: URL?
    /// What it adds, for the card: "3 commands", "GLSL language", …
    let provides: [String]
    /// Why it is not loaded. Empty for one that is fine, on or off.
    var errors: [String]
    /// On for this window when the catalog was read: loaded, unless broken.
    var enabled = true
}

private struct ExtensionManifest: Decodable {
    let schemaVersion: Int
    let id: String
    /// Shown by the extension manager; the id when absent.
    let name: String?
    let description: String?
    /// Free text for now: nothing compares versions yet.
    let version: String?
    let publisher: String?
    /// The publisher's email address.
    let email: String?
    /// A PNG or SVG file in the extension's folder, for the manager's card.
    /// Not the commands' `icon`, which is SVG path data for the activity bar.
    let icon: String?
    /// A WASM module (`.wasm`), for `viewSurface` and `sidebarView`.
    let view: String?
    /// A WASM model module (`.wasm`): paired with `view`, and serving
    /// commands, sections, decorations, and `"server": "model"` language servers.
    let model: String?
    /// Optional: an extension may only declare languages or language servers.
    let commandList: [ExtensionCommand]?
    /// Languages it declares — modes, in Emacs's terms (`DeclaredLanguage`).
    let languages: [LanguageManifest]?
    /// Language servers it provides — native commands or `"server": "model"`.
    let languageServerList: [ExtensionLanguageServer]?
    /// Language servers its model may configure for the open folder
    /// (`ModelEditor.configureServer`), whoever provides them.
    let configuresServers: [String]?
    /// Settings its model reads (`ModelSettings`), set under
    /// `extensions.<id>` in the settings files.
    let settings: [ExtensionSettingDeclaration]?

    var commands: [ExtensionCommand] { commandList ?? [] }
    var languageServers: [ExtensionLanguageServer] { languageServerList ?? [] }

    private enum CodingKeys: String, CodingKey {
        case schemaVersion, id, name, description, version, publisher, email, icon
        case view, model, commandList = "commands", languages
        case languageServerList = "languageServers", configuresServers, settings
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
        let views = commands.contains { $0.kind.isView }
        let modelCommands = commands.contains { !$0.kind.isView }
        let modelServers = languageServers.contains { $0.server == "model" }
        guard schemaVersion == 1, identifier(id), file(view, suffix: ".wasm"),
              file(model, suffix: ".wasm"),
              !views || view != nil, !modelCommands || model != nil, !modelServers || model != nil,
              model == nil || views || modelCommands || modelServers,
              !commands.isEmpty || !(languages ?? []).isEmpty || !languageServers.isEmpty,
              Set(commands.map(\.id)).count == commands.count,
              Set(languageServers.map(\.name)).count == languageServers.count,
              commands.allSatisfy({ identifier($0.id) && !$0.title.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty })
        else { throw SelectionExtension.Failure(message: "Invalid extension ID, view, model, commands or schema version.") }
        for command in commands {
            guard (command.kind == .sidebarSection) == (command.container != nil) else {
                throw SelectionExtension.Failure(
                    message: "\(command.id): a sidebarSection names its container — explorer, sourceControl or a "
                        + "sidebarContainer of its own — and nothing else does.")
            }
            if let container = command.container, !container.isBuiltIn,
               !commands.contains(where: { $0.kind == .sidebarContainer && $0.id == container.rawValue }) {
                throw SelectionExtension.Failure(
                    message: "\(command.id): its container \"\(container.rawValue)\" is neither explorer, sourceControl "
                        + "nor a sidebarContainer of this extension.")
            }
            if command.kind == .sidebarContainer, ExtensionCommand.SectionContainer(rawValue: command.id).isBuiltIn {
                throw SelectionExtension.Failure(message: "\(command.id): a sidebarContainer cannot be named like a built-in panel.")
            }
            if let icon = command.icon {
                guard command.kind == .sidebarView || command.kind == .sidebarContainer else {
                    throw SelectionExtension.Failure(message: "\(command.id): only a sidebarView or sidebarContainer takes an icon.")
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
            guard (try? target.resourceValues(forKeys: [.isRegularFileKey]))?.isRegularFile == true else {
                throw SelectionExtension.Failure(message: "Expected a file named \(name).")
            }
            return url
        }
        for (field, value) in [("name", name), ("description", description), ("version", version),
                               ("publisher", publisher)] {
            guard let value else { continue }
            let limit = field == "description" ? 1024 : 128
            guard !value.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty, value.utf8.count <= limit else {
                throw SelectionExtension.Failure(message: "\(field): 1–\(limit) bytes of text.")
            }
        }
        if let email {
            // Something to write to, not a full RFC 5322 check: one @ with
            // text on both sides, no spaces, a dot in the domain.
            let parts = email.split(separator: "@", omittingEmptySubsequences: false)
            guard parts.count == 2, !parts[0].isEmpty, parts[1].contains("."), !parts[1].hasPrefix("."),
                  !parts[1].hasSuffix("."), email.utf8.count <= 254,
                  !email.contains(where: { $0.isWhitespace || $0 == "<" || $0 == ">" })
            else { throw SelectionExtension.Failure(message: "email: an address like name@example.com.") }
        }
        if let icon {
            let suffix = (icon as NSString).pathExtension.lowercased()
            guard !icon.contains("/"), icon.utf8.count <= 255, suffix == "png" || suffix == "svg" else {
                throw SelectionExtension.Failure(message: "icon: a .png or .svg file in the extension's folder.")
            }
            _ = try regularFile(icon)
        }
        for server in configuresServers ?? [] where !identifier(server) {
            throw SelectionExtension.Failure(message: "configuresServers: invalid language server name \"\(server)\".")
        }
        guard configuresServers?.isEmpty != false || model != nil else {
            throw SelectionExtension.Failure(message: "configuresServers needs a model to do the configuring.")
        }
        if let settings, !settings.isEmpty {
            guard model != nil else {
                throw SelectionExtension.Failure(message: "settings need a model to read them.")
            }
            guard settings.count <= 256, Set(settings.map(\.key)).count == settings.count else {
                throw SelectionExtension.Failure(message: "settings: at most 256, each key once.")
            }
            for setting in settings {
                guard !setting.key.isEmpty, setting.key.utf8.count <= 128, setting.key.utf8.allSatisfy({
                    (97...122).contains($0) || (65...90).contains($0) || (48...57).contains($0) || [45, 95].contains($0)
                }) else {
                    throw SelectionExtension.Failure(message: "settings: invalid key \"\(setting.key)\".")
                }
                if let value = setting.defaultValue, value != .null, !setting.accepts(value) {
                    throw SelectionExtension.Failure(
                        message: "settings: \(setting.key)'s default must be \(setting.typeDescription).")
                }
            }
        }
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
        let installedCommands = commands.map {
            if $0.kind.isView {
                return InstalledCommand(extensionID: id, library: viewURL!, model: modelURL, command: $0)
            }
            return InstalledCommand(extensionID: id, library: modelURL!, model: modelURL, command: $0)
        }
        return (installedCommands, installedServers)
    }

    /// What the card lists. Derived, so a manifest says nothing twice.
    var provides: [String] {
        var out: [String] = []
        func count(_ n: Int, _ one: String, _ many: String) {
            if n > 0 { out.append(n == 1 ? "1 \(one)" : "\(n) \(many)") }
        }
        let byKind = Dictionary(grouping: commands, by: \.kind)
        count((byKind[.command]?.count ?? 0) + (byKind[.selectionEdit]?.count ?? 0), "command", "commands")
        for language in languages ?? [] { out.append("\(language.title) language") }
        count(languageServers.count, "language server", "language servers")
        count(byKind[.documentActions]?.count ?? 0, "document action", "document actions")
        if byKind[.fileDecorations] != nil { out.append("Explorer marks") }
        count(byKind[.sidebarSection]?.count ?? 0, "sidebar section", "sidebar sections")
        count((byKind[.sidebarView]?.count ?? 0) + (byKind[.sidebarContainer]?.count ?? 0), "sidebar view", "sidebar views")
        count(byKind[.viewSurface]?.count ?? 0, "view", "views")
        if !(settings ?? []).isEmpty { out.append("settings") }
        return out
    }
}

struct ExtensionCatalog {
    /// Every extension folder with a manifest, for the manager: on, off and
    /// broken alike. Everything below is only what is on and loads.
    var installed: [InstalledExtension] = []
    var commands: [InstalledCommand] = []
    /// The languages extensions declare, in folder order. Installed for
    /// `Language.of` as the catalog is read.
    var languages: [DeclaredLanguage] = []
    /// Language servers extensions provide, in folder order.
    var languageServers: [InstalledLanguageServer] = []
    /// The language servers each extension may configure, by extension id.
    var configurableServers: [String: Set<String>] = [:]
    /// The settings each extension declares, by extension id.
    var settings: [String: [ExtensionSettingDeclaration]] = [:]
    var errors: [String] = []

    /// Where extensions are installed: one folder each.
    static var directory: URL {
        let base = ProcessInfo.processInfo.environment["XDG_DATA_HOME"]
            .flatMap { $0.hasPrefix("/") ? URL(fileURLWithPath: $0) : nil }
            ?? FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent(".local/share")
        return base.appendingPathComponent("lavaeditor/extensions")
    }

    /// `isEnabled` says which extensions to load, by id
    /// (`ExtensionEnablement`); the rest are only listed in `installed`.
    static func discover(isEnabled: (String) -> Bool = { _ in true }) -> Self {
        let catalog = read(isEnabled: isEnabled)
        DeclaredLanguages.install(catalog.languages)
        return catalog
    }

    private static func read(isEnabled: (String) -> Bool) -> Self {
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
            let isLink = (try? bundle.resourceValues(forKeys: [.isSymbolicLinkKey]))?.isSymbolicLink == true
            let linkTarget = isLink ? bundle.resolvingSymlinksInPath() : nil
            var listed = InstalledExtension(
                id: bundle.lastPathComponent, folder: bundle, linkTarget: linkTarget, name: bundle.lastPathComponent,
                description: nil, version: nil, publisher: nil, email: nil, icon: nil, provides: [], errors: [])
            defer { catalog.installed.append(listed) }
            do {
                let manifest = try JSONDecoder().decode(ExtensionManifest.self, from: Data(contentsOf: manifestURL))
                func trimmed(_ text: String?) -> String? {
                    guard let text = text?.trimmingCharacters(in: .whitespacesAndNewlines), !text.isEmpty else { return nil }
                    return text
                }
                listed = InstalledExtension(
                    id: manifest.id, folder: bundle, linkTarget: linkTarget,
                    name: trimmed(manifest.name) ?? manifest.id, description: trimmed(manifest.description),
                    version: trimmed(manifest.version), publisher: trimmed(manifest.publisher),
                    email: trimmed(manifest.email),
                    icon: manifest.icon.map { bundle.appendingPathComponent($0) }, provides: manifest.provides,
                    errors: [])
                let validated = try manifest.validate(in: bundle)
                let languages = try (manifest.languages ?? []).map {
                    try $0.validate(extensionID: manifest.id, generation: generation)
                }
                guard installed.insert(manifest.id).inserted else {
                    throw SelectionExtension.Failure(message: "Duplicate extension ID \(manifest.id).")
                }
                // Checked, so the manager can say what is wrong with it,
                // but not loaded: its languages, servers and commands stay
                // out, and nothing it claims stands in another's way.
                listed.enabled = isEnabled(manifest.id)
                guard listed.enabled else { continue }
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
                if let servers = manifest.configuresServers, !servers.isEmpty {
                    catalog.configurableServers[manifest.id] = Set(servers)
                }
                if let settings = manifest.settings, !settings.isEmpty {
                    catalog.settings[manifest.id] = settings
                }
            } catch {
                listed.errors.append(error.localizedDescription)
                catalog.errors.append("\(bundle.lastPathComponent): \(error.localizedDescription)")
            }
        }
        return catalog
    }
}
