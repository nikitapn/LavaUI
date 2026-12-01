import Foundation
import LavaMenu

struct ExtensionCommand: Decodable, Sendable {
    enum Kind: String, Decodable {
        case command, selectionEdit, documentActions, markdownPreview, embeddedSurface
        /// A LavaUI view in a WASM store inside the editor: the manifest's
        /// `view` module, not its library (`GuestViewPreview`).
        case viewSurface
    }

    let id: String
    let title: String
    let kind: Kind
    let languages: [String]?
    let fileExtensions: [String]?
    /// `"Ctrl+Alt+J"`, as `KeyShortcut(label:)` reads it. Only for the kinds
    /// that are menu items — `command` and `selectionEdit`.
    let shortcut: String?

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
    /// WASM module for `viewSurface`.
    let library: URL
    /// Optional paired `model.wasm` for a `viewSurface` extension (ADR 004):
    /// runs locally or on `LavaEditorHost` for remote workspaces. For any
    /// other kind, set when the model serves it instead of a library.
    let model: URL?
    let command: ExtensionCommand

    /// A `command`, `selectionEdit` or `documentActions` its `model.wasm`
    /// answers (`ModelCommands`), rather than a native library.
    var servedByModel: Bool { command.kind != .viewSurface && model != nil }

    var menuID: String { "extensions.run.\(extensionID)/\(command.id)" }
}

private struct ExtensionManifest: Decodable {
    let schemaVersion: Int
    let id: String
    /// A native library (`.so`), for every kind but `viewSurface` — unless
    /// `model` serves them.
    let library: String?
    /// A WASM module (`.wasm`), for `viewSurface`.
    let view: String?
    /// A WASM model module (`.wasm`): paired with `view`, and serving
    /// `command`, `selectionEdit` and `documentActions` when there is no
    /// `library`.
    let model: String?
    let commands: [ExtensionCommand]

    func validate(in bundle: URL) throws -> [InstalledCommand] {
        func identifier(_ value: String) -> Bool {
            !value.isEmpty && value.utf8.allSatisfy {
                (97...122).contains($0) || (48...57).contains($0) || [45, 46, 95].contains($0)
            }
        }
        func file(_ name: String?, suffix: String) -> Bool {
            name.map { !$0.contains("/") && $0.hasSuffix(suffix) && $0 != suffix } ?? true
        }
        let native = commands.contains { $0.kind != .viewSurface }
        let views = commands.contains { $0.kind == .viewSurface }
        guard schemaVersion == 1, identifier(id), file(library, suffix: ".so"), file(view, suffix: ".wasm"),
              file(model, suffix: ".wasm"),
              !native || library != nil || model != nil, !views || view != nil,
              model == nil || views || (native && library == nil),
              !commands.isEmpty, Set(commands.map(\.id)).count == commands.count,
              commands.allSatisfy({ identifier($0.id) && !$0.title.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty })
        else { throw SelectionExtension.Failure(message: "Invalid extension ID, library, view, model, commands or schema version.") }
        for command in commands {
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
        // Without a library, the model serves the other kinds.
        let nativeModel = libraryURL == nil ? modelURL : nil
        return commands.map {
            $0.kind == .viewSurface
                ? InstalledCommand(extensionID: id, library: viewURL!, model: modelURL, command: $0)
                : InstalledCommand(extensionID: id, library: (libraryURL ?? nativeModel)!, model: nativeModel,
                                   command: $0)
        }
    }
}

struct ExtensionCatalog {
    var commands: [InstalledCommand] = []
    var errors: [String] = []

    /// Where extensions are installed: one folder each.
    static var directory: URL {
        let base = ProcessInfo.processInfo.environment["XDG_DATA_HOME"]
            .flatMap { $0.hasPrefix("/") ? URL(fileURLWithPath: $0) : nil }
            ?? FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent(".local/share")
        return base.appendingPathComponent("lavaeditor/extensions")
    }

    static func discover() -> Self {
        let files = FileManager.default
        let directory = Self.directory
        var catalog = Self()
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
                let commands = try manifest.validate(in: bundle)
                guard installed.insert(manifest.id).inserted else {
                    throw SelectionExtension.Failure(message: "Duplicate extension ID \(manifest.id).")
                }
                catalog.commands.append(contentsOf: commands)
            } catch {
                catalog.errors.append("\(bundle.lastPathComponent): \(error.localizedDescription)")
            }
        }
        return catalog
    }
}
