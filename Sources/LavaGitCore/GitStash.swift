import CGit2
import Foundation

extension GitRepository {
    /// Puts the changes to `paths` aside, staged and unstaged, as
    /// `git stash push -u -- <paths>` does: untracked files among them go
    /// too, and the working tree and index go back to HEAD for those paths
    /// only. Everything else is left where it is. `message` names the stash
    /// in `git stash list`; nil gives git's own "On <branch>: …" line.
    ///
    /// Through the `git` command: libgit2 1.9 takes the paths and still
    /// resets every other file in the working tree to the index, which
    /// would throw away exactly the changes the user chose not to stash.
    public func stash(_ paths: [String], message: String? = nil) throws {
        guard !paths.isEmpty else { return }
        var arguments = ["stash", "push", "--include-untracked", "--quiet"]
        if let message { arguments += ["--message", message] }
        // Literal paths, as everywhere here: `[1].txt` is that file.
        arguments += ["--"] + paths.map { ":(literal)" + $0 }
        try GitCommand.check("stash", executable, arguments, in: root)
    }

    /// How many stashes there are.
    public func stashCount() throws -> Int {
        try withRepository { repo in
            final class Count { var value = 0 }
            let count = Count()
            let box = Unmanaged.passUnretained(count).toOpaque()
            let result = git_stash_foreach(repo, { _, _, _, payload in
                Unmanaged<Count>.fromOpaque(payload!).takeUnretainedValue().value += 1
                return 0
            }, box)
            // No stash ref at all is an empty list, not an error.
            if result < 0, result != GIT_ENOTFOUND.rawValue { throw LibGit.error("stash list") }
            return count.value
        }
    }

    /// Applies the newest stash and drops it, as `git stash pop --index`:
    /// what was staged when it was stashed comes back staged. Refused, with
    /// the stash kept, when it would overwrite a change in the working tree.
    /// The `git` command, for the same reason as `stash`.
    public func popStash() throws {
        try GitCommand.check("stash pop", executable, ["stash", "pop", "--index", "--quiet"], in: root)
    }

    /// The changes to `paths` as a patch `git apply` takes: the index
    /// against HEAD with `staged`, else the working tree against the index —
    /// untracked files as additions, which is how they are shown here.
    public func patch(_ paths: [String], staged: Bool) throws -> String {
        guard !paths.isEmpty else { return "" }
        return try withRepository { repo in
            var options = git_diff_options()
            try LibGit.check("diff options") { git_diff_options_init(&options, UInt32(GIT_DIFF_OPTIONS_VERSION)) }
            options.flags = GIT_DIFF_DISABLE_PATHSPEC_MATCH.rawValue
                | (staged ? 0 : GIT_DIFF_INCLUDE_UNTRACKED.rawValue
                    | GIT_DIFF_SHOW_UNTRACKED_CONTENT.rawValue
                    | GIT_DIFF_RECURSE_UNTRACKED_DIRS.rawValue)
            return try LibGit.withStrings(paths) { array in
                options.pathspec = array
                let diff: OpaquePointer
                if staged {
                    let tree = Self.headTree(repo)
                    defer { if let tree { git_tree_free(tree) } }
                    diff = try LibGit.check("diff") { git_diff_tree_to_index(&$0, repo, tree, nil, &options) }
                } else {
                    diff = try LibGit.check("diff") { git_diff_index_to_workdir(&$0, repo, nil, &options) }
                }
                defer { git_diff_free(diff) }
                var buffer = git_buf()
                defer { git_buf_dispose(&buffer) }
                try LibGit.check("patch") { git_diff_to_buf(&buffer, diff, GIT_DIFF_FORMAT_PATCH) }
                guard let pointer = buffer.ptr else { return "" }
                return String(decoding: UnsafeRawBufferPointer(start: pointer, count: buffer.size), as: UTF8.self)
            }
        }
    }
}
