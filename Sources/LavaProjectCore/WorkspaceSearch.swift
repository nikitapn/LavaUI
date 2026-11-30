import Foundation

/// Searching the folder the editor has open: the list of its files as
/// ripgrep walks it, and a search of their contents.
///
/// The second piece of the seam remote workspaces need, beside
/// `WorkspaceFiles` (docs/lavaeditor-remote.md). Both are ripgrep, and for a
/// remote folder ripgrep runs on the host, next to the files: a walk of the
/// tree over the network would cost a round trip per folder, and the answer
/// is a fraction of what it reads. Unsaved buffers are not this layer's
/// concern — the search panel searches those itself and lays them over the
/// answer, whichever machine it came from.
///
/// Both calls block; run them on a worker.
public protocol WorkspaceSearch: Sendable {
    /// Absolute paths of the files under `root`, `.gitignore`, `.ignore` and
    /// hidden folders respected. Nil when it could not be listed — ripgrep
    /// is not installed, or failed.
    func files(root: URL) -> [String]?

    /// Matches of `options` under `root`, at most `limit`. `paths`, relative
    /// to `root`, limits it to those files; nil walks the whole root.
    /// Throws `CancellationError` once `cancellation` is cancelled.
    func search(
        root: URL, options: ProjectSearchOptions, cancellation: ProjectSearchCancellation,
        limit: Int, paths: [String]?
    ) throws -> ProjectSearchResult
}

extension WorkspaceSearch {
    public func search(
        root: URL, options: ProjectSearchOptions, cancellation: ProjectSearchCancellation,
        paths: [String]? = nil
    ) throws -> ProjectSearchResult {
        try search(root: root, options: options, cancellation: cancellation,
                   limit: ProjectSearchEngine.matchLimit, paths: paths)
    }
}

/// ripgrep on this machine.
public struct LocalWorkspaceSearch: WorkspaceSearch {
    public init() {}

    public func files(root: URL) -> [String]? {
        ProjectFiles.list(root: root)
    }

    public func search(
        root: URL, options: ProjectSearchOptions, cancellation: ProjectSearchCancellation,
        limit: Int, paths: [String]?
    ) throws -> ProjectSearchResult {
        try ProjectSearchEngine.search(root: root, options: options, cancellation: cancellation,
                                       limit: limit, paths: paths)
    }
}
