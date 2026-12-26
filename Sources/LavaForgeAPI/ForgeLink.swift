import Foundation
import LavaForgeCore
import NPRPC

// What both ends of idl/forge.npidl need beyond the stubs: the conversions to
// LavaForgeCore's types, references as strings, and a way to make a call from
// a thread that is not async.

extension ForgeTransform {
    public init(_ transform: Transform) {
        self.init(
            px: transform.position.x, py: transform.position.y, pz: transform.position.z,
            rx: transform.rotation.x, ry: transform.rotation.y, rz: transform.rotation.z, rw: transform.rotation.w,
            sx: transform.scale.x, sy: transform.scale.y, sz: transform.scale.z
        )
    }
}

extension Transform {
    public init(_ t: ForgeTransform) {
        self.init(
            position: Vec3(t.px, t.py, t.pz),
            rotation: Quat(x: t.rx, y: t.ry, z: t.rz, w: t.rw).normalized,
            scale: Vec3(t.sx, t.sy, t.sz)
        )
    }
}

extension ForgeFluidParams {
    public init(_ p: FluidParams) {
        self.init(
            steps: p.steps, heaterPower: p.heaterPower, glassCooling: p.glassCooling,
            roomTemp: p.roomTemp, buoyancy: p.buoyancy, crossoverTemp: p.crossoverTemp,
            surfaceTension: p.surfaceTension, hotWaxDrag: p.hotWaxDrag,
            viscositySensitivity: p.viscositySensitivity, liquidDrag: p.liquidDrag,
            waxHeatDiffusion: p.waxHeatDiffusion, cohesion: p.cohesion
        )
    }
}

extension FluidParams {
    public init(_ p: ForgeFluidParams) {
        self.init(
            steps: p.steps, heaterPower: p.heaterPower, glassCooling: p.glassCooling,
            roomTemp: p.roomTemp, buoyancy: p.buoyancy, crossoverTemp: p.crossoverTemp,
            surfaceTension: p.surfaceTension, hotWaxDrag: p.hotWaxDrag,
            viscositySensitivity: p.viscositySensitivity, liquidDrag: p.liquidDrag,
            waxHeatDiffusion: p.waxHeatDiffusion, cohesion: p.cohesion
        )
    }
}

extension ForgeCameraConfig {
    public init(_ c: CameraConfig) {
        self.init(
            fovDegrees: c.fovDegrees, near: c.near, far: c.far,
            width: c.width, height: c.height, transparent: c.transparent
        )
    }
}

extension CameraConfig {
    public init(_ c: ForgeCameraConfig) {
        self.init(
            fovDegrees: c.fovDegrees, near: c.near, far: c.far,
            width: c.width, height: c.height, transparent: c.transparent
        )
    }
}

extension ForgeLightConfig {
    public init(_ l: LightConfig) {
        self.init(
            kind: l.kind.rawValue,
            r: l.color.x, g: l.color.y, b: l.color.z,
            intensity: l.intensity, range: l.range, radius: l.radius,
            innerAngleDegrees: l.innerAngleDegrees, outerAngleDegrees: l.outerAngleDegrees
        )
    }
}

extension LightConfig {
    public init(_ l: ForgeLightConfig) {
        self.init(
            kind: Kind(rawValue: l.kind) ?? .point,
            color: Vec3(l.r, l.g, l.b),
            intensity: l.intensity, range: l.range, radius: l.radius,
            innerAngleDegrees: l.innerAngleDegrees, outerAngleDegrees: l.outerAngleDegrees
        )
    }
}

extension ForgeScene {
    public init(_ summary: SceneSummary) {
        let c = summary.selectedColor
        self.init(
            nodes: summary.nodes.map {
                ForgeNode(id: $0.id, parent: $0.parent, name: $0.name, shape: $0.shape.rawValue, script: $0.script)
            },
            selected: summary.selected, paused: summary.paused,
            selectedTransform: ForgeTransform(summary.selectedTransform),
            selectedMaterial: ForgeMaterial(
                r: c.x, g: c.y, b: c.z, a: c.w,
                emissive: summary.selectedEmissive,
                metallic: summary.selectedMetallic,
                roughness: summary.selectedRoughness
            ),
            selectedFluid: ForgeFluidParams(summary.selectedFluid),
            selectedCamera: ForgeCameraConfig(summary.selectedCamera),
            selectedLight: ForgeLightConfig(summary.selectedLight),
            voxelSeed: summary.selectedVoxel.seed,
            voxelExtent: summary.selectedVoxel.extent,
            voxelDepth: summary.selectedVoxel.brickDepth,
            voxelHasSea: summary.selectedVoxel.seaLevel != nil,
            voxelSeaLevel: summary.selectedVoxel.seaLevel ?? 0,
            voxelGravity: summary.selectedVoxel.surfaceGravity,
            voxelSprings: summary.selectedVoxel.springs.map { ForgeSpring(x: $0.x, y: $0.y, z: $0.z, flow: $0.flow) },
            selectedSpring: summary.selectedSpring,
            selectedDensity: summary.selectedDensity,
            studioLight: summary.studioLight,
            rayTracing: summary.rayTracing, samples: summary.samples, waterAging: summary.waterAging, walking: summary.walking,
            selectedScriptParameters: summary.selectedScriptParameters,
            selectedScriptProblem: summary.selectedScriptProblem,
            scriptProblems: summary.scriptProblems,
            previewCamera: summary.previewCamera,
            gizmoMode: summary.gizmoMode.rawValue,
            selectedModel: summary.selectedModel.map { $0 == .lamp ? 2 : 1 } ?? 0,
            selectedClips: LampClip.json(summary.selectedClips),
            selectedBulbIntensity: summary.selectedBulbIntensity,
            sky: ForgeSky(enabled: summary.sky != nil, dayMinutes: summary.sky?.dayMinutes ?? 0,
                          tiltDegrees: summary.sky?.tiltDegrees ?? 0, speed: summary.sky?.speed ?? 0),
            undoLabel: summary.undoLabel,
            redoLabel: summary.redoLabel
        )
    }
}

extension SceneSummary {
    public init(_ scene: ForgeScene) {
        let m = scene.selectedMaterial
        self.init(
            nodes: scene.nodes.map {
                Entry(id: $0.id, parent: $0.parent, name: $0.name, shape: Shape(rawValue: $0.shape) ?? .group,
                      script: $0.script)
            },
            selected: scene.selected, paused: scene.paused,
            selectedTransform: Transform(scene.selectedTransform),
            selectedColor: Vec4(m.r, m.g, m.b, m.a),
            selectedEmissive: m.emissive,
            selectedMetallic: m.metallic,
            selectedRoughness: m.roughness,
            selectedFluid: FluidParams(scene.selectedFluid),
            selectedCamera: CameraConfig(scene.selectedCamera),
            selectedLight: LightConfig(scene.selectedLight),
            selectedVoxel: VoxelConfig(seed: scene.voxelSeed, extent: scene.voxelExtent,
                                       brickDepth: scene.voxelDepth,
                                       seaLevel: scene.voxelHasSea ? scene.voxelSeaLevel : nil,
                                       gravity: scene.voxelGravity,
                                       springs: scene.voxelSprings.map {
                                           WaterSpring(x: $0.x, y: $0.y, z: $0.z, flow: $0.flow)
                                       }),
            selectedDensity: scene.selectedDensity,
            selectedSpring: scene.selectedSpring,
            studioLight: scene.studioLight,
            rayTracing: scene.rayTracing, samples: scene.samples, waterAging: scene.waterAging, walking: scene.walking,
            selectedScriptParameters: scene.selectedScriptParameters,
            selectedScriptProblem: scene.selectedScriptProblem,
            scriptProblems: scene.scriptProblems,
            previewCamera: scene.previewCamera,
            gizmoMode: GizmoMode(rawValue: scene.gizmoMode) ?? .move,
            selectedModel: scene.selectedModel == 0 ? nil : scene.selectedModel == 2 ? .lamp : .fluid,
            selectedClips: LampClip.decode(scene.selectedClips),
            selectedBulbIntensity: scene.selectedBulbIntensity,
            sky: scene.sky.enabled ? SkySettings(dayMinutes: scene.sky.dayMinutes, tiltDegrees: scene.sky.tiltDegrees,
                                                 speed: scene.sky.speed) : nil,
            undoLabel: scene.undoLabel,
            redoLabel: scene.redoLabel
        )
    }
}

public enum ForgeReference {
    /// The string another process turns back into a proxy for `oid`.
    public static func string(for oid: detail.ObjectId) -> String? {
        NPRPCObject.fromObjectId(oid)?.toString()
    }

    /// A proxy for the object `reference` names, or nil if it does not name a
    /// `T` or no endpoint of it can be reached.
    ///
    /// `timeoutMs` replaces NPRPC's one-second default: `Present` waits for
    /// a GPU fence and the compositor's copy, and a cold first frame is
    /// slower than that.
    public static func connect<T: NPRPCObject>(_ reference: String, as type: T.Type, timeoutMs: UInt32) -> T? {
        guard let object = NPRPCObject.fromString(reference), object.selectEndpoint(),
              let proxy = narrow(object, to: type)
        else { return nil }
        proxy.timeout = timeoutMs
        return proxy
    }
}

public enum ForgeCallError: Error {
    case timedOut
}

/// Runs an async proxy call to completion from synchronous code. The same
/// thing as LavaClient's `blockingCall`, which the engine does not link; see
/// that one for why awaiting from a plain thread is not an option.
public func forgeBlocking<T>(
    timeout: TimeInterval = 5, _ body: @escaping @Sendable () async throws -> T
) throws -> T {
    let done = DispatchSemaphore(value: 0)
    nonisolated(unsafe) var outcome: Result<T, Error>?
    Task.detached {
        do { outcome = .success(try await body()) } catch { outcome = .failure(error) }
        done.signal()
    }
    guard done.wait(timeout: .now() + timeout) == .success else { throw ForgeCallError.timedOut }
    return try outcome!.get()
}

extension LampClip {
    /// Clips as `ForgeScene.selectedClips` and `SetLampClips` carry them:
    /// the scene file's JSON. Empty text for none.
    public static func json(_ clips: [LampClip]) -> String {
        guard !clips.isEmpty, let data = try? JSONEncoder().encode(clips) else { return "" }
        return String(decoding: data, as: UTF8.self)
    }

    /// The other way; text that does not decode is no clips.
    public static func decode(_ text: String) -> [LampClip] {
        guard !text.isEmpty else { return [] }
        return (try? JSONDecoder().decode([LampClip].self, from: Data(text.utf8))) ?? []
    }
}
