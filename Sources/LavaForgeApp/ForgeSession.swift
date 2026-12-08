import Foundation
import LavaForgeCore
import LavaUI
import Observation

/// What the window shows about the engine. Written on the main thread only,
/// by `EngineLink`'s callbacks.
@Observable
final class ForgeSession: @unchecked Sendable {
    var status: EngineLink.Status = .starting
    var scene = SceneSummary(nodes: [], selected: -1, paused: false)
    var notice: String?
    var framesPerSecond = 0

    @ObservationIgnored let link: EngineLink

    init(host: any GPUResourceHost) {
        link = EngineLink(host: host)
        link.onStatus = { [unowned self] in status = $0 }
        link.onScene = { [unowned self] in scene = $0 }
        link.onNotice = { [unowned self] in notice = $0 }
        link.onRate = { [unowned self] in framesPerSecond = $0 }
    }

    var isRunning: Bool {
        if case .running = status { return true }
        return false
    }

    func select(_ node: Int32) { link.send("Select") { try await $0.select(node: node) } }

    func togglePaused() {
        let paused = !scene.paused
        link.send("SetPaused") { try await $0.setPaused(paused: paused) }
    }

    func crashEngine() { link.send("Crash") { await $0.crash() } }

    func restartEngine() {
        notice = nil
        link.restart()
    }
}
