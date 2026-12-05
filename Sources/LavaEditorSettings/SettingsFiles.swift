import Foundation

public struct EditorSettingsLoader {
    private var lastGood: [URL: SettingsDocument] = [:]

    public init() {}

    /// The last version of `file` that parsed: what `load` used for it.
    public func document(at file: URL) -> SettingsDocument? { lastGood[file] }

    public mutating func load(user: URL, folder: URL?) -> (EditorSettings, [SettingsDiagnostic]) {
        var diagnostics: [SettingsDiagnostic] = []
        let userDocument = read(user, diagnostics: &diagnostics)
        let folderDocument = folder.flatMap { read($0, diagnostics: &diagnostics) }
        let settings = EditorSettings(user: userDocument, folder: folderDocument)
        return (settings, diagnostics + settings.diagnostics)
    }

    private mutating func read(_ file: URL, diagnostics: inout [SettingsDiagnostic]) -> SettingsDocument? {
        do {
            lastGood[file] = try SettingsDocument.read(at: file)
        } catch let diagnostic as SettingsDiagnostic {
            diagnostics.append(diagnostic)
        } catch {
            diagnostics.append(.init(
                severity: .error, location: .init(file: file, line: 1, column: 1),
                message: error.localizedDescription
            ))
        }
        return lastGood[file]
    }
}

public enum EditorToggle: String, CaseIterable, Sendable {
    case vimMode, eldocMode, wordWrap, lineNumbers, highlightChangedLines

    public var path: [String] { ["editor", rawValue] }
    public var legacyKey: String { self == .wordWrap ? "wraps" : rawValue }

    public func value(in preferences: EditorPreferences) -> Bool {
        switch self {
        case .vimMode: preferences.vimMode
        case .eldocMode: preferences.eldocMode
        case .wordWrap: preferences.wordWrap
        case .lineNumbers: preferences.lineNumbers
        case .highlightChangedLines: preferences.highlightChangedLines
        }
    }
}

public enum UserSettingsFile {
    /// Re-reads the user file under a lock and rewrites it as sorted JSON.
    /// A settings write removes comments and rewrites formatting.
    public static func set(_ key: EditorToggle, to value: Bool, at userFile: URL) throws {
        try setEditorFields([key.rawValue: .bool(value)], at: userFile)
    }

    /// Update both preferences in one atomic write so the watcher sees a pair.
    public static func setFont(family: String, size: Int, at userFile: URL) throws {
        try setEditorFields(["fontFamily": .string(family), "fontSize": .number(String(size))], at: userFile)
    }

    private static func setEditorFields(_ updates: [String: JSONValue], at userFile: URL) throws {
        try withSettingsFileLock(at: userFile) {
            let document = try SettingsDocument.read(at: userFile)
            var fields = document?.value.object ?? [:]
            let group = "editor"
            var editor = fields[group]?.object ?? [:]
            if fields[group] != nil, fields[group]?.object == nil, let location = document?.location(at: [group]) {
                throw SettingsDiagnostic(severity: .error, location: location, message: "\(group) must be an object")
            }
            editor.merge(updates) { _, value in value }
            fields[group] = .object(editor)
            try encoded(.object(fields)).write(to: userFile, options: .atomic)
        }
    }

    /// Writes `extensions.<extensionID>.<key>` in `file` — the user's or a
    /// folder's — as `value`, or removes it with nil, the file created if it
    /// is not there. Under the same lock as the editor's own writes, and
    /// with the same cost: the file is rewritten as sorted JSON, without
    /// comments.
    public static func setExtensionSetting(_ extensionID: String, _ key: String, to value: JSONValue?,
                                           at file: URL) throws {
        try withSettingsFileLock(at: file) {
            let document = try SettingsDocument.read(at: file)
            var fields = document?.value.object ?? [:]
            for (path, current) in [(["extensions"], fields["extensions"]),
                                    (["extensions", extensionID], fields["extensions"]?.object?[extensionID])]
            where current != nil && current?.object == nil {
                throw SettingsDiagnostic(severity: .error,
                                         location: document?.location(at: path) ?? .init(file: file, line: 1, column: 1),
                                         message: "\(path.joined(separator: ".")) must be an object")
            }
            var extensions = fields["extensions"]?.object ?? [:]
            var settings = extensions[extensionID]?.object ?? [:]
            settings[key] = value
            extensions[extensionID] = settings.isEmpty ? nil : .object(settings)
            fields["extensions"] = extensions.isEmpty ? nil : .object(extensions)
            try encoded(.object(fields)).write(to: file, options: .atomic)
        }
    }

    /// Reads legacy values only when the user file is absent.
    public static func migrate(at userFile: URL, legacyBool: (String) -> Bool?) throws {
        guard !FileManager.default.fileExists(atPath: userFile.path) else { return }
        var editor: [String: JSONValue] = [:]
        for key in [EditorToggle.wordWrap, .lineNumbers, .highlightChangedLines] {
            editor[key.rawValue] = legacyBool(key.legacyKey).map(JSONValue.bool)
        }
        guard !editor.isEmpty else { return }
        try createIfMissing(.object(["editor": .object(editor)]), at: userFile)
    }

    public static func createIfMissing(at file: URL) throws {
        try createIfMissing(.object([:]), at: file)
    }

    private static func createIfMissing(_ value: JSONValue, at file: URL) throws {
        let manager = FileManager.default
        guard !manager.fileExists(atPath: file.path) else { return }
        let directory = file.deletingLastPathComponent()
        try manager.createDirectory(at: directory, withIntermediateDirectories: true)
        let temporary = directory.appendingPathComponent(".\(UUID().uuidString).tmp")
        try encoded(value).write(to: temporary, options: .withoutOverwriting)
        defer { try? manager.removeItem(at: temporary) }
        // Publish the complete file only if another process hasn't created it.
        if link(temporary.path, file.path) != 0, errno != EEXIST { throw currentPOSIXError() }
    }

    private static func encoded(_ value: JSONValue) throws -> Data {
        Data(try (value.formatted() + "\n").utf8)
    }

    private static func currentPOSIXError() -> POSIXError {
        .init(POSIXErrorCode(rawValue: errno) ?? .EIO)
    }
}

func withSettingsFileLock<T>(at userFile: URL, _ body: () throws -> T) throws -> T {
    let directory = userFile.deletingLastPathComponent()
    try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
    let lockFile = userFile.appendingPathExtension("lock")
    let descriptor = open(lockFile.path, O_WRONLY | O_CREAT | O_CLOEXEC, 0o600)
    guard descriptor >= 0 else { throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO) }
    defer { close(descriptor) }
    while flock(descriptor, LOCK_EX) != 0 {
        guard errno == EINTR else { throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO) }
    }
    return try body()
}
