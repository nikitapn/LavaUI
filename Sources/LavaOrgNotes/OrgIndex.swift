import Foundation
import LavaSystem
import CSQLite

public struct NoteHit: Sendable {
    public let url: URL
    public let title: String
    public let id: String
    public let line: Int
    public let excerpt: String
}

public enum NoteQuery: Sendable {
    case titles(String), body(String), backlinks(String), target(String)
}

public struct OrgError: LocalizedError {
    public let errorDescription: String?
    public init(_ reason: String) { errorDescription = reason }
}

/// Each connection is confined to the caller's worker queue. A refresh is a
/// transaction so other editor windows see either complete generation.
public final class OrgIndex {
    let root: URL
    private var db: OpaquePointer?

    public init(root: URL, cache: URL) throws {
        self.root = root.normalizedFileURL
        try FileManager.default.createDirectory(at: cache.deletingLastPathComponent(), withIntermediateDirectories: true,
                                                attributes: [.posixPermissions: 0o700])
        guard sqlite3_open(cache.path, &db) == SQLITE_OK else { throw failure() }
        sqlite3_busy_timeout(db, 5000)
        try execute("PRAGMA foreign_keys = ON")
        try execute("CREATE TABLE IF NOT EXISTS files(path TEXT PRIMARY KEY, stamp TEXT, title TEXT, id TEXT, folded_title TEXT)")
        try execute("CREATE INDEX IF NOT EXISTS note_ids ON files(id)")
        try execute("CREATE TABLE IF NOT EXISTS lines(path TEXT REFERENCES files ON DELETE CASCADE, n INTEGER, body TEXT, folded_body TEXT, PRIMARY KEY(path,n))")
        try execute("CREATE TABLE IF NOT EXISTS links(path TEXT REFERENCES files ON DELETE CASCADE, n INTEGER, target TEXT)")
        try execute("CREATE INDEX IF NOT EXISTS target_links ON links(target)")
    }

    deinit { sqlite3_close(db) }

    private func failure() -> OrgError { OrgError(String(cString: sqlite3_errmsg(db))) }

    @discardableResult
    private func execute(_ sql: String, _ values: [String] = []) throws -> [[String]] {
        var stmt: OpaquePointer?
        guard sqlite3_prepare_v2(db, sql, -1, &stmt, nil) == SQLITE_OK else { throw failure() }
        defer { sqlite3_finalize(stmt) }
        for (i, value) in values.enumerated() {
            guard sqlite3_bind_text(stmt, Int32(i + 1), value, Int32(value.utf8.count), unsafeBitCast(-1, to: sqlite3_destructor_type.self)) == SQLITE_OK else { throw failure() }
        }
        var rows: [[String]] = []
        while true {
            switch sqlite3_step(stmt) {
            case SQLITE_DONE: return rows
            case SQLITE_ROW:
                rows.append((0..<sqlite3_column_count(stmt)).map { String(cString: sqlite3_column_text(stmt, $0)) })
            default: throw failure()
            }
        }
    }

    public func refresh() throws {
        let fm = FileManager.default
        try execute("BEGIN IMMEDIATE")
        do {
            var previous = Dictionary(uniqueKeysWithValues: try execute("SELECT path, stamp FROM files").map { ($0[0], $0[1]) })
            let keys: Set<URLResourceKey> = [.isRegularFileKey, .isSymbolicLinkKey, .contentModificationDateKey, .fileSizeKey]
            var walkError: Error?
            if fm.fileExists(atPath: root.path) {
                guard let walk = fm.enumerator(at: root, includingPropertiesForKeys: Array(keys), options: [.skipsHiddenFiles],
                                               errorHandler: { _, error in walkError = error; return false }) else { throw OrgError("Cannot list the notes folder.") }
                for case let url as URL in walk where url.pathExtension.lowercased() == "org" {
                    let info = try url.resourceValues(forKeys: keys)
                    guard info.isRegularFile == true, info.isSymbolicLink != true else { continue }
                    let stamp = "\(info.contentModificationDate?.timeIntervalSince1970 ?? 0)/\(info.fileSize ?? 0)"
                    if previous.removeValue(forKey: url.path) == stamp { continue }
                    let file = OrgFile(try String(contentsOf: url, encoding: .utf8))
                    try execute("DELETE FROM files WHERE path=?", [url.path])
                    let title = file.title ?? url.deletingPathExtension().lastPathComponent
                    try execute("INSERT INTO files VALUES(?,?,?,?,?)", [url.path, stamp, title, file.id ?? "", folded(title)])
                    for line in file.lines {
                        let key = [url.path, String(line.number)]
                        try execute("INSERT INTO lines VALUES(?,?,?,?)", key + [line.text, folded(line.text)])
                        for id in line.targets { try execute("INSERT INTO links VALUES(?,?,?)", key + [id]) }
                    }
                }
                if let walkError { throw walkError }
            }
            for path in previous.keys { try execute("DELETE FROM files WHERE path=?", [path]) }
            try execute("COMMIT")
        } catch {
            _ = try? execute("ROLLBACK")
            throw error
        }
    }

    private func folded(_ value: String) -> String {
        value.folding(options: .caseInsensitive, locale: Locale(identifier: "en_US_POSIX")).precomposedStringWithCanonicalMapping
    }

    public func search(_ query: NoteQuery) throws -> [NoteHit] {
        let sql: String
        let value: String
        switch query {
        case .titles(let text):
            sql = "SELECT path,title,id,0,'' FROM files WHERE instr(folded_title,?) ORDER BY title COLLATE NOCASE,path LIMIT 200"
            value = folded(text)
        case .target(let id):
            sql = "SELECT path,title,id,0,'' FROM files WHERE id=? ORDER BY path"
            value = id
        case .body(let text):
            guard !text.isEmpty else { return [] }
            sql = "SELECT path,title,id,n,body FROM lines JOIN files USING(path) WHERE instr(folded_body,?) ORDER BY title,path,n LIMIT 200"
            value = folded(text)
        case .backlinks(let id):
            sql = "SELECT path,title,id,n,body FROM links JOIN lines USING(path,n) JOIN files USING(path) WHERE target=? ORDER BY title,path,n LIMIT 200"
            value = id
        }
        return try execute(sql, [value]).map {
            NoteHit(url: URL(fileURLWithPath: $0[0]), title: $0[1], id: $0[2], line: Int($0[3]) ?? 0, excerpt: $0[4])
        }
    }

    public func randomNote() throws -> NoteHit? {
        try execute("SELECT path,title,id FROM files WHERE id != '' ORDER BY random() LIMIT 1").first.map {
            NoteHit(url: URL(fileURLWithPath: $0[0]), title: $0[1], id: $0[2], line: 0, excerpt: "")
        }
    }

    public func create(title raw: String) throws -> NoteHit {
        let title = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !title.isEmpty, !title.contains(where: \.isNewline) else { throw OrgError("Enter a single-line title.") }
        let id = UUID().uuidString.lowercased()
        let slug = title.lowercased().split(whereSeparator: { !$0.isLetter && !$0.isNumber }).joined(separator: "-")
        let name = String(slug.prefix(while: { $0.isASCII }).prefix(80))
        let url = root.appendingPathComponent((name.isEmpty ? "note" : name) + "-" + id.prefix(8) + ".org")
        try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
        try Data(":PROPERTIES:\n:ID: \(id)\n:END:\n#+title: \(title)\n\n".utf8).write(to: url, options: .withoutOverwriting)
        return NoteHit(url: url, title: title, id: id, line: 0, excerpt: "")
    }
}
