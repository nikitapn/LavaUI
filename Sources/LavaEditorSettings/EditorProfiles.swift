import Foundation

public struct EditorProfile: Codable, Equatable, Sendable {
    public let name: String
    public let notesFolder: String?
    private enum CodingKeys: String, CodingKey { case name, notesFolder }

    init(name: String, notesFolder: String?) {
        self.name = name
        self.notesFolder = notesFolder
    }

    public init(from decoder: Decoder) throws {
        if let name = try? decoder.singleValueContainer().decode(String.self) {
            self.init(name: name, notesFolder: nil)
        } else {
            let fields = try decoder.container(keyedBy: CodingKeys.self)
            self.init(name: try fields.decode(String.self, forKey: .name),
                      notesFolder: try fields.decodeIfPresent(String.self, forKey: .notesFolder))
        }
    }

    public func encode(to encoder: Encoder) throws {
        if let notesFolder {
            var fields = encoder.container(keyedBy: CodingKeys.self)
            try fields.encode(name, forKey: .name)
            try fields.encode(notesFolder, forKey: .notesFolder)
        } else {
            var value = encoder.singleValueContainer()
            try value.encode(name)
        }
    }

    public var folder: String { notesFolder ?? (name.lowercased() == "home" ? "~/orgnotes" : "~/orgnotes-" + name.lowercased()) }

    public func notesRoot(home: URL) -> URL {
        let url = folder.hasPrefix("~/") ? home.appendingPathComponent(String(folder.dropFirst(2))) : URL(fileURLWithPath: folder)
        return url.standardizedFileURL.resolvingSymlinksInPath()
    }

    public func notesCache(in directory: URL) -> URL {
        directory.appendingPathComponent("LavaEditor/orgnotes/\(name.lowercased())/v1.sqlite")
    }
}

public struct EditorProfiles: Equatable, Sendable {
    public let entries: [EditorProfile]

    public static let defaults = Self(entries: [
        EditorProfile(name: "Home", notesFolder: nil),
        EditorProfile(name: "Work", notesFolder: nil),
        EditorProfile(name: "Game", notesFolder: nil),
    ])

    private init(entries: [EditorProfile]) { self.entries = entries }

    public init(data: Data, home: URL) throws {
        let entries = try JSONDecoder().decode([EditorProfile].self, from: data)
        guard !entries.isEmpty else { throw ProfileError("Define at least one editor profile.") }
        var names: [String] = []
        var roots: [[String]] = []
        for profile in entries {
            let name = profile.name.trimmingCharacters(in: .whitespacesAndNewlines)
            guard name == profile.name, !name.isEmpty, name != ".", name != "..", !name.contains("/"),
                  name.utf8.count <= 240, name.rangeOfCharacter(from: .controlCharacters) == nil, !names.contains(where: { $0.caseInsensitiveCompare(name) == .orderedSame }) else {
                throw ProfileError("Use a unique profile name suitable for a folder name.")
            }
            names.append(name)
            if let folder = profile.notesFolder, !folder.hasPrefix("/"), !folder.hasPrefix("~/") {
                throw ProfileError("Use an absolute path or ~/ for the \(name) notes folder.")
            }
            let root = profile.notesRoot(home: home).pathComponents
            guard !roots.contains(where: { root.starts(with: $0) || $0.starts(with: root) }) else {
                throw ProfileError("Notes profile folders must be separate. The folder for \(name) overlaps another profile.")
            }
            roots.append(root)
        }
        self.entries = entries
    }

    /// Re-read under the file lock so independent changes from two windows survive.
    public static func save(name raw: String, notesFolder: String, replacing original: EditorProfile?,
                            at url: URL, home: URL) throws -> EditorProfiles {
        try withSettingsFileLock(at: url) {
            var entries: [EditorProfile]
            do { entries = try Self(data: Data(contentsOf: url), home: home).entries }
            catch let error as CocoaError where error.code == .fileReadNoSuchFile { entries = defaults.entries }
            let name = raw.trimmingCharacters(in: .whitespacesAndNewlines)
            let folder = notesFolder.trimmingCharacters(in: .whitespacesAndNewlines)
            let impliedFolder = EditorProfile(name: name, notesFolder: nil).folder
            let profile = EditorProfile(name: name, notesFolder: folder.isEmpty || folder == impliedFolder ? nil : folder)
            if let original {
                guard let index = entries.firstIndex(of: original) else {
                    throw ProfileError("This profile changed in another window. Reopen it to edit the current version.")
                }
                entries[index] = profile
            } else { entries.append(profile) }
            let encoder = JSONEncoder()
            encoder.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
            let data = try encoder.encode(entries)
            let checked = try Self(data: data, home: home)
            try data.write(to: url, options: .atomic)
            return checked
        }
    }

    public func initial(workspace: String?, rememberedName: String?) -> EditorProfile {
        if let name = workspace?.trimmingCharacters(in: .whitespacesAndNewlines),
           let match = entries.first(where: { $0.name.trimmingCharacters(in: .whitespacesAndNewlines).caseInsensitiveCompare(name) == .orderedSame }) {
            return match
        }
        return entries.first { $0.name.caseInsensitiveCompare(rememberedName ?? "") == .orderedSame } ?? entries[0]
    }

    public func notesOwner(of url: URL, home: URL) -> EditorProfile? {
        guard url.pathExtension.lowercased() == "org" else { return nil }
        let path = url.standardizedFileURL.resolvingSymlinksInPath().pathComponents
        return entries.first { path.starts(with: $0.notesRoot(home: home).pathComponents) }
    }
}

private struct ProfileError: LocalizedError {
    let errorDescription: String?
    init(_ message: String) { errorDescription = message }
}
