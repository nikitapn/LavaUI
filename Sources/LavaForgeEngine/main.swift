import CLavaForgeRender
import Foundation
import LavaForgeAPI
import LavaForgeCore
import NPRPC

/// LavaForge's engine: the scene, its scripts and the renderer, in a process
/// of its own with no window.
///
/// Started by LavaForge with `--viewport <reference>`: the app's
/// `ForgeViewport`, which frames and scene changes go to. The engine then
/// hosts its own `ForgeEngine`, says hello with its reference, and from there
/// on runs the app's calls between frames on its one thread. See
/// idl/forge.npidl for the contract, and why the app, not this, talks to the
/// compositor.
///
/// Dies with the app: the kernel is asked to signal it when the parent goes,
/// because NPRPC has no disconnect callback to say so.

func log(_ message: String) {
    FileHandle.standardError.write(Data("LavaForgeEngine: \(message)\n".utf8))
}

let arguments = CommandLine.arguments
let playMode = arguments.contains("--play")
guard let at = arguments.firstIndex(of: "--viewport"), at + 1 < arguments.count else {
    log("started without --viewport; LavaForge or BakedScene starts this, not a shell")
    exit(2)
}
let viewportReference = arguments[at + 1]

let parent = getppid()
guard lf_die_with_parent(parent, SIGTERM) == 1 else { exit(0) }

/// Headless player calls (`ScenePlayer`), run on the loop thread by the POA's executor.
final class PlayerServant: ScenePlayerServant, @unchecked Sendable {
    let player: PlayerEngine

    init(player: PlayerEngine) {
        self.player = player
        super.init()
    }

    override func start(
        renderNode: String, modifiers: [UInt64], scenePath: String,
        cameraName: String, width: UInt32, height: UInt32
    ) throws {
        try player.start(
            renderNode: renderNode, modifiers: modifiers, scenePath: scenePath,
            cameraName: cameraName, width: width, height: height
        )
    }

    override func resize(width: UInt32, height: UInt32) throws {
        try player.resize(width: width, height: height)
    }

    override func setFloat(name: String, value: Float) {
        player.setFloat(name: name, value: value)
    }

    override func setVec4(name: String, x: Float, y: Float, z: Float, w: Float) {
        player.setVec4(name: name, Vec4(x, y, z, w))
    }

    override func setBool(name: String, value: Bool) {
        player.setBool(name: name, value)
    }

    override func trigger(name: String) {
        player.trigger(name: name)
    }

    override func setPaused(paused: Bool) {
        player.setPaused(paused)
    }

    override func setMaxFps(fps: UInt32) {
        player.setMaxFps(fps)
    }

    override func pointer(x: Float, y: Float, kind: UInt8) {
        player.pointer(x: x, y: y, kind: kind)
    }
}

/// The app's calls, run on the loop thread by the POA's executor.
final class EngineServant: ForgeEngineServant, @unchecked Sendable {
    let engine: Engine

    init(engine: Engine) {
        self.engine = engine
        super.init()
    }

    override func start(renderNode: String, modifiers: [UInt64]) throws -> String {
        try engine.start(renderNode: renderNode, modifiers: modifiers)
    }

    override func setWaterAging(enabled: Bool) { engine.setWaterAging(enabled) }

    override func setBuildTool(active: Bool, mode: UInt8, partId: String,
                               snapCells: UInt8, rot: UInt8, portIndex: UInt8) {
        engine.setBuildTool(active: active, mode: mode, partId: partId,
                            snapCells: snapCells, rot: rot, portIndex: portIndex)
    }

    override func plcAction(action: String, controllerId: String, source: String) -> String {
        engine.plcAction(action: action, controllerId: controllerId, source: source)
    }

    override func hmiAction(action: String, panelId: String, payload: String) -> String {
        engine.hmiAction(action: action, panelId: panelId, payload: payload)
    }

    override func setRayTracing(enabled: Bool) throws {
        try engine.setRayTracing(enabled)
    }

    override func resize(width: UInt32, height: UInt32) throws {
        try engine.resize(width: width, height: height)
    }

    override func select(node: Int32) { engine.select(node) }
    override func pick(x: Float, y: Float) { engine.pick(x: x, y: y) }
    override func orbit(dx: Float, dy: Float) { engine.orbit(dx: dx, dy: dy) }
    override func pan(dx: Float, dy: Float) { engine.pan(dx: dx, dy: dy) }
    override func look(dx: Float, dy: Float) { engine.look(dx: dx, dy: dy) }
    override func setFlyKeys(mask: UInt16) { engine.setFlyKeys(mask) }
    override func setFlySpeed(speed: Float) { engine.setFlySpeed(speed) }
    override func setWalking(active: Bool) throws { try engine.setWalking(active) }
    override func setWalkPointer(held: Bool) { engine.setWalkPointer(held) }
    override func walkButton(button: UInt8, pressed: Bool) { engine.walkButton(button, pressed: pressed) }
    override func frameSelected() { engine.frameSelected() }
    override func focusPoint(x: Float, y: Float, z: Float, radius: Float) {
        engine.focusPoint(Vec3(x, y, z), radius: radius)
    }
    override func zoom(notches: Float) { engine.zoom(notches) }
    override func setGizmoMode(mode: UInt8) { engine.setGizmoMode(mode) }
    override func setTransform(node: Int32, transform: ForgeTransform) {
        engine.setTransform(node: node, Transform(transform))
    }
    override func setFluidParams(node: Int32, params: ForgeFluidParams) {
        engine.setFluidParams(node: node, FluidParams(params))
    }
    override func setBulbIntensity(node: Int32, intensity: Float) {
        engine.setBulbIntensity(node: node, intensity)
    }
    override func setVolumeModel(node: Int32, model: UInt8) {
        engine.setVolumeModel(node: node, model == 2 ? .lamp : .fluid)
    }
    override func setLampClips(node: Int32, clips: String) throws {
        engine.setLampClips(node: node, LampClip.decode(clips))
    }
    override func auditionClip(node: Int32, clip: String, time: Float, mode: UInt8) {
        engine.auditionClip(node: node, clip: clip, time: time, mode: mode)
    }
    override func setCameraConfig(node: Int32, config: ForgeCameraConfig) {
        engine.setCameraConfig(node: node, CameraConfig(config))
    }
    override func setLightConfig(node: Int32, config: ForgeLightConfig) {
        engine.setLightConfig(node: node, LightConfig(config))
    }
    override func setLoose(node: Int32, density: Float) { engine.setLoose(node: node, density: density) }
    override func setStudioLight(enabled: Bool) {
        engine.setStudioLight(enabled)
    }
    override func setDebugView(flags: UInt8) {
        engine.setDebugView(flags)
    }
    override func setPreviewCamera(node: Int32) throws {
        try engine.setPreviewCamera(node)
    }
    override func addNode(kind: UInt8, parent: Int32) -> Int32 {
        engine.addNode(kind: kind, parent: parent)
    }
    override func deleteNode(node: Int32) { engine.deleteNode(node) }
    override func duplicateNode(node: Int32) -> Int32 { engine.duplicateNode(node) }
    override func renameNode(node: Int32, name: String) { engine.renameNode(node, name: name) }
    override func setMaterial(node: Int32, material: ForgeMaterial) {
        engine.setMaterial(
            node, color: Vec4(material.r, material.g, material.b, material.a),
            emissive: material.emissive,
            metallic: material.metallic,
            roughness: material.roughness
        )
    }
    override func newScene() { engine.newScene() }
    override func saveScene(path: String) throws { try engine.saveScene(path) }
    override func loadScene(path: String) throws { try engine.loadScene(path) }
    override func hover(x: Float, y: Float) { engine.hover(x: x, y: y) }
    override func pointerDown(x: Float, y: Float) { engine.pointerDown(x: x, y: y) }
    override func pointerMove(x: Float, y: Float, dx: Float, dy: Float) {
        engine.pointerMove(x: x, y: y, dx: dx, dy: dy)
    }
    override func pointerUp(x: Float, y: Float, moved: Float) {
        engine.pointerUp(x: x, y: y, moved: moved)
    }
    override func setPaused(paused: Bool) { engine.setPaused(paused) }
    override func loadScripts(path: String) throws -> ForgeScripts { try engine.loadScripts(path) }
    override func undo() { engine.undo() }
    override func redo() { engine.redo() }
    override func resetScene() { engine.resetScene() }
    override func setScript(node: Int32, name: String, parameters: String) throws {
        try engine.setScript(node, name: name, parameters: parameters)
    }
    override func importModel(path: String) throws -> ForgeImport { try engine.importModel(path) }
    override func setEnvironment(path: String) throws { try engine.setEnvironment(path) }
    override func setSculptBrush(active: Bool, op: UInt8, shape: UInt8, radius: Float, material: UInt8, yaw: Float, pitch: Float, roll: Float, placement: UInt8, distance: Float, verticalOffset: Float) {
        engine.setSculptBrush(active: active, op: op, shape: shape, radius: radius, material: material, yaw: yaw, pitch: pitch, roll: roll, placement: placement, distance: distance, verticalOffset: verticalOffset)
    }
    override func loadSculptStamp(path: String, resolution: Int32) {
        engine.loadSculptStamp(path: path, resolution: resolution)
    }
    override func setSpringFlow(flow: Float) { engine.setSpringFlow(flow) }
    override func selectSpring(index: Int32) { engine.selectSpring(Int(index)) }
    override func focusSpring(index: Int32) { engine.focusSpring(Int(index)) }
    override func removeSpring(index: Int32) { engine.removeSpring(Int(index)) }
    override func sculptUndo(nodeId: Int32) { engine.sculptUndo(nodeID: nodeId) }
    override func setVoxelConfig(nodeId: Int32, seed: UInt32, extent: Float, brickDepth: Int32) {
        engine.setVoxelConfig(nodeID: nodeId, seed: seed, extent: extent, brickDepth: brickDepth)
    }
    override func setVoxelGravity(nodeId: Int32, gravity: Float) {
        engine.setVoxelGravity(nodeID: nodeId, gravity: gravity)
    }

    override func setVoxelSeaLevel(nodeId: Int32, enabled: Bool, seaLevel: Float) {
        engine.setVoxelSeaLevel(nodeID: nodeId, enabled: enabled, seaLevel: seaLevel)
    }
    override func setSky(sky: ForgeSky) throws {
        try engine.setSky(enabled: sky.enabled, dayMinutes: sky.dayMinutes, tiltDegrees: sky.tiltDegrees, speed: sky.speed)
    }
    override func setSkyHour(hour: Float) { engine.setSkyHour(hour) }
    override func setVoxelLod(nodeId: Int32, uniformLevel: Int32, adaptive: Bool, viewLod: Bool, pixelError: Float) {
        engine.setVoxelLod(nodeID: nodeId, uniformLevel: uniformLevel, adaptive: adaptive,
                           viewLod: viewLod, pixelError: pixelError)
    }
    override func setVoxelDebug(nodeId: Int32, showBricks: Bool, showOctree: Bool, showContours: Bool,
                                showWater: Bool) {
        engine.setVoxelDebug(nodeID: nodeId, showBricks: showBricks, showOctree: showOctree,
                             showContours: showContours, showWater: showWater)
    }
    override func setVoxelMesher(nodeId: Int32, useGpu: Bool, dualContour: Bool) {
        engine.setVoxelMesher(nodeID: nodeId, useGpu: useGpu, dualContour: dualContour)
    }

    override func crash() {
        log("crashing, as asked")
        abort()
    }
}

let loop = EngineLoop()

if playMode {
    let player = PlayerEngine(loop: loop)
    let rpc: Rpc
    let ownReference: String
    do {
        rpc = try RpcBuilder().setLogLevel(.warn).build()
        try rpc.startThreadPool(2)
        let poa = try rpc.createPoa(maxObjects: 1, dispatch: .loop(loop))
        let oid = try poa.activateObject(PlayerServant(player: player), flags: .shm)
        guard let reference = ForgeReference.string(for: oid) else {
            log("no reference for the scene player object")
            exit(1)
        }
        ownReference = reference
    } catch {
        log("NPRPC would not start: \(error)")
        exit(1)
    }

    guard let viewport = ForgeReference.connect(viewportReference, as: ScenePlayerViewport.self, timeoutMs: 5000) else {
        log("cannot reach the host's ScenePlayerViewport")
        exit(1)
    }
    let outbox = PlayerOutbox(viewport: viewport)
    player.outbox = outbox
    outbox.send("Hello") { try await $0.hello(player: ownReference) }

    var last = Date().timeIntervalSince1970
    var nextFrame = last + (1.0 / Double(max(player.maxFps, 1)))
    var wasPaused = false
    while getppid() == parent {
        let interval = 1.0 / Double(max(player.maxFps, 1))
        let now = Date().timeIntervalSince1970
        let waitMs: Int32 = player.paused
            ? 1000
            : max(0, Int32(((nextFrame - now) * 1000).rounded(.up)))
        loop.wait(timeoutMs: waitMs)
        let after = Date().timeIntervalSince1970
        if player.paused {
            wasPaused = true
            last = after
            nextFrame = after + interval
            continue
        }
        if wasPaused {
            wasPaused = false
            // Resume immediately from the paused state with a normal frame step
            // instead of a jump from however long poll() waited.
            last = after - interval
            nextFrame = after
        }
        if after >= nextFrame {
            player.tick(delta: min(after - last, 0.1))
            last = after
            nextFrame += interval
            if nextFrame < after { nextFrame = after + interval }
        }
    }
    _ = rpc
    exit(0)
}

let engine = Engine(loop: loop)

let rpc: Rpc
let ownReference: String
do {
    rpc = try RpcBuilder().setLogLevel(.warn).build()
    try rpc.startThreadPool(2)
    let poa = try rpc.createPoa(maxObjects: 1, dispatch: .loop(loop))
    let oid = try poa.activateObject(EngineServant(engine: engine), flags: .shm)
    guard let reference = ForgeReference.string(for: oid) else {
        log("no reference for the engine object")
        exit(1)
    }
    ownReference = reference
} catch {
    log("NPRPC would not start: \(error)")
    exit(1)
}

guard let viewport = ForgeReference.connect(viewportReference, as: ForgeViewport.self, timeoutMs: 5000) else {
    log("cannot reach the app's viewport")
    exit(1)
}
let outbox = Outbox(viewport: viewport)
engine.outbox = outbox
outbox.send("Hello") { try await $0.hello(engine: ownReference) }

// LAVA_FORGE_FPS draws at another rate, to see that nothing goes by it.
let frameInterval = 1.0 / min(max(ProcessInfo.processInfo.environment["LAVA_FORGE_FPS"].flatMap(Double.init) ?? 60, 5), 500)
var last = Date().timeIntervalSince1970
var nextFrame = last + frameInterval

while getppid() == parent {
    let now = Date().timeIntervalSince1970
    // Posted calls run inside `wait`, before the frame: a release that came
    // with them is a buffer this frame can use.
    loop.wait(timeoutMs: max(0, Int32(((nextFrame - now) * 1000).rounded(.up))))
    let after = Date().timeIntervalSince1970
    if after >= nextFrame {
        engine.tick(delta: min(after - last, 0.1))
        last = after
        nextFrame += frameInterval
        // Behind by more than a frame (a stall, a debugger): start over
        // rather than run the missed frames back to back.
        if nextFrame < after { nextFrame = after + frameInterval }
    }
}
