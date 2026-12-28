import CGit2
import Foundation
import LavaSystem

public struct GitBlameCommit: Sendable, Equatable {
    public let oid: String
    public let author: String
    public let email: String
    public let date: Date
    public let message: String

    public init(oid: String, author: String, email: String, date: Date, message: String) {
        self.oid = oid
        self.author = author
        self.email = email
        self.date = date
        self.message = message
    }

    public var shortOID: String { String(oid.prefix(8)) }
    public var subject: String { String(message.prefix { !$0.isNewline }) }

    /// The message with its paragraphs unwrapped, for text that wraps by
    /// itself — a tooltip, a card. Commit messages are broken at about 72
    /// columns by convention, and wrapping those lines again at another
    /// width leaves a stub at the end of each one. A line that starts a list
    /// item (`-`, `*`, `1.`) or is indented — code, a table — keeps its own
    /// line, as does anything after a blank line.
    public var reflowedMessage: String {
        Self.reflow(message.trimmingCharacters(in: .whitespacesAndNewlines)[...])
    }

    /// The description below the subject, with prose reflowed for display.
    public var reflowedBody: String {
        let body = message.drop(while: { !$0.isNewline }).dropFirst()
        return Self.reflow(body.drop(while: { $0.isNewline }))
    }

    private static func reflow(_ text: Substring) -> String {
        var paragraphs: [String] = []
        var current: String?
        // Only plain prose takes the next line: code and list items keep
        // their lines, and what follows them starts a line of its own.
        var currentJoins = false
        func isBlock(_ line: Substring) -> Bool {
            guard let first = line.first else { return false }
            if first == " " || first == "\t" { return true }
            if line.hasPrefix("- ") || line.hasPrefix("* ") || line.hasPrefix("+ ") { return true }
            let digits = line.prefix { $0.isNumber }
            return !digits.isEmpty && (line.dropFirst(digits.count).hasPrefix(". ")
                || line.dropFirst(digits.count).hasPrefix(") "))
        }
        for line in text.split(omittingEmptySubsequences: false, whereSeparator: \.isNewline) {
            let trimmed = line.trimmingCharacters(in: .whitespaces)
            if trimmed.isEmpty {
                if let current { paragraphs.append(current) }
                paragraphs.append("")
                current = nil
                currentJoins = false
            } else if let open = current, currentJoins, !isBlock(line) {
                current = open + " " + trimmed
            } else {
                if let current { paragraphs.append(current) }
                let block = isBlock(line)
                current = block && (line.first == " " || line.first == "\t") ? String(line) : trimmed
                currentJoins = !block
            }
        }
        if let current { paragraphs.append(current) }
        // Several blank lines in a row are one paragraph break.
        var out: [String] = []
        for paragraph in paragraphs where !(paragraph.isEmpty && out.last?.isEmpty == true) {
            out.append(paragraph)
        }
        if out.first == "" { out.removeFirst() }
        if out.last == "" { out.removeLast() }
        return out.joined(separator: "\n")
    }

    public func authorLabel(userEmail: String?) -> String {
        if let userEmail, !userEmail.isEmpty, email.caseInsensitiveCompare(userEmail) == .orderedSame {
            return "You"
        }
        return author
    }

    public func hint(userEmail: String?, now: Date) -> String {
        "\(authorLabel(userEmail: userEmail)), \(BlameDate.relative(date, now: now)) • \(subject)"
    }
}

public enum BlameDate {
    public static func relative(_ date: Date, now: Date) -> String {
        let seconds = max(0, Int(now.timeIntervalSince(date)))
        for (length, unit) in [(365 * 86400, "year"), (30 * 86400, "month"), (86400, "day"),
                               (3600, "hour"), (60, "minute")] where seconds >= length {
            let count = seconds / length
            let suffix = count == 1 ? "" : "s"
            return "\(count) \(unit)\(suffix) ago"
        }
        return "now"
    }

    public static func exact(_ date: Date, timeZone: TimeZone = .current) -> String {
        let formatter = DateFormatter()
        formatter.locale = Locale(identifier: "en_US_POSIX")
        formatter.timeZone = timeZone
        formatter.dateFormat = "d"
        let day = formatter.string(from: date)
        let number = Int(day) ?? 0
        let suffix: String
        switch number {
        case 1, 21, 31: suffix = "st"
        case 2, 22: suffix = "nd"
        case 3, 23: suffix = "rd"
        default: suffix = "th"
        }
        formatter.dateFormat = "MMMM d'\(suffix),' yyyy h:mm a"
        return formatter.string(from: date)
    }
}

/// Immutable attribution for a file at a particular commit.
public struct GitBlame: Sendable {
    /// Zero-based lines of the committed file, and who last changed them.
    public struct Hunk: Sendable {
        public let lines: Range<Int>
        public let commit: GitBlameCommit

        public init(lines: Range<Int>, commit: GitBlameCommit) {
            self.lines = lines
            self.commit = commit
        }
    }

    /// In line order, not overlapping.
    public let hunks: [Hunk]
    public let userEmail: String?

    public init(hunks: [Hunk], userEmail: String?) {
        self.hunks = hunks
        self.userEmail = userEmail
    }

    /// The commit responsible for a zero-based line of the committed file.
    public subscript(line: Int) -> GitBlameCommit? {
        var low = 0
        var high = hunks.count
        while low < high {
            let mid = low + (high - low) / 2
            let hunk = hunks[mid]
            if line < hunk.lines.lowerBound { high = mid }
            else if line >= hunk.lines.upperBound { low = mid + 1 }
            else { return hunk.commit }
        }
        return nil
    }
}

extension GitRepository {
    /// The current HEAD commit, or nil before the first commit.
    public func headOID() throws -> String? {
        try withRepository { repo in
            var oid = git_oid()
            guard git_reference_name_to_id(&oid, repo, "HEAD") == 0 else { return nil }
            return Self.hex(&oid)
        }
    }

    /// The folders a move of HEAD writes into, for a file watcher to stand
    /// in for asking every few seconds. git moves HEAD by renaming a new file
    /// into place: `HEAD` itself in this working tree's git folder (a
    /// checkout, a detached HEAD), the branch's file under `refs/heads` (a
    /// commit, a reset, a pull), or `packed-refs` in the common folder (a
    /// `gc`). A linked worktree has its own git folder and shares the common
    /// one. The branch's folder may not exist yet — `refs/heads/feature/`
    /// before the first commit on `feature/x` — so the nearest one that does
    /// stands in, and the first commit creating it is seen there.
    ///
    /// Recompute after a change: a checkout moves HEAD to another branch,
    /// whose file can be in another folder.
    public func headFolders() throws -> Set<String> {
        try withRepository { repo in
            func folder(_ pointer: UnsafePointer<CChar>?) -> URL? {
                pointer.map { URL(fileURLWithPath: String(cString: $0), isDirectory: true).normalizedFileURL }
            }
            var out = Set<String>()
            guard let gitDirectory = folder(git_repository_path(repo)) else { return out }
            let common = folder(git_repository_commondir(repo)) ?? gitDirectory
            out.insert(gitDirectory.path)
            out.insert(common.path)
            var head: OpaquePointer?
            if git_reference_lookup(&head, repo, "HEAD") == 0, let head {
                defer { git_reference_free(head) }
                if git_reference_type(head) == GIT_REFERENCE_SYMBOLIC,
                   let target = git_reference_symbolic_target(head) {
                    var directory = common.appendingPathComponent(String(cString: target))
                        .deletingLastPathComponent()
                    while !FileManager.default.fileExists(atPath: directory.path),
                          directory.path.count > common.path.count {
                        directory = directory.deletingLastPathComponent()
                    }
                    out.insert(directory.normalizedFileURL.path)
                }
            }
            return out
        }
    }

    /// Pins blame to the same commit as the caller's baseline, even if HEAD moves
    /// while this runs. The caller can reuse commit metadata across files.
    public func blame(_ url: URL, at oid: String, commits: inout [String: GitBlameCommit]) throws -> GitBlame? {
        guard let path = relativePath(of: url) else { return nil }
        return try withRepository { repo in
            var options = git_blame_options()
            try LibGit.check("blame options") {
                git_blame_options_init(&options, UInt32(GIT_BLAME_OPTIONS_VERSION))
            }
            try LibGit.check("blame revision") { git_oid_fromstr(&options.newest_commit, oid) }
            let blame = try LibGit.check("blame") { git_blame_file(&$0, repo, path, &options) }
            defer { git_blame_free(blame) }

            var hunks: [GitBlame.Hunk] = []
            for index in 0..<git_blame_get_hunk_count(blame) {
                guard let hunk = git_blame_get_hunk_byindex(blame, index)?.pointee,
                      hunk.final_start_line_number > 0 else { continue }
                var commitID = hunk.final_commit_id
                let key = Self.hex(&commitID)
                let commit: GitBlameCommit
                if let cached = commits[key] {
                    commit = cached
                } else {
                    commit = try Self.blameCommit(key, id: &commitID, in: repo)
                    commits[key] = commit
                }
                let start = hunk.final_start_line_number - 1
                hunks.append(.init(lines: start..<(start + hunk.lines_in_hunk), commit: commit))
            }
            return GitBlame(hunks: hunks, userEmail: Self.userEmail(in: repo))
        }
    }

    static func hex(_ oid: inout git_oid) -> String {
        // libgit2 owns a thread-local buffer, so copy before the next call.
        String(cString: git_oid_tostr_s(&oid))
    }

    static func userEmail(in repo: OpaquePointer) -> String? {
        var config: OpaquePointer?
        guard git_repository_config(&config, repo) == 0, let config else { return nil }
        defer { git_config_free(config) }
        var buffer = git_buf()
        defer { git_buf_dispose(&buffer) }
        guard git_config_get_string_buf(&buffer, config, "user.email") == 0 else { return nil }
        return buffer.ptr.map { String(cString: $0) }
    }

    static func blameCommit(_ key: String, id: inout git_oid, in repo: OpaquePointer) throws -> GitBlameCommit {
        let commit = try LibGit.check("blame commit") { git_commit_lookup(&$0, repo, &id) }
        defer { git_commit_free(commit) }
        let signature = git_commit_author(commit).pointee
        return GitBlameCommit(
            oid: key, author: signature.name.map { String(cString: $0) } ?? "",
            email: signature.email.map { String(cString: $0) } ?? "",
            date: Date(timeIntervalSince1970: TimeInterval(signature.when.time)),
            message: git_commit_message_raw(commit).map { String(cString: $0) } ?? ""
        )
    }
}
