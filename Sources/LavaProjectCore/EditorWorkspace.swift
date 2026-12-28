import Foundation
import LavaSystem
#if canImport(Glibc)
import Glibc
#elseif canImport(Darwin)
import Darwin
#endif

/// Disk-backed editor state. Expanded folders use the tree's project-relative
/// keys; the other paths are absolute in memory and in the implicit session.
public struct EditorSessionSnapshot: Codable, Equatable, Sendable {
    public struct Position: Codable, Equatable, Sendable {
        public var scrollX: Float
        public var scrollY: Double
        public var anchor: Int
        public var focus: Int
        public var topOffset: Int?
        public var topFraction: Float?

        public init(scrollX: Float = 0, scrollY: Double = 0, anchor: Int = 0,
                    focus: Int = 0, topOffset: Int? = nil, topFraction: Float? = nil) {
            self.scrollX = scrollX
            self.scrollY = scrollY
            self.anchor = anchor
            self.focus = focus
            self.topOffset = topOffset
            self.topFraction = topFraction
        }

        public init(from decoder: Decoder) throws {
            let values = try decoder.container(keyedBy: CodingKeys.self)
            scrollX = try values.decodeIfPresent(Float.self, forKey: .scrollX) ?? 0
            scrollY = try values.decodeIfPresent(Double.self, forKey: .scrollY) ?? 0
            anchor = try values.decodeIfPresent(Int.self, forKey: .anchor) ?? 0
            focus = try values.decodeIfPresent(Int.self, forKey: .focus) ?? anchor
            topOffset = try values.decodeIfPresent(Int.self, forKey: .topOffset)
            topFraction = try values.decodeIfPresent(Float.self, forKey: .topFraction)
        }
    }

    public struct File: Codable, Equatable, Sendable {
        public var path: String
        public var position: Position?
        public var tabState: EditorTabState?

        public init(path: String, position: Position? = nil, tabState: EditorTabState? = nil) {
            self.path = path
            self.position = position
            self.tabState = tabState
        }
    }

    public indirect enum PaneNode: Codable, Equatable, Sendable {
        public enum Axis: String, Codable, Equatable, Sendable {
            case columns
            case rows
        }

        case pane(tabs: [String], activePath: String?, focused: Bool?)
        case split(axis: Axis, fraction: Float, first: PaneNode, second: PaneNode)

        fileprivate func mappingPaths(_ transform: (String) -> String) -> Self {
            switch self {
            case .pane(let tabs, let activePath, let focused):
                return .pane(tabs: tabs.map(transform), activePath: activePath.map(transform), focused: focused)
            case .split(let axis, let fraction, let first, let second):
                return .split(axis: axis, fraction: fraction,
                              first: first.mappingPaths(transform),
                              second: second.mappingPaths(transform))
            }
        }
    }

    public var files: [File]
    public var activePath: String?
    /// Document-only zoom in unscaled font pixels.
    public var fontSize: Int?
    public var projectRoot: String?
    public var expandedFolders: [String]?
    public var showsSidebar: Bool?
    public var sidebarFraction: Float?
    public var sidebarView: String?
    public var bottomPanelFraction: Float?
    public var showsTabs: Bool?
    public var paneLayout: PaneNode?

    public init(files: [File] = [], activePath: String? = nil, fontSize: Int? = nil,
                projectRoot: String? = nil, expandedFolders: [String]? = nil,
                showsSidebar: Bool? = nil, sidebarFraction: Float? = nil,
                sidebarView: String? = nil, bottomPanelFraction: Float? = nil,
                showsTabs: Bool? = nil, paneLayout: PaneNode? = nil) {
        self.files = files
        self.activePath = activePath
        self.fontSize = fontSize
        self.projectRoot = projectRoot
        self.expandedFolders = expandedFolders
        self.showsSidebar = showsSidebar
        self.sidebarFraction = sidebarFraction
        self.sidebarView = sidebarView
        self.bottomPanelFraction = bottomPanelFraction
        self.showsTabs = showsTabs
        self.paneLayout = paneLayout
    }

    private enum CodingKeys: String, CodingKey {
        case files, activePath, fontSize = "documentZoomSize", projectRoot, expandedFolders,
             showsSidebar, sidebarFraction, sidebarView, bottomPanelFraction, showsTabs, paneLayout
    }
    private enum LegacyKeys: String, CodingKey { case fontSize }

    public init(from decoder: Decoder) throws {
        let values = try decoder.container(keyedBy: CodingKeys.self)
        files = try values.decodeIfPresent([File].self, forKey: .files) ?? []
        activePath = try values.decodeIfPresent(String.self, forKey: .activePath)
        let legacy = try decoder.container(keyedBy: LegacyKeys.self).decodeIfPresent(Int.self, forKey: .fontSize)
        // Older snapshots recorded 17 even when the user had never zoomed.
        fontSize = try values.decodeIfPresent(Int.self, forKey: .fontSize) ?? (legacy == 17 ? nil : legacy)
        projectRoot = try values.decodeIfPresent(String.self, forKey: .projectRoot)
        expandedFolders = try values.decodeIfPresent([String].self, forKey: .expandedFolders)
        showsSidebar = try values.decodeIfPresent(Bool.self, forKey: .showsSidebar)
        sidebarFraction = try values.decodeIfPresent(Float.self, forKey: .sidebarFraction)
        sidebarView = try values.decodeIfPresent(String.self, forKey: .sidebarView)
        bottomPanelFraction = try values.decodeIfPresent(Float.self, forKey: .bottomPanelFraction)
        showsTabs = try values.decodeIfPresent(Bool.self, forKey: .showsTabs)
        paneLayout = try values.decodeIfPresent(PaneNode.self, forKey: .paneLayout)
    }

    fileprivate func mappingPaths(_ transform: (String) -> String) -> Self {
        var result = self
        result.projectRoot = projectRoot.map(transform)
        result.activePath = activePath.map(transform)
        result.files = files.map { file in
            var file = file
            file.path = transform(file.path)
            return file
        }
        result.paneLayout = paneLayout?.mappingPaths(transform)
        return result
    }
}

public enum EditorWorkspace {
    public static let pathExtension = "lava-workspace"

    public static func encode(_ snapshot: EditorSessionSnapshot, at workspace: URL) throws -> Data {
        let directory = workspace.normalizedFileURL.deletingLastPathComponent().pathComponents
        let project = snapshot.projectRoot.map { absoluteURL($0).pathComponents }
        let relative = snapshot.mappingPaths { path in
            guard path.hasPrefix("/") else { return path }
            let url = absoluteURL(path)
            let target = url.pathComponents
            let inProject = project.map {
                directory.starts(with: $0) && target.starts(with: $0)
            } ?? false
            // Keep unrelated files absolute. A workspace inside the project may
            // reach up to its root or across to a sibling folder in the checkout.
            guard target.starts(with: directory) || inProject else { return url.path }
            let common = zip(directory, target).prefix { $0 == $1 }.count
            let parts = Array(repeating: "..", count: directory.count - common)
                + Array(target.dropFirst(common))
            return parts.isEmpty ? "." : parts.joined(separator: "/")
        }
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
        return try encoder.encode(relative)
    }

    public static func decode(_ data: Data, at workspace: URL) throws -> EditorSessionSnapshot {
        let directory = workspace.normalizedFileURL.deletingLastPathComponent()
        return try JSONDecoder().decode(EditorSessionSnapshot.self, from: data).mappingPaths { path in
            guard !path.isEmpty else { return path }
            if path.hasPrefix("/") { return absoluteURL(path).path }
            return directory.appendingPathComponent(path).normalizedFileURL.path
        }
    }

    private static func absoluteURL(_ path: String) -> URL {
        URL(fileURLWithPath: path).normalizedFileURL
    }
}

/// Per-folder persisted editor sessions, stored as one JSON file per project
/// folder inside a shared sessions directory so separate windows on different
/// projects never clobber each other.
public enum FolderSessionStore {
    public static func canonicalPath(for folder: URL) -> String {
        let path = folder.normalizedFileURL.path
        if path.count > 1, path.hasSuffix("/") {
            return String(path.dropLast())
        }
        return path
    }

    public static func fileURL(for folder: URL, in directory: URL) -> URL {
        let path = canonicalPath(for: folder)
        let rawName = URL(fileURLWithPath: path).lastPathComponent
        let sanitized = sanitizeName(rawName)
        let hash = hexDigest(path)
        return directory.appendingPathComponent("\(sanitized)-\(hash).json")
    }

    public static func load(for folder: URL, in directory: URL) -> EditorSessionSnapshot? {
        let url = fileURL(for: folder, in: directory)
        guard let data = try? Data(contentsOf: url) else { return nil }
        return try? JSONDecoder().decode(EditorSessionSnapshot.self, from: data)
    }

    public static func save(_ snapshot: EditorSessionSnapshot, for folder: URL, in directory: URL) throws {
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
        let data = try encoder.encode(snapshot)
        try data.write(to: fileURL(for: folder, in: directory), options: .atomic)
    }

    private static func sanitizeName(_ raw: String) -> String {
        let cleaned = raw.unicodeScalars.map { scalar -> Character in
            let v = scalar.value
            let isAllowed = (v >= 0x30 && v <= 0x39) // 0-9
                || (v >= 0x41 && v <= 0x5A) // A-Z
                || (v >= 0x61 && v <= 0x7A) // a-z
                || v == 0x2D || v == 0x5F || v == 0x2E // - _ .
            return isAllowed ? Character(scalar) : "_"
        }
        let trimmed = String(cleaned).trimmingCharacters(in: CharacterSet(charactersIn: "._"))
        let prefix = String(trimmed.prefix(32))
        return prefix.isEmpty ? "folder" : prefix
    }

    /// Deterministic 64-bit FNV-1a hex digest of `string`'s UTF-8 bytes.
    private static func hexDigest(_ string: String) -> String {
        var hash: UInt64 = 0xcbf29ce484222325
        for byte in string.utf8 {
            hash ^= UInt64(byte)
            hash &*= 0x100000001b3
        }
        let hex = String(hash, radix: 16, uppercase: false)
        if hex.count < 16 {
            return String(repeating: "0", count: 16 - hex.count) + hex
        }
        return hex
    }
}

/// Tracks whether another editor process is already running using a shared
/// `flock` held for the lifetime of the process.
///
/// The first instance wins `LOCK_EX | LOCK_NB` and immediately downgrades to
/// `LOCK_SH`. Any subsequent instance sees `EWOULDBLOCK` (so it knows another
/// instance is running) and acquires `LOCK_SH` so it keeps the lock occupied
/// even if the first instance exits before it does. Because the lock is tied
/// to the open file descriptor (opened with `O_CLOEXEC`), the kernel releases
/// it automatically on exit or crash.
public final class EditorInstanceLock: @unchecked Sendable {
    private var fd: Int32
    public let isFirstInstance: Bool

    public init(directory: URL, filename: String = "running.lock") {
        try? FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        let path = directory.appendingPathComponent(filename).path
        let descriptor = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0o600)
        guard descriptor >= 0 else {
            fd = -1
            isFirstInstance = true
            return
        }
        fd = descriptor
        if flock(descriptor, LOCK_EX | LOCK_NB) == 0 {
            isFirstInstance = true
            while flock(descriptor, LOCK_SH) != 0 && errno == EINTR {}
        } else {
            isFirstInstance = false
            while flock(descriptor, LOCK_SH) != 0 && errno == EINTR {}
        }
    }

    public func release() {
        guard fd >= 0 else { return }
        close(fd)
        fd = -1
    }

    deinit {
        release()
    }
}
