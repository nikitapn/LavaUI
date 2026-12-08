import Foundation
import LavaForgeAPI

/// The engine's calls to the app, made in order on a thread of their own.
///
/// In order, because the app must see a buffer attached before a frame is
/// presented in it, and frames in the order they were drawn. On a thread of
/// its own, because `Present` does not return until the compositor has copied
/// the frame — the reply is the release — and the loop must go on to the next
/// frame meanwhile. With three buffers, up to three presents wait here.
final class Outbox: @unchecked Sendable {
    private let queue = DispatchQueue(label: "lava-forge-outbox")
    private let viewport: ForgeViewport

    init(viewport: ForgeViewport) {
        self.viewport = viewport
    }

    /// Queues a call. A failure is logged and dropped: the usual cause is the
    /// app having gone, and then this process is about to be killed anyway.
    func send(_ what: String, _ call: @escaping @Sendable (ForgeViewport) async throws -> Void,
              then: (@Sendable () -> Void)? = nil) {
        let viewport = viewport
        queue.async {
            do {
                try forgeBlocking { try await call(viewport) }
            } catch {
                log("\(what) failed: \(error)")
            }
            then?()
        }
    }

    /// Queues an unreliable call (fire-and-forget).
    func sendUnreliable(_ call: @escaping @Sendable (ForgeViewport) -> Void) {
        let viewport = viewport
        queue.async { call(viewport) }
    }

    /// Queues the calls and waits for them — for `Resize`, which promises the
    /// buffers are attached before it returns.
    func sendAndWait(_ what: String, _ call: @escaping @Sendable (ForgeViewport) async throws -> Void) throws {
        let viewport = viewport
        try queue.sync {
            try forgeBlocking { try await call(viewport) }
        }
    }
}
