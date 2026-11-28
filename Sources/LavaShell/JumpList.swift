import Foundation

#if canImport(Glibc)
import Glibc
#endif

/// What an application offers to be started *into* — its recent workspaces,
/// its recent folders — for the dock to list under the application's icon.
///
/// Freedesktop has nothing for this. `[Desktop Action …]` is fixed when the
/// entry is installed, and `recently-used.xbel` is one flat list of files
/// with no sections and nothing to run. Windows calls this a jump list and
/// macOS puts it on the dock menu, and both have the application keep it and
/// the shell read it. So does this: one JSON file per application,
/// `$XDG_DATA_HOME/lava/jumplists/<desktop id>.json`, that the application
/// writes and the dock reads when its menu opens.
///
/// The file is the application's own list, not a copy of it. LavaEditor keeps
/// its recent workspaces and folders here and nowhere else, so the dock can
/// never show a list the editor has since cleared.
///
/// An item runs the entry's own `Exec=` with `arguments` after it — never a
/// command of its own — so a file anybody could write names nothing the
/// dock would not have started anyway.
public struct JumpList: Codable, Equatable, Sendable {
    public struct Item: Codable, Equatable, Sendable {
        /// What the row says: a folder's name, a workspace's.
        public var title: String
        /// Shown dimmed beside the title — where it is. Optional.
        public var detail: String?
        /// The file or folder the item opens, when it is one. The dock hides
        /// an item whose path has gone, which an application that is not
        /// running cannot do for it.
        public var path: String?
        /// Appended to the entry's `Exec=`, field codes removed.
        public var arguments: [String]

        public init(title: String, detail: String? = nil, path: String? = nil, arguments: [String]) {
            self.title = title
            self.detail = detail
            self.path = path
            self.arguments = arguments
        }

        /// A file or folder, opened by passing its path: the title is its
        /// name unless given, the detail the folder it is in, with `~` for
        /// home.
        public static func opening(
            _ path: String, title: String? = nil, home: String = NSHomeDirectory()
        ) -> Item {
            let url = URL(fileURLWithPath: path)
            let name = title ?? url.lastPathComponent
            return Item(
                title: name.isEmpty ? path : name,
                detail: JumpList.abbreviated(url.deletingLastPathComponent().path, home: home),
                path: path, arguments: [path]
            )
        }
    }

    public struct Section: Codable, Equatable, Sendable {
        /// Stable across runs — what an application finds its own section
        /// by. Never shown.
        public var id: String
        /// The caption over the rows: "Recent Workspaces".
        public var title: String
        public var items: [Item]

        public init(id: String, title: String, items: [Item]) {
            self.id = id
            self.title = title
            self.items = items
        }
    }

    public var sections: [Section]

    public init(sections: [Section] = []) {
        self.sections = sections
    }

    public subscript(section id: String) -> Section? {
        sections.first { $0.id == id }
    }

    /// Replaces the section with this id, or adds it after the others.
    public mutating func set(_ section: Section) {
        if let index = sections.firstIndex(where: { $0.id == section.id }) {
            sections[index] = section
        } else {
            sections.append(section)
        }
    }

    /// The sections as a menu should show them: items whose path is gone
    /// left out, at most `limit` per section, empty sections dropped.
    public func visible(
        limit: Int = 6, exists: (String) -> Bool = { FileManager.default.fileExists(atPath: $0) }
    ) -> [Section] {
        sections.compactMap { section in
            let items = section.items.filter { item in item.path.map(exists) ?? true }.prefix(limit)
            return items.isEmpty ? nil : Section(id: section.id, title: section.title, items: Array(items))
        }
    }

    static func abbreviated(_ path: String, home: String) -> String {
        guard !home.isEmpty, home != "/" else { return path }
        if path == home { return "~" }
        if path.hasPrefix(home + "/") { return "~" + path.dropFirst(home.count) }
        return path
    }
}

// MARK: - The file

extension JumpList {
    /// `$XDG_DATA_HOME/lava/jumplists`, else `~/.local/share/lava/jumplists`.
    public static func directory(
        environment: [String: String] = ProcessInfo.processInfo.environment
    ) -> URL {
        let data: String
        if let xdg = environment["XDG_DATA_HOME"], !xdg.isEmpty {
            data = xdg
        } else {
            data = (environment["HOME"] ?? NSHomeDirectory()) + "/.local/share"
        }
        return URL(fileURLWithPath: data, isDirectory: true)
            .appendingPathComponent("lava/jumplists", isDirectory: true)
    }

    /// Nil for an id that could name a file outside the folder.
    static func fileURL(for appId: String, in directory: URL) -> URL? {
        guard !appId.isEmpty, !appId.hasPrefix("."), !appId.contains("/") else { return nil }
        return directory.appendingPathComponent(appId + ".json")
    }

    /// The application's list, or nil when it has never written one (or
    /// wrote something unreadable, which is the same to a menu).
    public static func read(appId: String, in directory: URL = directory()) -> JumpList? {
        guard let url = fileURL(for: appId, in: directory),
              let data = try? Data(contentsOf: url) else { return nil }
        return try? JSONDecoder().decode(JumpList.self, from: data)
    }

    /// Read, change and write back as one step: two windows of one
    /// application (two processes) each recording a folder must not lose the
    /// other's. Under an exclusive `flock` on a lock file beside it, written
    /// by an atomic rename so the dock never reads half a file. Returns what
    /// was written.
    @discardableResult
    public static func update(
        appId: String, in directory: URL = directory(), _ change: (inout JumpList) -> Void
    ) -> JumpList {
        guard let url = fileURL(for: appId, in: directory) else {
            var list = JumpList()
            change(&list)
            return list
        }
        try? FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        let fd = open(url.path + ".lock", O_RDWR | O_CREAT | O_CLOEXEC, 0o600)
        if fd >= 0 {
            while flock(fd, LOCK_EX) != 0, errno == EINTR {}
        }
        defer { if fd >= 0 { close(fd) } }
        var list = read(appId: appId, in: directory) ?? JumpList()
        change(&list)
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
        if let data = try? encoder.encode(list) {
            try? data.write(to: url, options: .atomic)
        }
        return list
    }
}

// MARK: - A recent list kept in one

/// One application's list of recent paths, kept as a section of its jump
/// list and nowhere else — the shape every "Open Recent" here has. Reads and
/// changes go through the file under its lock, so two windows (two
/// processes) recording at once keep both.
public struct JumpListRecents: Sendable {
    public let appId: String
    public let sectionID: String
    public let title: String
    public let limit: Int
    /// What a row calls a path. Nil: its file name.
    public let itemTitle: (@Sendable (String) -> String)?
    public let directory: URL

    public init(
        appId: String, sectionID: String, title: String, limit: Int = 10,
        itemTitle: (@Sendable (String) -> String)? = nil,
        directory: URL = JumpList.directory()
    ) {
        self.appId = appId
        self.sectionID = sectionID
        self.title = title
        self.limit = limit
        self.itemTitle = itemTitle
        self.directory = directory
    }

    /// The name without its extension — a workspace by what it is called.
    @Sendable public static func baseName(_ path: String) -> String {
        URL(fileURLWithPath: path).deletingPathExtension().lastPathComponent
    }

    /// The list, most recent first. The first time the section is missing,
    /// `legacy` is asked for wherever the list used to be kept and that is
    /// written into the jump list; `forgetLegacy` then runs, so nothing
    /// reads the old copy again.
    public func load(legacy: () -> [String]? = { nil }, forgetLegacy: () -> Void = {}) -> [String] {
        if let section = JumpList.read(appId: appId, in: directory)?[section: sectionID] {
            return normalized(paths(of: section))
        }
        let old = legacy() ?? []
        let migrated = update { current in current.isEmpty ? old : current }
        forgetLegacy()
        return migrated
    }

    /// Changes the list from what is in the file now — another window may
    /// have recorded something since this one read it. Returns the new list.
    @discardableResult
    public func update(_ change: ([String]) -> [String]) -> [String] {
        var updated: [String] = []
        JumpList.update(appId: appId, in: directory) { list in
            let current = list[section: sectionID].map { normalized(paths(of: $0)) } ?? []
            updated = normalized(change(current))
            list.set(JumpList.Section(id: sectionID, title: title, items: updated.map { path in
                .opening(path, title: itemTitle?(path))
            }))
        }
        return updated
    }

    /// `path` to the front.
    @discardableResult
    public func record(_ path: String) -> [String] {
        update { [path] + $0 }
    }

    @discardableResult
    public func clear() -> [String] {
        update { _ in [] }
    }

    private func paths(of section: JumpList.Section) -> [String] {
        section.items.compactMap { $0.path ?? $0.arguments.first }
    }

    /// Absolute, standardized, each once, at most `limit`.
    public func normalized(_ paths: [String]) -> [String] {
        var seen = Set<String>()
        var out: [String] = []
        for path in paths where path.hasPrefix("/") {
            let standard = URL(fileURLWithPath: path).standardizedFileURL.path
            guard seen.insert(standard).inserted else { continue }
            out.append(standard)
            if out.count == limit { break }
        }
        return out
    }
}
