import Foundation
import LavaEditorHostAPI
import LavaProjectCore
import NPRPC

/// `RemoteSearch`: ripgrep on the host, through `LocalWorkspaceSearch`.
///
/// Both calls run ripgrep to the end before the first message, so a failure
/// is raised rather than cutting a result short — which also means a search
/// is not stopped by the editor cancelling the stream. A search is capped at
/// its limit, so that costs at most one walk.
final class SearchServantImpl: RemoteSearchServant, @unchecked Sendable {
    /// Paths per message of `Files`, files per message of `Search`.
    static let pathBatch = 512
    static let fileBatch = 64

    private let lease: WorkspaceLease
    private let local = LocalWorkspaceSearch()

    init(lease: WorkspaceLease) {
        self.lease = lease
        super.init()
    }

    private func check() throws {
        if lease.isRevoked { throw SearchFailed(message: "The folder is open in another editor now.") }
    }

    override func files(root: String) throws -> AsyncStream<[String]> {
        try check()
        guard let paths = local.files(root: URL(fileURLWithPath: root)) else {
            throw SearchFailed(message: HostTools.find("rg") == nil
                ? "ripgrep (rg) is not installed on the host."
                : "ripgrep could not list \(root).")
        }
        return AsyncStream { continuation in
            for start in stride(from: 0, to: paths.count, by: Self.pathBatch) {
                continuation.yield(Array(paths[start..<min(start + Self.pathBatch, paths.count)]))
            }
            continuation.finish()
        }
    }

    override func search(root: String, options: SearchOptions, limit: UInt32,
                         paths: [String]?) throws -> AsyncStream<SearchBatch> {
        try check()
        let result: ProjectSearchResult
        do {
            result = try local.search(root: URL(fileURLWithPath: root), options: options.local,
                                      cancellation: ProjectSearchCancellation(), limit: Int(limit),
                                      paths: paths)
        } catch ProjectSearchError.missingRipgrep {
            throw SearchFailed(message: "ripgrep (rg) is not installed on the host.")
        } catch {
            throw SearchFailed(message: error.localizedDescription)
        }
        let files = result.files.map(SearchFile.init)
        return AsyncStream { continuation in
            var start = 0
            repeat {
                let end = min(start + Self.fileBatch, files.count)
                continuation.yield(SearchBatch(files: Array(files[start..<end]),
                                               capped: end == files.count && result.capped))
                start = end
            } while start < files.count
            continuation.finish()
        }
    }
}
