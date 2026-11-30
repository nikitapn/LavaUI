import CGit2
import Foundation

/// The commits reachable from HEAD, newest first — the Source Control
/// panel's COMMITS list.
public struct GitLog: Sendable, Equatable {
    /// The commit HEAD was on when this was read: a log is read again only
    /// when it has moved.
    public let head: String?
    public let commits: [GitBlameCommit]
    /// `user.email`, which is "You".
    public let userEmail: String?
    /// More commits exist past `commits`.
    public let hasMore: Bool

    public init(head: String?, commits: [GitBlameCommit], userEmail: String?, hasMore: Bool) {
        self.head = head
        self.commits = commits
        self.userEmail = userEmail
        self.hasMore = hasMore
    }
}

/// One file a commit changed, against its first parent.
public struct GitCommitFile: Sendable, Equatable, Identifiable {
    public enum Change: Sendable, Equatable {
        case added, modified, deleted, renamed, copied, typeChanged

        /// The letter a Source Control list shows.
        public var letter: String {
            switch self {
            case .added: "A"
            case .modified: "M"
            case .deleted: "D"
            case .renamed: "R"
            case .copied: "C"
            case .typeChanged: "T"
            }
        }
    }

    /// Where it is after the commit (before it, for a deletion).
    public let path: String
    /// Where it was before a rename or copy.
    public let oldPath: String?
    public let change: Change

    public var id: String { path }

    public init(path: String, oldPath: String?, change: Change) {
        self.path = path
        self.oldPath = oldPath
        self.change = change
    }
}

/// What a commit changed: its files, and the parent they are compared with
/// — nil for the first commit, whose files are all added.
public struct GitCommitChanges: Sendable, Equatable {
    public let parent: String?
    public let files: [GitCommitFile]

    public init(parent: String?, files: [GitCommitFile]) {
        self.parent = parent
        self.files = files
    }
}

extension GitRepository {
    /// Up to `limit` commits from HEAD, newest first in the order `git log`
    /// gives them (topological, then by time). Nil `head` and no commits in
    /// a repository with none yet.
    public func log(limit: Int) throws -> GitLog {
        try withRepository { repo in
            let email = Self.userEmail(in: repo)
            var headID = git_oid()
            guard git_reference_name_to_id(&headID, repo, "HEAD") == 0 else {
                return GitLog(head: nil, commits: [], userEmail: email, hasMore: false)
            }
            let head = Self.hex(&headID)
            let walk = try LibGit.check("revwalk") { git_revwalk_new(&$0, repo) }
            defer { git_revwalk_free(walk) }
            git_revwalk_sorting(walk, GIT_SORT_TOPOLOGICAL.rawValue | GIT_SORT_TIME.rawValue)
            try LibGit.check("revwalk push") { git_revwalk_push(walk, &headID) }
            var commits: [GitBlameCommit] = []
            var id = git_oid()
            while git_revwalk_next(&id, walk) == 0 {
                guard commits.count < limit else {
                    return GitLog(head: head, commits: commits, userEmail: email, hasMore: true)
                }
                let key = Self.hex(&id)
                commits.append(try Self.blameCommit(key, id: &id, in: repo))
            }
            return GitLog(head: head, commits: commits, userEmail: email, hasMore: false)
        }
    }

    /// The files `oid` changed against its first parent — what a merge
    /// brought into the branch — with renames found as `git log` finds them.
    public func changes(in oid: String) throws -> GitCommitChanges {
        try withRepository { repo in
            var id = git_oid()
            try LibGit.check("commit id") { git_oid_fromstr(&id, oid) }
            let commit = try LibGit.check("commit") { git_commit_lookup(&$0, repo, &id) }
            defer { git_commit_free(commit) }
            let tree = try LibGit.check("tree") { git_commit_tree(&$0, commit) }
            defer { git_tree_free(tree) }

            var parentID: String?
            var parentTree: OpaquePointer?
            defer { if let parentTree { git_tree_free(parentTree) } }
            if git_commit_parentcount(commit) > 0 {
                let parent = try LibGit.check("parent") { git_commit_parent(&$0, commit, 0) }
                defer { git_commit_free(parent) }
                var pid = git_commit_id(parent).pointee
                parentID = Self.hex(&pid)
                parentTree = try LibGit.check("parent tree") { git_commit_tree(&$0, parent) }
            }

            let diff = try LibGit.check("diff") { git_diff_tree_to_tree(&$0, repo, parentTree, tree, nil) }
            defer { git_diff_free(diff) }
            var find = git_diff_find_options()
            try LibGit.check("find options") {
                git_diff_find_options_init(&find, UInt32(GIT_DIFF_FIND_OPTIONS_VERSION))
            }
            find.flags = GIT_DIFF_FIND_RENAMES.rawValue
            try LibGit.check("renames") { git_diff_find_similar(diff, &find) }

            var files: [GitCommitFile] = []
            for index in 0..<git_diff_num_deltas(diff) {
                guard let delta = git_diff_get_delta(diff, index)?.pointee else { continue }
                let new = delta.new_file.path.map { String(cString: $0) }
                let old = delta.old_file.path.map { String(cString: $0) }
                let change: GitCommitFile.Change
                switch delta.status {
                case GIT_DELTA_ADDED: change = .added
                case GIT_DELTA_DELETED: change = .deleted
                case GIT_DELTA_RENAMED: change = .renamed
                case GIT_DELTA_COPIED: change = .copied
                case GIT_DELTA_TYPECHANGE: change = .typeChanged
                default: change = .modified
                }
                let path = (change == .deleted ? old : new) ?? old ?? ""
                let moved = change == .renamed || change == .copied ? old : nil
                files.append(GitCommitFile(path: path, oldPath: moved, change: change))
            }
            return GitCommitChanges(parent: parentID, files: files)
        }
    }
}
