import Foundation
import LavaEditorHostAPI
import LavaGitCore
import LavaProjectCore

// The editor's own value types and the host contract's, both ways. The host
// turns what its `Local…` code answers into these; the editor's remote
// adapters turn them back, so nothing above the seam sees a wire type.

// MARK: - Files

extension FileInfo {
    init(_ info: WorkspaceFileInfo) {
        let kind: FileKind = switch info.kind {
        case .file: .file
        case .directory: .directory
        case .symlink: .symlink
        case .other: .other
        }
        self.init(kind: kind, mode: info.mode, size: info.size,
                  modified: info.modified.timeIntervalSince1970)
    }

    var local: WorkspaceFileInfo {
        let kind: WorkspaceFileInfo.Kind = switch self.kind {
        case .file: .file
        case .directory: .directory
        case .symlink: .symlink
        case .other: .other
        }
        return WorkspaceFileInfo(kind: kind, mode: mode, size: size,
                                 modified: Date(timeIntervalSince1970: modified))
    }
}

// MARK: - Search

extension SearchOptions {
    init(_ options: ProjectSearchOptions) {
        self.init(query: options.query, caseSensitive: options.caseSensitive,
                  wholeWord: options.wholeWord, regularExpression: options.regularExpression,
                  include: options.include, exclude: options.exclude)
    }

    var local: ProjectSearchOptions {
        var options = ProjectSearchOptions()
        options.query = query
        options.caseSensitive = caseSensitive
        options.wholeWord = wholeWord
        options.regularExpression = regularExpression
        options.include = include
        options.exclude = exclude
        return options
    }
}

extension SearchFile {
    init(_ file: ProjectSearchFile) {
        self.init(path: file.path, lines: file.lines.map { line in
            SearchLine(number: UInt32(line.number), text: line.text,
                       matches: line.matches.map { MatchRange(start: UInt32($0.lowerBound),
                                                              end: UInt32($0.upperBound)) })
        }, count: UInt32(file.count))
    }

    var local: ProjectSearchFile {
        ProjectSearchFile(path: path, lines: lines.compactMap { line in
            let matches = line.matches.map { Int($0.start)..<Int(max($0.start, $0.end)) }
            // A line is a match; one without any is not something the
            // preview can be built for.
            guard !matches.isEmpty else { return nil }
            return ProjectSearchLine(number: Int(line.number), text: line.text, matches: matches)
        }, count: Int(count))
    }
}

// MARK: - Git

extension GitStatusEntry.Change {
    var wire: ChangeKind {
        switch self {
        case .unmodified: .unmodified
        case .modified: .modified
        case .typeChanged: .typeChanged
        case .added: .added
        case .deleted: .deleted
        case .renamed: .renamed
        case .copied: .copied
        case .updatedUnmerged: .updatedUnmerged
        }
    }
}

extension ChangeKind {
    var local: GitStatusEntry.Change {
        switch self {
        case .unmodified: .unmodified
        case .modified: .modified
        case .typeChanged: .typeChanged
        case .added: .added
        case .deleted: .deleted
        case .renamed: .renamed
        case .copied: .copied
        case .updatedUnmerged: .updatedUnmerged
        }
    }
}

extension StatusEntry {
    init(_ entry: GitStatusEntry) {
        let kind: StatusKind = switch entry.kind {
        case .tracked: .tracked
        case .untracked: .untracked
        case .conflicted: .conflicted
        case .ignored: .ignored
        }
        self.init(path: entry.path, originalPath: entry.originalPath, kind: kind,
                  staged: entry.staged.wire, unstaged: entry.unstaged.wire)
    }

    var local: GitStatusEntry {
        let kind: GitStatusEntry.Kind = switch self.kind {
        case .tracked: .tracked
        case .untracked: .untracked
        case .conflicted: .conflicted
        case .ignored: .ignored
        }
        return GitStatusEntry(path: path, originalPath: originalPath, kind: kind,
                              staged: staged.local, unstaged: unstaged.local)
    }
}

extension Revision {
    init(_ revision: GitRepository.Revision) {
        switch revision {
        case .head: self.init(kind: .head, commit: "")
        case .index: self.init(kind: .index, commit: "")
        case .commit(let commit): self.init(kind: .commit, commit: commit)
        }
    }

    var local: GitRepository.Revision {
        switch kind {
        case .head: .head
        case .index: .index
        case .commit: .commit(commit)
        }
    }
}

extension Contents {
    init(_ contents: GitRepository.Contents) {
        switch contents {
        case .text(let text): self.init(kind: .text, text: text)
        case .absent: self.init(kind: .absent, text: "")
        case .binary: self.init(kind: .binary, text: "")
        }
    }

    var local: GitRepository.Contents {
        switch kind {
        case .text: .text(text)
        case .absent: .absent
        case .binary: .binary
        }
    }
}

extension Commit {
    init(_ commit: GitBlameCommit) {
        self.init(oid: commit.oid, author: commit.author, email: commit.email,
                  date: commit.date.timeIntervalSince1970, message: commit.message)
    }

    var local: GitBlameCommit {
        GitBlameCommit(oid: oid, author: author, email: email,
                       date: Date(timeIntervalSince1970: date), message: message)
    }
}

extension Log {
    init(_ log: GitLog) {
        self.init(head: log.head, commits: log.commits.map(Commit.init), userEmail: log.userEmail,
                  hasMore: log.hasMore)
    }

    var local: GitLog {
        GitLog(head: head, commits: commits.map(\.local), userEmail: userEmail, hasMore: hasMore)
    }
}

extension CommitChanges {
    init(_ changes: GitCommitChanges) {
        self.init(parent: changes.parent, files: changes.files.map { file in
            let change: CommitFileChange = switch file.change {
            case .added: .added
            case .modified: .modified
            case .deleted: .deleted
            case .renamed: .renamed
            case .copied: .copied
            case .typeChanged: .typeChanged
            }
            return CommitFile(path: file.path, oldPath: file.oldPath, change: change)
        })
    }

    var local: GitCommitChanges {
        GitCommitChanges(parent: parent, files: files.map { file in
            let change: GitCommitFile.Change = switch file.change {
            case .added: .added
            case .modified: .modified
            case .deleted: .deleted
            case .renamed: .renamed
            case .copied: .copied
            case .typeChanged: .typeChanged
            }
            return GitCommitFile(path: file.path, oldPath: file.oldPath, change: change)
        })
    }
}

extension Blame {
    /// Each commit once, hunks pointing at it by index: a file's blame is
    /// mostly the same few commits.
    init(_ blame: GitBlame) {
        var index: [String: UInt32] = [:]
        var commits: [Commit] = []
        let hunks = blame.hunks.map { hunk in
            let at = index[hunk.commit.oid] ?? {
                let at = UInt32(commits.count)
                index[hunk.commit.oid] = at
                commits.append(Commit(hunk.commit))
                return at
            }()
            return BlameHunk(start: UInt32(hunk.lines.lowerBound), end: UInt32(hunk.lines.upperBound),
                             commit: at)
        }
        self.init(hunks: hunks, commits: commits, userEmail: blame.userEmail)
    }

    /// Nil when a hunk names a commit the message does not have.
    var local: GitBlame? {
        let commits = commits.map(\.local)
        var hunks: [GitBlame.Hunk] = []
        for hunk in self.hunks {
            guard commits.indices.contains(Int(hunk.commit)), hunk.end >= hunk.start else { return nil }
            hunks.append(GitBlame.Hunk(lines: Int(hunk.start)..<Int(hunk.end),
                                       commit: commits[Int(hunk.commit)]))
        }
        return GitBlame(hunks: hunks, userEmail: userEmail)
    }
}

extension Branch {
    init(_ branch: GitBranch) {
        self.init(name: branch.name, isHead: branch.isHead, upstream: branch.upstream,
                  ahead: Int32(clamping: branch.ahead), behind: Int32(clamping: branch.behind),
                  subject: branch.subject, date: branch.date.timeIntervalSince1970)
    }

    var local: GitBranch {
        GitBranch(name: name, isHead: isHead, upstream: upstream, ahead: Int(ahead), behind: Int(behind),
                  subject: subject, date: Date(timeIntervalSince1970: date))
    }
}

extension Worktree {
    init(_ worktree: GitWorktree) {
        self.init(name: worktree.name, root: worktree.root.path, branch: worktree.branch,
                  isMain: worktree.isMain, isLocked: worktree.isLocked)
    }

    var local: GitWorktree {
        GitWorktree(name: name, root: URL(fileURLWithPath: root), branch: branch, isMain: isMain,
                    isLocked: isLocked)
    }
}

extension CheckoutRefused {
    init(_ error: GitCheckoutError) {
        switch error {
        case .wouldOverwrite(let paths):
            self.init(kind: .wouldOverwrite, paths: paths, branch: "", worktree: "")
        case .checkedOutElsewhere(let branch, let worktree):
            self.init(kind: .checkedOutElsewhere, paths: [], branch: branch, worktree: worktree.path)
        case .operationInProgress:
            self.init(kind: .operationInProgress, paths: [], branch: "", worktree: "")
        }
    }

    var local: GitCheckoutError {
        switch kind {
        case .wouldOverwrite: .wouldOverwrite(paths)
        case .checkedOutElsewhere: .checkedOutElsewhere(branch: branch, worktree: URL(fileURLWithPath: worktree))
        case .operationInProgress: .operationInProgress
        }
    }
}
