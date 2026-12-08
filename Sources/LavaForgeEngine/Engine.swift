import CLavaForgeRender
import Foundation
import LavaForgeAPI
import LavaForgeCore

let bufferCount: UInt32 = 3

final class Engine: @unchecked Sendable {
    let loop: EngineLoop

    var renderer: OpaquePointer?
    var scene: Scene
    /// The scene as it was made: what `ResetScene` returns to, and each
    /// script's `Node.authored`.
    let authored: Scene
    let scripts = ScriptHost()
    var camera = OrbitCamera()
    var selected: Int32 = -1
    var paused = false

    var generation: UInt32 = 0
    var width: UInt32 = 0
    var height: UInt32 = 0
    /// Buffers of the current set the app has given back.
    var free: Set<UInt32> = []
    var frameNumber: UInt64 = 0
    var time: Double = 0
    /// Something on screen would change: the scripts are running, or the
    /// camera or the selection moved. A still scene draws nothing.
    var dirty = true

    /// Set once `ForgeViewport` answers; nothing is drawn before.
    var outbox: Outbox?

    init(loop: EngineLoop) {
        self.loop = loop
        authored = DemoScene.make()
        scene = authored
    }

    // MARK: - What the app asks (ForgeEngine, on the loop thread)

    func start(renderNode node: String, modifiers: [UInt64]) throws -> String {
        if let renderer { return String(cString: lf_renderer_device_name(renderer)) }
        var error = [CChar](repeating: 0, count: 512)
        renderer = modifiers.withUnsafeBufferPointer { mods in
            lf_renderer_create(node, mods.baseAddress, mods.count, &error, error.count)
        }
        guard let renderer else {
            let reason = cText(error)
            log("no renderer: \(reason)")
            throw EngineFailure(message: "The engine could not start its renderer: \(reason)")
        }
        let name = String(cString: lf_renderer_device_name(renderer))
        log("rendering on \(name) (\(node))")
        sendScene()
        return name
    }

    func select(_ node: Int32) {
        selected = node
        dirty = true
        sendScene()
    }

    func pick(x: Float, y: Float) {
        let aspect = Float(width) / Float(max(height, 1))
        guard let ray = camera.ray(x: x, y: y, aspect: aspect) else { return }
        selected = scene.pick(ray) ?? -1
        dirty = true
        sendScene()
    }

    func orbit(dx: Float, dy: Float) {
        camera.orbit(dx: dx, dy: dy)
        dirty = true
    }

    func zoom(_ notches: Float) {
        camera.zoom(notches)
        dirty = true
    }

    func setPaused(_ value: Bool) {
        paused = value
        dirty = true
        sendScene()
    }

    func loadScripts(_ path: String) throws -> ForgeScripts {
        do {
            let report = try scripts.load(path, binding: scene)
            log("scripts v\(report.version): \(report.names.joined(separator: ", "))"
                + (report.problems.isEmpty ? "" : "; \(report.problems.count) problem(s)"))
            dirty = true
            return ForgeScripts(version: report.version, names: report.names, problems: report.problems)
        } catch {
            log("scripts not loaded: \(error)")
            throw EngineFailure(message: "Scripts not loaded: \(error)")
        }
    }

    func resetScene() {
        scene = authored
        time = 0
        scripts.bind(scene)
        dirty = true
    }

    func sendScene() {
        let scene = ForgeScene(SceneSummary(scene, selected: selected, paused: paused))
        outbox?.send("SceneChanged") { try await $0.sceneChanged(scene: scene) }
    }

    func resize(width w: UInt32, height h: UInt32) throws {
        guard let renderer, let outbox else {
            throw EngineFailure(message: "Resize before Start")
        }
        var infos = [LFBufferInfo](repeating: LFBufferInfo(), count: Int(bufferCount))
        var error = [CChar](repeating: 0, count: 512)
        guard lf_renderer_allocate(renderer, w, h, bufferCount, &infos, &error, error.count) == 0 else {
            throw EngineFailure(message: "Could not make \(w)×\(h) frames: \(cText(error))")
        }
        generation += 1
        width = w
        height = h
        free = Set(0..<bufferCount)
        lastDrawn = bufferCount - 1
        dirty = true
        // Attached before this returns, as the contract says — and through
        // the outbox, so after every frame of the old set already queued.
        let generation = generation
        let count = bufferCount
        defer { for info in infos { close(info.fd) } }
        for (slot, info) in infos.enumerated() {
            let layout = ForgeBufferLayout(
                width: info.width, height: info.height, fourcc: info.fourcc,
                modifier: info.modifier, planeOffset: info.offset, stride: info.stride
            )
            let fd = info.fd
            try outbox.sendAndWait("AttachBuffer") {
                try await $0.attachBuffer(
                    generation: generation, slot: UInt32(slot), count: count, dmabuf: fd, layout: layout
                )
            }
        }
    }

    func tick(delta: Double) {
        if !paused {
            time += delta
            scripts.run(&scene, authored: authored, time: time, delta: delta)
            dirty = true
        }
        guard dirty, let renderer, outbox != nil, let index = nextBuffer() else { return }
        draw(renderer, into: index)
        dirty = false
    }

    /// The buffer after the last one drawn, in turn — never simply the
    /// lowest free one. A buffer comes back as soon as the compositor has
    /// copied it, so "lowest free" is buffer 0 every frame, and the
    /// compositor's texture for buffer 0 is then always the one the window
    /// is still sampling: it replaces it with a new one instead of writing
    /// into it, and the id changes every frame. (That used to blank the
    /// viewport for a frame each time; the compositor now keeps the old
    /// texture while a draw list names it, but a new texture per frame is
    /// still an allocation per frame.) Taking turns leaves each texture two
    /// frames to go quiet, which is what LavaPlayer's three buffers do too.
    private var lastDrawn: UInt32 = bufferCount - 1

    private func nextBuffer() -> UInt32? {
        for step in 1...bufferCount {
            let candidate = (lastDrawn + step) % bufferCount
            if free.contains(candidate) { return candidate }
        }
        return nil
    }

    private func draw(_ renderer: OpaquePointer, into index: UInt32) {
        let aspect = Float(width) / Float(max(height, 1))
        let viewProj = camera.projection(aspect: aspect) * camera.view
        var cam = LFCamera()
        copy(viewProj.floats, into: &cam.view_proj)
        // The window's own dark, sRGB like every colour here.
        copy([0.11, 0.12, 0.14, 1], into: &cam.clear)

        var instances: [LFInstance] = []
        for (node, world) in zip(scene.nodes, scene.worldMatrices()) where node.shape == .cube {
            var instance = LFInstance()
            copy(world.floats, into: &instance.model)
            copy([node.color.x, node.color.y, node.color.z, node.color.w], into: &instance.color)
            instance.checker = node.checker
            instance.selected = node.id == selected ? 1 : 0
            instances.append(instance)
        }
        let fence = instances.withUnsafeBufferPointer {
            lf_renderer_draw(renderer, index, &cam, $0.baseAddress, UInt32($0.count))
        }
        guard fence != -2, let outbox else {
            log("a frame could not be drawn")
            return
        }
        frameNumber += 1
        lastDrawn = index
        free.remove(index)
        // The reply is the release: once it arrives, the buffer is ours again.
        let generation = generation
        let released: @Sendable () -> Void = { [loop] in
            loop.post { [self] in
                if generation == self.generation { free.insert(index) }
            }
        }
        if fence >= 0 {
            outbox.send("Present", { try await $0.present(generation: generation, slot: index, done: fence) },
                        then: { close(fence); released() })
        } else {
            outbox.send("PresentFinished", { try await $0.presentFinished(generation: generation, slot: index) },
                        then: released)
        }
    }
}

/// A NUL-terminated message a C call wrote into `buffer`.
func cText(_ buffer: [CChar]) -> String {
    String(decoding: buffer.prefix { $0 != 0 }.map { UInt8(bitPattern: $0) }, as: UTF8.self)
}

/// C arrays import as tuples; this fills one from an array of the same length.
func copy<T>(_ values: [Float], into tuple: inout T) {
    withUnsafeMutableBytes(of: &tuple) { raw in
        values.withUnsafeBytes { src in
            raw.copyMemory(from: UnsafeRawBufferPointer(rebasing: src.prefix(raw.count)))
        }
    }
}

