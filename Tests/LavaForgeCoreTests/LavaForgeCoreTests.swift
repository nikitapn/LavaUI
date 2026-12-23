import XCTest

@testable import LavaForgeCore

final class ForgeMathTests: XCTestCase {
    private func assertClose(_ a: Vec3, _ b: Vec3, accuracy: Float = 1e-4, file: StaticString = #filePath, line: UInt = #line) {
        XCTAssertEqual(a.x, b.x, accuracy: accuracy, file: file, line: line)
        XCTAssertEqual(a.y, b.y, accuracy: accuracy, file: file, line: line)
        XCTAssertEqual(a.z, b.z, accuracy: accuracy, file: file, line: line)
    }

    func testPlanetCameraKeepsSmallStepsAndRebasesScaledChunk() throws {
        var camera = OrbitCamera(target: Vec3(6_000_000, 0, 0), yaw: 0, pitch: 0, distance: 30_000)
        for _ in 0..<10 {
            camera.fly(forward: 0, right: 1, up: 0, speed: 1, delta: 0.01)
        }
        XCTAssertEqual(camera.preciseEye.x, 6_000_000.1, accuracy: 1e-7)
        let world = Mat4.translation(Vec3(6_000_000, 0, 0)) * Mat4.scale(Vec3(2, 1, 3))
        let model = world.relative(to: camera.preciseEye, localOrigin: Vec3(0.0625, 0, 9999))
        assertClose(model.transformPoint(.zero), Vec3(0.025, 0, -3))
        let clip = camera.projection(aspect: 1, far: 262_144) * camera.relativeView
        let z = clip.transformPoint(Vec3(0, 0, -30_000)).z
        XCTAssertTrue(z > 0 && z < 1)
        let eye = camera.preciseEye
        camera.look(dx: 160, dy: 40)
        for axis in 0..<3 { XCTAssertEqual(camera.preciseEye[axis], eye[axis], accuracy: 1e-8) }
        let ray = try XCTUnwrap(camera.ray(x: 0.5, y: 0.5, aspect: 1))
        assertClose(ray.direction, camera.forward)
    }

    func testPlanetPresetAndCameraRoundTrip() throws {
        var scene = Scene()
        let node = scene.add("Planet", voxel: .planet)
        var camera = OrbitCamera(distance: 30_000)
        camera.look(dx: 25, dy: 500)
        camera.fly(keys: .rollRight, speed: 1, delta: 0.6)
        camera.preciseTarget = SIMD3(10_001.0000123, -0.1, 0)
        let doc = SceneDocument(scene: scene, meshes: MeshLibrary(), camera: camera, baseDirectory: "/proj")
        let decoded = try SceneDocument.decodeJSON(doc.encodeJSON())
        let loaded = try decoded.buildScene { _ in nil }
        XCTAssertEqual(decoded.camera?.orbitCamera, camera)
        XCTAssertEqual(loaded[node]?.voxel, .planet)
        let summary = SceneSummary(loaded, selected: node, paused: false)
        XCTAssertTrue(summary.selectedVoxel.isPlanet)
        XCTAssertEqual(summary.selectedVoxel.brickDepth, 13)
        XCTAssertEqual(summary.selectedVoxel.extent, 16_384)
    }

    func testProceduralPlanetSceneAndSaveAs() throws {
        let example = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
            .deletingLastPathComponent().deletingLastPathComponent()
            .appendingPathComponent("Examples/ForgeProcedural")
        let doc = try SceneDocument.decodeJSON(Data(contentsOf: example.appendingPathComponent("scene.json")))
        var scene = try doc.buildScene { _ in nil }
        let config = try XCTUnwrap(scene[1]?.voxel)
        XCTAssertTrue(config.isPlanet)
        XCTAssertEqual(config.procedural, "Planet.procedural")
        XCTAssertNil(config.file)
        let path = example.appendingPathComponent("Planet.procedural").path
        scene.update(1) { $0.voxel?.procedural = path }
        for directory in [example.path, "/other/project"] {
            let saved = SceneDocument(scene: scene, meshes: MeshLibrary(), baseDirectory: directory)
            let restored = try SceneDocument.decodeJSON(saved.encodeJSON())
            XCTAssertEqual(restored.nodes.first?.voxel?.procedural,
                           directory == example.path ? "Planet.procedural" : path)
        }
    }

    func testRecipeAcceptsEditsButRejectsConflictingSeeds() throws {
        func decode(_ extra: String) throws -> VoxelConfig {
            try JSONDecoder().decode(VoxelConfig.self, from: Data("""
                {"procedural":"Planet.procedural","extent":16384,"brickDepth":13,\(extra)}
                """.utf8))
        }
        // The engine checks the edits' source binding when it loads the scene.
        let edited = try decode(#""file":"edits.cms""#)
        XCTAssertEqual(edited.file, "edits.cms")
        XCTAssertTrue(edited.hasExternalSource)
        XCTAssertThrowsError(try decode(#""seed":2"#))
    }

    func testWaterCheckpointRequiresBothFilesAndCommitOffset() throws {
        func decode(_ fields: String) throws -> VoxelConfig {
            try JSONDecoder().decode(VoxelConfig.self, from: Data("""
                {"planet":"Dam.planet","extent":2048,"brickDepth":10,\(fields)}
                """.utf8))
        }
        let cfg = try decode(#""file":"a.cms","waterFile":"a.water","waterEnd":1234"#)
        XCTAssertEqual(try JSONDecoder().decode(VoxelConfig.self, from: JSONEncoder().encode(cfg)), cfg)
        XCTAssertThrowsError(try decode(#""file":"a.cms","waterFile":"a.water""#))
        XCTAssertThrowsError(try decode(#""waterFile":"a.water","waterEnd":1234"#))
        XCTAssertThrowsError(try decode(#""file":"a.cms","waterFile":"a.water","waterEnd":0"#))
    }

    func testSeaLevelIsSavedButNeverRegeneratesTheVolume() throws {
        let config = try JSONDecoder().decode(VoxelConfig.self, from: Data("""
            {"procedural":"Planet.procedural","extent":16384,"brickDepth":13,"seaLevel":-12.5}
            """.utf8))
        XCTAssertEqual(config.seaLevel, -12.5)
        let restored = try JSONDecoder().decode(VoxelConfig.self, from: JSONEncoder().encode(config))
        XCTAssertEqual(restored, config)

        var dry = config
        dry.seaLevel = nil
        XCTAssertNotEqual(dry, config)
        XCTAssertTrue(dry.sameVolume(as: config), "drawing only: the volume stays")
        var deeper = config
        deeper.extent = 8192
        XCTAssertFalse(deeper.sameVolume(as: config))

        var scene = Scene()
        let id = scene.add("Planet", voxel: config)
        let saved = SceneDocument(scene: scene, meshes: MeshLibrary(), baseDirectory: "/project")
        let node = try XCTUnwrap(SceneDocument.decodeJSON(saved.encodeJSON()).nodes.first { $0.id == id })
        XCTAssertEqual(node.voxel?.seaLevel, -12.5)
    }

    func testAMoonIsAPlanetAndIsSaved() throws {
        let moon = VoxelConfig.moon
        XCTAssertTrue(moon.isPlanet && moon.isMoon)
        XCTAssertFalse(VoxelConfig.planet.isMoon)
        XCTAssertEqual(moon.seedRadius, 1562.5)
        XCTAssertEqual(VoxelConfig.planet.seedRadius, 10_000)
        XCTAssertEqual(try JSONDecoder().decode(VoxelConfig.self, from: JSONEncoder().encode(moon)), moon)
    }

    func testAPlanetsGravityIsSavedAndLeavesTheGroundAlone() throws {
        let earth = VoxelConfig.planet
        XCTAssertEqual(earth.surfaceGravity, 9.81)
        XCTAssertFalse(String(decoding: try JSONEncoder().encode(earth), as: UTF8.self).contains("gravity"), "saved as before")
        var moon = earth
        moon.gravity = 1.62
        XCTAssertTrue(moon.sameVolume(as: earth))
        let back = try JSONDecoder().decode(VoxelConfig.self, from: JSONEncoder().encode(moon))
        XCTAssertEqual(back, moon)
        XCTAssertEqual(back.surfaceGravity, 1.62)
        for bad in ["0", "-3", "1e9"] {
            let text = #"{"seed":9,"extent":16384,"brickDepth":13,"gravity":\#(bad)}"#
            XCTAssertThrowsError(try JSONDecoder().decode(VoxelConfig.self, from: Data(text.utf8)))
        }
    }

    func testSpringsAreSavedButNeverRegenerateTheVolume() throws {
        let dry = VoxelConfig.planet
        let text = String(decoding: try JSONEncoder().encode(dry), as: UTF8.self)
        XCTAssertFalse(text.contains("springs"), "a scene without springs is saved as before")
        XCTAssertEqual(try JSONDecoder().decode(VoxelConfig.self, from: Data(text.utf8)), dry)

        var wet = dry
        wet.springs = [WaterSpring(x: 1, y: 10_000, z: -3, flow: 7.5), WaterSpring(x: 0, y: 0, z: 0, flow: 1e9)]
        XCTAssertEqual(wet.springs[1].flow, WaterSpring.flowRange.upperBound)
        XCTAssertTrue(wet.sameVolume(as: dry))
        XCTAssertNotEqual(wet, dry)
        XCTAssertEqual(try JSONDecoder().decode(VoxelConfig.self, from: JSONEncoder().encode(wet)), wet)
        wet.springs = []
        XCTAssertEqual(wet, dry, "removing the last one leaves no trace")
    }

    func testPlanetAssetWithAndWithoutRecipe() throws {
        let example = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
            .deletingLastPathComponent().deletingLastPathComponent()
            .appendingPathComponent("Examples/ForgeTerrain")
        let doc = try SceneDocument.decodeJSON(Data(contentsOf: example.appendingPathComponent("scene.json")))
        var scene = try doc.buildScene { _ in nil }
        let config = try XCTUnwrap(scene[1]?.voxel)
        XCTAssertEqual(config.planetFile, "Synthetic.planet")
        XCTAssertEqual(config.procedural, "../ForgeProcedural/Caves.procedural")
        XCTAssertTrue(config.isPlanet)
        let absolute = example.appendingPathComponent("Synthetic.planet").path
        scene.update(1) {
            $0.voxel?.planetFile = absolute
            $0.voxel?.procedural = nil
        }
        let saved = SceneDocument(scene: scene, meshes: MeshLibrary(), baseDirectory: example.path)
        let restored = try SceneDocument.decodeJSON(saved.encodeJSON())
        let terrain = try XCTUnwrap(restored.nodes.first?.voxel)
        XCTAssertEqual(terrain.planetFile, "Synthetic.planet")
        XCTAssertNil(terrain.procedural)
        XCTAssertTrue(terrain.hasExternalSource)
        XCTAssertTrue(terrain.isPlanet)
    }

    func testLegacyCameraKeepsItsView() throws {
        let json = #"{"target":[2,3,4],"yaw":0.56,"pitch":0.26,"distance":30}"#
        let camera = try JSONDecoder().decode(SceneDocument.CameraRecord.self, from: Data(json.utf8)).orbitCamera
        let back = Vec3(sinf(0.56) * cosf(0.26), sinf(0.26), cosf(0.56) * cosf(0.26))
        assertClose(camera.eye, Vec3(2, 3, 4) + 30 * back)
        assertClose(camera.right, Vec3(cosf(0.56), 0, -sinf(0.56)))
        assertClose(camera.view.transformPoint(camera.target), Vec3(0, 0, -30))
    }

    func testLookAndOrbitThroughPolesKeepTheirPivots() {
        var camera = OrbitCamera(yaw: 0, pitch: 0)
        let eye = camera.eye
        camera.look(dx: 0, dy: .pi / 2 / 0.0055)
        assertClose(camera.forward, Vec3(0, 1, 0))
        assertClose(camera.up, Vec3(0, 0, 1))
        camera.look(dx: 0, dy: .pi / 2 / 0.0055)
        assertClose(camera.forward, Vec3(0, 0, 1))
        assertClose(camera.up, Vec3(0, -1, 0))
        assertClose(camera.eye, eye)

        let target = camera.preciseTarget
        camera.orbit(dx: 0, dy: -.pi / 2 / 0.008)
        assertClose(camera.forward, Vec3(0, -1, 0))
        camera.orbit(dx: 0, dy: -.pi / 2 / 0.008)
        assertClose(camera.forward, Vec3(0, 0, -1))
        assertClose(camera.up, Vec3(0, 1, 0))
        XCTAssertEqual(camera.preciseTarget, target)
    }

    func testCameraAngleEditsPreserveUnspecifiedAxes() {
        var camera = OrbitCamera(yaw: 0.3, pitch: 0.2)
        camera.roll = .pi / 2
        camera.setAngles(yaw: -0.5, pitch: 0.8)
        XCTAssertEqual(camera.roll, .pi / 2, accuracy: 1e-5)
        XCTAssertEqual(camera.yaw, -0.5, accuracy: 1e-5)
        XCTAssertEqual(camera.pitch, 0.8, accuracy: 1e-5)
        let before = camera
        camera.setAngles()
        XCTAssertEqual(camera, before)
    }

    func testBankedFlightUsesLocalAxesAndKeepsPickingAligned() throws {
        var camera = OrbitCamera(yaw: 0, pitch: 0)
        let eye = camera.eye
        camera.fly(keys: [.rollLeft, .boost], speed: 500, delta: 1)
        assertClose(camera.eye, eye)
        assertClose(camera.forward, Vec3(0, 0, -1))
        assertClose(camera.right, Vec3(0, 1, 0))
        assertClose(camera.up, Vec3(-1, 0, 0))
        camera.fly(keys: [.up, .forward, .boost], speed: 5, delta: 0.5)
        assertClose(camera.eye - eye, Vec3(-1, 0, -1).normalized * 7)
        let after = camera
        camera.fly(keys: [.up, .down, .rollLeft, .rollRight], speed: 5, delta: 1)
        XCTAssertEqual(camera, after)

        camera.look(dx: .pi / 2 / 0.0055, dy: 0)
        assertClose(camera.forward, Vec3(0, 1, 0))
        let ray = try XCTUnwrap(camera.ray(x: 0.8, y: 0.15, aspect: 1.6))
        let clip = camera.projection(aspect: 1.6) * camera.view
        let point = clip.transformPoint(ray.origin + ray.direction * 5)
        XCTAssertEqual(point.x, 0.6, accuracy: 1e-4)
        XCTAssertEqual(point.y, -0.7, accuracy: 1e-4)
    }

    func testFollowKeepsTheHorizonLevelForAnyUp() {
        // On the side of a planet: up is not the Y axis.
        let up = Vec3(0, 0.6, 0.8), along = Vec3(1, 0, 0)
        let head = SIMD3<Double>(0, 6000.25, 8000.5)
        var camera = OrbitCamera()
        let forward = (along * cosf(-0.4) + up * sinf(-0.4)).normalized
        camera.follow(head, forward: forward, up: up, distance: 4)
        assertClose(camera.forward, forward)
        XCTAssertEqual(camera.right.dot(up), 0, accuracy: 1e-5)
        XCTAssertGreaterThan(camera.up.dot(up), 0.9)
        assertClose(Vec3(camera.preciseEye - head), forward * -4)
    }

    func testInverseUndoesATransform() throws {
        let m = Transform(position: Vec3(1, 2, 3), rotation: .eulerZXY(Vec3(0.3, 1.1, -0.4)), scale: Vec3(2, 2, 2)).matrix
        let inverse = try XCTUnwrap(m.inverse)
        let p = Vec3(0.5, -0.25, 4)
        assertClose(inverse.transformPoint(m.transformPoint(p)), p)
    }

    func testSingularMatrixHasNoInverse() {
        XCTAssertNil(Mat4.scale(Vec3(1, 0, 1)).inverse)
    }

    func testPerspectiveMapsNearAndFarToVulkanDepth() {
        let p = Mat4.perspective(fovY: 1, aspect: 1, near: 0.5, far: 10)
        XCTAssertEqual(p.transformPoint(Vec3(0, 0, -0.5)).z, 0, accuracy: 1e-5)
        XCTAssertEqual(p.transformPoint(Vec3(0, 0, -10)).z, 1, accuracy: 1e-5)
        // Up in the world is up on screen: negative NDC y in Vulkan.
        XCTAssertLessThan(p.transformPoint(Vec3(0, 1, -2)).y, 0)
    }

    func testLookAtPutsTheTargetAheadOfTheCamera() {
        let view = Mat4.lookAt(eye: Vec3(0, 0, 5), target: .zero, up: Vec3(0, 1, 0))
        assertClose(view.transformPoint(.zero), Vec3(0, 0, -5))
    }

    func testRayHitsUnitCube() {
        XCTAssertEqual(Ray(origin: Vec3(0, 0, 5), direction: Vec3(0, 0, -1)).hitUnitCube() ?? -1, 4.5, accuracy: 1e-5)
        XCTAssertNil(Ray(origin: Vec3(2, 0, 5), direction: Vec3(0, 0, -1)).hitUnitCube())
        XCTAssertNil(Ray(origin: Vec3(0, 0, 5), direction: Vec3(0, 0, 1)).hitUnitCube())
        XCTAssertEqual(Ray(origin: .zero, direction: Vec3(1, 0, 0)).hitUnitCube(), 0)
    }
}

final class ForgeSceneTests: XCTestCase {
    /// Mesh 0 is the unit cube, as in the engine.
    private let cubeBounds: (Int32) -> Box? = { $0 == 0 ? MeshData.cube.bounds : nil }

    func testChildrenInheritTheirParentsTransform() {
        var scene = Scene()
        let parent = scene.add("Parent", transform: Transform(position: Vec3(10, 0, 0)))
        scene.add("Child", parent: parent, transform: Transform(position: Vec3(0, 1, 0)))
        let world = scene.worldMatrices()
        XCTAssertEqual(world[1].transformPoint(.zero), Vec3(10, 1, 0))
    }

    func testPickFindsTheNearestCube() {
        var scene = Scene()
        let far = scene.add("Far", transform: Transform(position: Vec3(0, 0, -5)), mesh: 0)
        let near = scene.add("Near", transform: Transform(position: Vec3(0, 0, 0)), mesh: 0)
        _ = far
        let ray = Ray(origin: Vec3(0, 0, 10), direction: Vec3(0, 0, -1))
        XCTAssertEqual(scene.pick(ray, bounds: cubeBounds), near)
    }

    func testPickRespectsScaleAndRotation() {
        var scene = Scene()
        let wide = scene.add("Wide", transform: Transform(scale: Vec3(6, 1, 1)), mesh: 0)
        let ray = Ray(origin: Vec3(2.5, 0, 10), direction: Vec3(0, 0, -1))
        XCTAssertEqual(scene.pick(ray, bounds: cubeBounds), wide)
        scene.update(wide) { $0.transform.rotation = .axisAngle(Vec3(0, 1, 0), .pi / 2) }
        XCTAssertNil(scene.pick(ray, bounds: cubeBounds))
    }

    func testGroupsAreNotPickable() {
        var scene = Scene()
        scene.add("Group")
        XCTAssertNil(scene.pick(Ray(origin: Vec3(0, 0, 10), direction: Vec3(0, 0, -1)), bounds: cubeBounds))
    }

    func testCameraRayThroughTheCentreHitsTheTarget() throws {
        let camera = OrbitCamera(target: Vec3(1, 0, 0), yaw: 0.4, pitch: 0.3, distance: 6)
        let ray = try XCTUnwrap(camera.ray(x: 0.5, y: 0.5, aspect: 1.6))
        let toTarget = (camera.target - ray.origin).normalized
        XCTAssertEqual(ray.direction.dot(toTarget), 1, accuracy: 1e-4)
    }

    func testCameraRayTopOfViewportPointsUp() throws {
        let camera = OrbitCamera(pitch: 0)
        let ray = try XCTUnwrap(camera.ray(x: 0.5, y: 0.1, aspect: 1))
        XCTAssertGreaterThan(ray.direction.y, 0)
    }

    func testTheSummaryNamesEachNodesScript() {
        var scene = Scene()
        let group = scene.add("Orbit", script: ScriptBinding("Spin", "speed = 2"))
        scene.add("Still", parent: group, mesh: 0)
        let summary = SceneSummary(scene, selected: -1, paused: false)
        XCTAssertEqual(summary.nodes.map(\.script), ["Spin", ""])
        XCTAssertEqual(scene[group]?.script, ScriptBinding("Spin", "speed = 2"))
    }

    func testSummaryDepths() {
        var scene = Scene()
        let a = scene.add("A")
        let b = scene.add("B", parent: a)
        scene.add("C", parent: b)
        scene.add("D")
        XCTAssertEqual(SceneSummary(scene, selected: -1, paused: false).depths(), [0, 1, 2, 0])
    }
}

final class BufferSetsTests: XCTestCase {
    func testOneResizeAtATime() {
        var sets = BufferSets()
        XCTAssertNotNil(sets.request(width: 100, height: 100))
        XCTAssertNil(sets.request(width: 120, height: 100), "one in flight already")
        sets.arrived(.init(generation: 1, handles: [1, 2, 3], width: 100, height: 100))
        XCTAssertNil(sets.request(width: 100, height: 100), "already this size")
        XCTAssertNotNil(sets.request(width: 120, height: 100))
    }

    func testOldSetStaysUntilANewerFrameIsOnScreen() {
        var sets = BufferSets()
        _ = sets.request(width: 100, height: 100)
        sets.arrived(.init(generation: 1, handles: [1, 2, 3], width: 100, height: 100))
        _ = sets.request(width: 200, height: 100)
        sets.arrived(.init(generation: 2, handles: [4, 5, 6], width: 200, height: 100))

        XCTAssertNil(sets.request(width: 300, height: 100), "the old set is still attached")
        XCTAssertEqual(sets.presented(generation: 1), [], "a frame of the old set frees nothing")
        XCTAssertEqual(sets.presented(generation: 2), [1, 2, 3])
        XCTAssertNotNil(sets.request(width: 300, height: 100))
    }

    func testHandlesOnlyForTheCurrentSet() {
        var sets = BufferSets()
        sets.arrived(.init(generation: 1, handles: [1, 2, 3], width: 10, height: 10))
        sets.arrived(.init(generation: 2, handles: [4, 5, 6], width: 20, height: 10))
        XCTAssertEqual(sets.handle(generation: 2, index: 1), 5)
        XCTAssertNil(sets.handle(generation: 1, index: 1))
        XCTAssertNil(sets.handle(generation: 2, index: 3))
    }

    func testResetGivesBackEverything() {
        var sets = BufferSets()
        sets.arrived(.init(generation: 1, handles: [1, 2, 3], width: 10, height: 10))
        sets.arrived(.init(generation: 2, handles: [4, 5, 6], width: 20, height: 10))
        XCTAssertEqual(Set(sets.reset()), [1, 2, 3, 4, 5, 6])
        XCTAssertNil(sets.current)
        XCTAssertNotNil(sets.request(width: 20, height: 10))
    }

    func testAFailedRequestCanBeAskedAgain() {
        var sets = BufferSets()
        XCTAssertNotNil(sets.request(width: 10, height: 10))
        sets.requestFailed()
        XCTAssertNotNil(sets.request(width: 10, height: 10))
    }
}

final class ForgeMeshTests: XCTestCase {
    func testTheCubeIsWholeAndFacesOutward() throws {
        let cube = MeshData.cube
        XCTAssertTrue(cube.isValid)
        XCTAssertEqual(cube.indices.count, 36)
        XCTAssertEqual(cube.bounds, Box(min: Vec3(repeating: -0.5), max: Vec3(repeating: 0.5)))
        // Every triangle counter-clockwise from outside: its winding normal
        // agrees with the vertex normals.
        for t in stride(from: 0, to: cube.indices.count, by: 3) {
            let a = Int(cube.indices[t]), b = Int(cube.indices[t + 1]), c = Int(cube.indices[t + 2])
            let face = (cube.positions[b] - cube.positions[a]).cross(cube.positions[c] - cube.positions[a])
            XCTAssertGreaterThan(face.dot(cube.normals[a]), 0)
        }
    }

    func testARayHitsABoxAnywhere() {
        let box = Box(min: Vec3(1, 1, 1), max: Vec3(2, 3, 2))
        XCTAssertEqual(Ray(origin: Vec3(1.5, 2, 10), direction: Vec3(0, 0, -1)).hit(box), 8)
        XCTAssertNil(Ray(origin: Vec3(0, 0, 10), direction: Vec3(0, 0, -1)).hit(box))
    }

    func testDecomposingATransformGivesItBack() {
        let original = Transform(
            position: Vec3(1, -2, 3), rotation: .eulerZXY(Vec3(0.3, -1.1, 0.7)), scale: Vec3(2, 0.5, 1.5)
        )
        let back = original.matrix.decomposed
        assertClose(back.matrix, original.matrix)
        XCTAssertEqual(back.scale.x, 2, accuracy: 1e-5)
    }

    func testAQuaternionBecomesTheSameRotation() {
        // 90° about y: x goes to −z.
        let half = Float.pi / 4
        let q = Quat(x: 0, y: sinf(half), z: 0, w: cosf(half))
        let transform = Transform(rotation: q)
        let x = transform.matrix.transformDirection(Vec3(1, 0, 0))
        XCTAssertEqual(x.z, -1, accuracy: 1e-5)
        XCTAssertEqual(x.x, 0, accuracy: 1e-5)
    }

    private func assertClose(_ a: Mat4, _ b: Mat4, file: StaticString = #filePath, line: UInt = #line) {
        for (x, y) in zip(a.floats, b.floats) { XCTAssertEqual(x, y, accuracy: 1e-4, file: file, line: line) }
    }
}

final class GLTFTests: XCTestCase {
    /// A GLB with one buffer: whatever `binary` holds, padded.
    private func glb(_ json: [String: Any], _ binary: Data) throws -> Data {
        var text = try JSONSerialization.data(withJSONObject: json)
        while text.count % 4 != 0 { text.append(0x20) }
        var bin = binary
        while bin.count % 4 != 0 { bin.append(0) }
        var out = Data()
        func u32(_ v: UInt32) { withUnsafeBytes(of: v.littleEndian) { out.append(contentsOf: $0) } }
        u32(0x4654_6C67); u32(2); u32(UInt32(12 + 8 + text.count + 8 + bin.count))
        u32(UInt32(text.count)); u32(0x4E4F_534A); out.append(text)
        u32(UInt32(bin.count)); u32(0x004E_4942); out.append(bin)
        return out
    }

    private func bytes<T>(_ values: [T]) -> Data { values.withUnsafeBytes { Data($0) } }

    /// A triangle (positions, u16 indices), no normals, in a mesh with a red
    /// material; under a parent with a matrix that has a script in extras.
    private func triangleModel() throws -> Data {
        let positions = bytes([Float(0), 0, 0, 1, 0, 0, 0, 1, 0])  // 36 bytes
        let indices = bytes([UInt16(0), 1, 2])  // 6 bytes
        let json: [String: Any] = [
            "asset": ["version": "2.0"],
            "scene": 0,
            "scenes": [["nodes": [0]]],
            "nodes": [
                ["name": "Holder", "children": [1],
                 "matrix": [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 5, 0, 0, 1],
                 "extras": ["script": "Spin", "parameters": "speed = 2"]],
                ["name": "Tri", "mesh": 0, "translation": [0, 1, 0], "scale": [2, 2, 2]],
            ],
            "meshes": [["name": "Triangle", "primitives": [["attributes": ["POSITION": 0], "indices": 1, "material": 0]]]],
            "materials": [["pbrMetallicRoughness": ["baseColorFactor": [1, 0, 0.5, 1]]]],
            "accessors": [
                ["bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3"],
                ["bufferView": 1, "componentType": 5123, "count": 3, "type": "SCALAR"],
            ],
            "bufferViews": [
                ["buffer": 0, "byteOffset": 0, "byteLength": 36],
                ["buffer": 0, "byteOffset": 36, "byteLength": 6],
            ],
            "buffers": [["byteLength": 42]],
        ]
        return try glb(json, positions + indices)
    }

    func testAGLBBecomesMeshesAndNodes() throws {
        let model = try GLTFModel.parse(triangleModel())
        XCTAssertEqual(model.meshes.count, 1)
        let mesh = model.meshes[0]
        XCTAssertEqual(mesh.data.indices, [0, 1, 2])
        XCTAssertEqual(mesh.data.positions[1], Vec3(1, 0, 0))
        // No normals in the file: made from the face, which faces +z.
        XCTAssertEqual(mesh.data.normals[0], Vec3(0, 0, 1))
        // Linear 0.5 in the file is sRGB ~0.735 here.
        XCTAssertEqual(mesh.color.x, 1, accuracy: 1e-5)
        XCTAssertEqual(mesh.color.z, 0.7354, accuracy: 1e-3)

        XCTAssertEqual(model.nodes.map(\.name), ["Holder", "Tri"])
        XCTAssertEqual(model.nodes[1].parent, 0)
        XCTAssertEqual(model.nodes[0].transform.position, Vec3(5, 0, 0))
        XCTAssertEqual(model.nodes[0].script, ScriptBinding("Spin", "speed = 2"))
        XCTAssertNil(model.nodes[0].mesh)
        XCTAssertEqual(model.nodes[1].mesh, 0)
        XCTAssertEqual(model.nodes[1].transform.scale, Vec3(repeating: 2))
    }

    func testAGLTFWithADataURIReads() throws {
        let payload = bytes([Float(0), 0, 0, 0, 0, 1, 1, 0, 0])
        let json: [String: Any] = [
            "asset": ["version": "2.0"],
            "nodes": [["mesh": 0]],
            "meshes": [["primitives": [["attributes": ["POSITION": 0]]]]],
            "accessors": [["bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3"]],
            "bufferViews": [["buffer": 0, "byteLength": 36]],
            "buffers": [["byteLength": 36,
                         "uri": "data:application/octet-stream;base64," + payload.base64EncodedString()]],
        ]
        let model = try GLTFModel.parse(JSONSerialization.data(withJSONObject: json))
        // No indices: the vertices in order.
        XCTAssertEqual(model.meshes.first?.data.indices, [0, 1, 2])
        XCTAssertEqual(model.nodes.count, 1)
    }

    func testAnOmittedMetallicFactorIsFullMetal() throws {
        let positions = bytes([Float(0), 0, 0, 1, 0, 0, 0, 1, 0])
        let attributes = ["POSITION": 0]
        let json: [String: Any] = [
            "asset": ["version": "2.0"],
            "nodes": [["mesh": 0]],
            "meshes": [["primitives": [
                ["attributes": attributes, "material": 0],
                ["attributes": attributes, "material": 1],
                ["attributes": attributes, "material": 2],
                ["attributes": attributes],
            ]]],
            "materials": [
                ["pbrMetallicRoughness": ["roughnessFactor": 0.2]],
                ["name": "Bare"],
                ["pbrMetallicRoughness": ["metallicFactor": 0]],
            ],
            "accessors": [["bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3"]],
            "bufferViews": [["buffer": 0, "byteLength": 36]],
            "buffers": [["byteLength": 36]],
        ]
        let model = try GLTFModel.parse(glb(json, positions))
        XCTAssertEqual(model.meshes.map(\.metallic), [1, 1, 0, 0])
    }

    func testAMeshOfTwoMaterialsIsAChildNodeEach() throws {
        let positions = bytes([Float(0), 0, 0, 1, 0, 0, 0, 1, 0])
        let primitive: [String: Any] = ["attributes": ["POSITION": 0]]
        let json: [String: Any] = [
            "asset": ["version": "2.0"],
            "nodes": [["name": "Both", "mesh": 0], ["name": "Again", "mesh": 0]],
            "meshes": [["name": "Pair", "primitives": [primitive, primitive, ["attributes": ["POSITION": 0], "mode": 1]]]],
            "accessors": [["bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3"]],
            "bufferViews": [["buffer": 0, "byteLength": 36]],
            "buffers": [["byteLength": 36]],
        ]
        let model = try GLTFModel.parse(glb(json, positions))
        // Read once though two nodes use it; the line primitive skipped.
        XCTAssertEqual(model.meshes.map(\.name), ["Pair #0", "Pair #1"])
        XCTAssertEqual(model.skipped.count, 1)
        XCTAssertEqual(model.nodes.map(\.name), ["Both", "Pair #0", "Pair #1", "Again", "Pair #0", "Pair #1"])
        XCTAssertEqual(model.nodes[1].parent, 0)
        XCTAssertEqual(model.nodes[4].parent, 3)
    }

    func testBrokenFilesSayWhy() throws {
        XCTAssertThrowsError(try GLTFModel.parse(Data("not json".utf8)))
        let outside: [String: Any] = [
            "asset": ["version": "2.0"], "buffers": [["byteLength": 4, "uri": "../secret.bin"]],
        ]
        XCTAssertThrowsError(try GLTFModel.parse(
            JSONSerialization.data(withJSONObject: outside), baseURL: URL(fileURLWithPath: "/tmp")
        )) { XCTAssertTrue("\($0)".contains("outside")) }
        // An accessor reaching past its buffer.
        let short: [String: Any] = [
            "asset": ["version": "2.0"],
            "nodes": [["mesh": 0]],
            "meshes": [["primitives": [["attributes": ["POSITION": 0]]]]],
            "accessors": [["bufferView": 0, "componentType": 5126, "count": 30, "type": "VEC3"]],
            "bufferViews": [["buffer": 0, "byteLength": 36]],
            "buffers": [["byteLength": 36]],
        ]
        XCTAssertThrowsError(try GLTFModel.parse(glb(short, bytes([Float](repeating: 0, count: 9)))))
    }
}

final class MetaballTests: XCTestCase {
    func testABlobAloneHasTheRadiusItWasGiven() {
        let volume = MetaballVolume(box: Box(min: .zero, max: .one), resolution: SIMD3(8, 8, 8), threshold: 0.25)
        let reach = volume.reach(ofRadius: 0.3)
        // The kernel the field pass sums, at the radius, is the threshold.
        let q = (0.3 * 0.3) / (reach * reach)
        let k = 1 - q
        XCTAssertEqual(k * k * k, 0.25, accuracy: 1e-5)
    }

    func testAVolumeNodeIsAVolumeAndPicksByItsBox() {
        var scene = Scene()
        let volume = MetaballVolume(
            box: Box(min: Vec3(-1, 0, -1), max: Vec3(1, 2, 1)), resolution: SIMD3(8, 8, 8)
        )
        let wax = scene.add("Wax", volume: volume)
        scene.add("Blob", parent: wax)
        XCTAssertEqual(scene[wax]?.shape, .volume)
        let ray = Ray(origin: Vec3(0, 1, 10), direction: Vec3(0, 0, -1))
        XCTAssertEqual(scene.pick(ray, bounds: { _ in nil }), wax)
    }

    func testGLTFExtrasDeclareAVolume() throws {
        let json: [String: Any] = [
            "asset": ["version": "2.0"],
            "nodes": [
                ["name": "Wax", "children": [1], "extras": ["volume": [
                    "box": [-1, 0, -1, 1, 2, 1], "resolution": [10, 20, 10], "threshold": 0.3,
                    "color": [1, 0.5, 0.1, 1], "emissive": 0.4,
                ]]],
                ["name": "Blob", "scale": [0.5, 0.5, 0.5], "extras": ["script": "Wax"]],
            ],
        ]
        let model = try GLTFModel.parse(JSONSerialization.data(withJSONObject: json))
        let wax = model.nodes[0]
        XCTAssertEqual(wax.volume?.resolution, SIMD3(10, 20, 10))
        XCTAssertEqual(wax.volume?.threshold, 0.3)
        XCTAssertEqual(wax.volume?.box.max, Vec3(1, 2, 1))
        XCTAssertEqual(wax.color, Vec4(1, 0.5, 0.1, 1))
        XCTAssertEqual(wax.emissive, 0.4)
        XCTAssertEqual(model.nodes[1].parent, 0)

        var broken = json
        broken["nodes"] = [["name": "Wax", "extras": ["volume": ["box": [0, 0, 0], "resolution": [10, 20, 10]]]]]
        XCTAssertThrowsError(try GLTFModel.parse(JSONSerialization.data(withJSONObject: broken)))
    }

    func testGLTFExtrasChooseTheVolumeModel() throws {
        func parse(_ model: String?) throws -> GLTFModel {
            var volume: [String: Any] = ["box": [-1, 0, -1, 1, 2, 1], "resolution": [10, 20, 10]]
            volume["model"] = model
            let json: [String: Any] = [
                "asset": ["version": "2.0"],
                "nodes": [["name": "Wax", "extras": ["volume": volume]]],
            ]
            return try GLTFModel.parse(JSONSerialization.data(withJSONObject: json))
        }
        XCTAssertEqual(try parse(nil).nodes[0].volume?.model, .fluid)
        XCTAssertEqual(try parse("fluid").nodes[0].volume?.model, .fluid)
        XCTAssertEqual(try parse("lamp").nodes[0].volume?.model, .lamp)
        XCTAssertThrowsError(try parse("plasma"))
    }
}

final class GlassTests: XCTestCase {
    func testTransmissionMakesAMaterialGlass() throws {
        let positions = [Float(0), 0, 0, 1, 0, 0, 0, 1, 0].withUnsafeBytes { Data($0) }
        let material: [String: Any] = [
            "pbrMetallicRoughness": ["baseColorFactor": [0.5, 0.2, 0.8, 1]],
            "extensions": [
                "KHR_materials_transmission": ["transmissionFactor": 1.0],
                "KHR_materials_ior": ["ior": 1.38],
                "KHR_materials_volume": ["thicknessFactor": 0.45],
            ],
        ]
        let json: [String: Any] = [
            "asset": ["version": "2.0"],
            "nodes": [["mesh": 0], ["mesh": 1]],
            "meshes": [
                ["primitives": [["attributes": ["POSITION": 0], "material": 0]]],
                ["primitives": [["attributes": ["POSITION": 0], "material": 1]]],
            ],
            "materials": [material, ["pbrMetallicRoughness": ["baseColorFactor": [1, 1, 1, 1]]]],
            "accessors": [["bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3"]],
            "bufferViews": [["buffer": 0, "byteLength": 36]],
            "buffers": [["byteLength": 36,
                         "uri": "data:application/octet-stream;base64," + positions.base64EncodedString()]],
        ]
        let model = try GLTFModel.parse(JSONSerialization.data(withJSONObject: json))
        XCTAssertEqual(model.meshes[0].glass, Glass(ior: 1.38, thickness: 0.45))
        XCTAssertNil(model.meshes[1].glass)
    }
}

final class GizmoTests: XCTestCase {
    func testMoveHitTestsAxisAndPlane() {
        let frame = GizmoFrame(origin: .zero, scale: 1.0)
        // Ray straight at the X arm at x = 0.6.
        let rayX = Ray(origin: Vec3(0.6, 0, 5), direction: Vec3(0, 0, -1))
        XCTAssertEqual(Gizmo.hitTest(ray: rayX, frame: frame, mode: .move), .axisX)

        // Ray straight at the XY plane square at (0.35, 0.35, 0).
        let rayXY = Ray(origin: Vec3(0.35, 0.35, 5), direction: Vec3(0, 0, -1))
        XCTAssertEqual(Gizmo.hitTest(ray: rayXY, frame: frame, mode: .move), .planeXY)

        // Ray far away misses.
        let miss = Ray(origin: Vec3(3, 3, 5), direction: Vec3(0, 0, -1))
        XCTAssertNil(Gizmo.hitTest(ray: miss, frame: frame, mode: .move))
    }

    func testRotateHitTestsRing() {
        let frame = GizmoFrame(origin: .zero, scale: 1.0)
        // Z ring lies in XY plane at radius 0.86.
        let rayZ = Ray(origin: Vec3(0.86, 0, 5), direction: Vec3(0, 0, -1))
        XCTAssertEqual(Gizmo.hitTest(ray: rayZ, frame: frame, mode: .rotate), .axisZ)
    }

    func testAxisMoveDragTranslatesAlongAxisOnly() throws {
        let frame = GizmoFrame(origin: .zero, scale: 1.0)
        let start = Transform(position: Vec3(1, 2, 3))
        let startRay = Ray(origin: Vec3(0.5, 0, 5), direction: Vec3(0, 0, -1))
        var drag = try XCTUnwrap(GizmoDrag.begin(
            nodeID: 1, mode: .move, handle: .axisX, frame: frame,
            startTransform: start, parentWorld: .identity, ray: startRay
        ))
        let endRay = Ray(origin: Vec3(2.0, 4.0, 5), direction: Vec3(0, 0, -1))
        let updated = drag.updatedTransform(for: endRay)
        XCTAssertEqual(updated.position.x, 2.5, accuracy: 1e-4)
        XCTAssertEqual(updated.position.y, 2.0, accuracy: 1e-4)
        XCTAssertEqual(updated.position.z, 3.0, accuracy: 1e-4)
    }

    func testAxisScaleDragScalesOneAxis() throws {
        let frame = GizmoFrame(origin: .zero, scale: 1.0)
        let start = Transform(scale: Vec3(1, 1, 1))
        let startRay = Ray(origin: Vec3(0.5, 0, 5), direction: Vec3(0, 0, -1))
        var drag = try XCTUnwrap(GizmoDrag.begin(
            nodeID: 1, mode: .scale, handle: .axisX, frame: frame,
            startTransform: start, parentWorld: .identity, ray: startRay
        ))
        let endRay = Ray(origin: Vec3(1.5, 0, 5), direction: Vec3(0, 0, -1))
        let updated = drag.updatedTransform(for: endRay)
        XCTAssertEqual(updated.scale.x, 2.0, accuracy: 1e-4)
        XCTAssertEqual(updated.scale.y, 1.0, accuracy: 1e-4)
        XCTAssertEqual(updated.scale.z, 1.0, accuracy: 1e-4)
    }

    func testRotateDragRotatesAroundZ() throws {
        let frame = GizmoFrame(origin: .zero, scale: 1.0)
        let start = Transform()
        let startRay = Ray(origin: Vec3(0.86, 0, 5), direction: Vec3(0, 0, -1))
        var drag = try XCTUnwrap(GizmoDrag.begin(
            nodeID: 1, mode: .rotate, handle: .axisZ, frame: frame,
            startTransform: start, parentWorld: .identity, ray: startRay
        ))
        // 90 degrees CCW around +Z: (0.86, 0) -> (0, 0.86).
        let endRay = Ray(origin: Vec3(0, 0.86, 5), direction: Vec3(0, 0, -1))
        let updated = drag.updatedTransform(for: endRay)
        XCTAssertEqual(updated.eulerAngles.z, Float.pi / 2, accuracy: 1e-4)
        let rotatedX = updated.matrix.transformDirection(Vec3(1, 0, 0))
        XCTAssertEqual(rotatedX.x, 0, accuracy: 1e-4)
        XCTAssertEqual(rotatedX.y, 1, accuracy: 1e-4)
    }

    func testGeometryEmitsLinesAndTrianglesForAllModes() {
        let frame = GizmoFrame(origin: .zero, scale: 1.0)
        let moveGeo = Gizmo.buildGeometry(frame: frame, mode: .move, hovered: .axisX, active: nil)
        XCTAssertFalse(moveGeo.lines.isEmpty)
        XCTAssertFalse(moveGeo.triangles.isEmpty)
        let scaleGeo = Gizmo.buildGeometry(frame: frame, mode: .scale, hovered: nil, active: .planeXY)
        XCTAssertFalse(scaleGeo.lines.isEmpty)
        XCTAssertFalse(scaleGeo.triangles.isEmpty)
        let rotGeo = Gizmo.buildGeometry(frame: frame, mode: .rotate, hovered: .axisY, active: nil)
        XCTAssertFalse(rotGeo.lines.isEmpty)
        XCTAssertTrue(rotGeo.triangles.isEmpty)
    }
}

final class SceneFileTests: XCTestCase {
    func testPrimitiveMeshesAreValid() {
        for kind in PrimitiveKind.allCases {
            let mesh = MeshData.primitive(kind)
            XCTAssertTrue(mesh.isValid, "\(kind) must be valid")
            XCTAssertNotNil(mesh.bounds)
        }
    }

    func testLooseNodesAreSavedAndOldOnesStayFixed() throws {
        var meshes = MeshLibrary()
        let crate = meshes.add("Crate", bounds: MeshData.crate.bounds!, source: .primitive(.crate))
        var scene = Scene()
        let id = scene.add("Crate", mesh: crate), fixed = scene.add("Wall", mesh: crate)
        scene.update(id) { $0.loose = LooseBody(density: 700) }
        let data = try SceneDocument(scene: scene, meshes: meshes).encodeJSON()
        let back = try SceneDocument.decodeJSON(data).buildScene { _ in crate }
        XCTAssertEqual(back[id]?.loose, LooseBody(density: 700))
        XCTAssertNil(back[fixed]?.loose)
        XCTAssertEqual(SceneSummary(back, selected: id, paused: false).selectedDensity, 700)
        XCTAssertEqual(SceneSummary(back, selected: fixed, paused: false).selectedDensity, 0)
    }

    func testACrateIsAsWideEveryWay() {
        let b = MeshData.crate.bounds!
        for v in [b.max, b.min * -1] {
            for x in [v.x, v.y, v.z] { XCTAssertEqual(x, 0.3, accuracy: 1e-5) }
        }
    }

    func testRemoveAndDuplicateSubtree() {
        var scene = Scene()
        let group = scene.add("Rig")
        let child = scene.add("Cube", parent: group, transform: Transform(position: Vec3(0, 1, 0)), mesh: 0)
        XCTAssertEqual(scene.nodes.count, 2)

        let clone = scene.duplicate(group, offset: Vec3(2, 0, 0))
        XCTAssertNotNil(clone)
        XCTAssertEqual(scene.nodes.count, 4)
        XCTAssertEqual(scene[clone!]?.name, "Rig Copy")
        XCTAssertEqual(scene[clone!]?.transform.position.x, 2)
        // Cloned child should point to cloned parent, not original.
        let clonedChild = scene.nodes.last!
        XCTAssertEqual(clonedChild.parent, clone)
        XCTAssertNotEqual(clonedChild.id, child)

        let removed = scene.remove(group)
        XCTAssertEqual(removed, [group, child])
        XCTAssertEqual(scene.nodes.count, 2)
    }

    func testJSONSceneRoundTrip() throws {
        var meshes = MeshLibrary()
        let cube = meshes.add("Cube", bounds: MeshData.cube.bounds!, source: .primitive(.cube))
        let lampMesh = meshes.add("Bottle", bounds: MeshData.cube.bounds!,
                                  source: .asset(path: "/proj/Assets/lamp.glb", index: 1))

        var scene = Scene()
        let root = scene.add("Lamp", transform: Transform(position: Vec3(1, 0, -2)))
        var fluid = FluidParams()
        fluid.buoyancy = 4.5
        fluid.steps = 3
        let vol = MetaballVolume(box: Box(min: Vec3(-0.5, 0, -0.5), max: Vec3(0.5, 2, 0.5)),
                                 resolution: SIMD3(40, 72, 40), threshold: 0.25, fluid: fluid)
        scene.add("Bottle", parent: root, mesh: lampMesh, color: Vec4(0.5, 0.3, 0.8, 1),
                  glass: Glass(ior: 1.38, thickness: 0.45))
        scene.add("Wax", parent: root, color: Vec4(1, 0.5, 0.1, 1), emissive: 0.75, volume: vol)
        scene.add("Box", transform: Transform(rotation: .axisAngle(Vec3(0, 1, 0), 0.8)), mesh: cube)

        let cam = OrbitCamera(target: Vec3(0, 1, 0), yaw: 1.2, pitch: 0.3, distance: 7)
        let doc = SceneDocument(scene: scene, meshes: meshes, camera: cam, baseDirectory: "/proj")
        let data = try doc.encodeJSON()
        let decoded = try SceneDocument.decodeJSON(data)
        XCTAssertEqual(decoded, doc)
        // Asset path should be saved relative to baseDirectory.
        XCTAssertEqual(decoded.nodes[1].mesh, .asset(path: "Assets/lamp.glb", index: 1))

        let rebuilt = try decoded.buildScene { src in
            switch src {
            case .primitive(.cube): return cube
            case .asset("Assets/lamp.glb", 1): return lampMesh
            default: return nil
            }
        }
        XCTAssertEqual(rebuilt.nodes.count, scene.nodes.count)
        XCTAssertEqual(rebuilt.nodes[2].volume?.fluid, fluid)
        XCTAssertEqual(rebuilt.nodes[1].glass, Glass(ior: 1.38, thickness: 0.45))
        XCTAssertEqual(decoded.camera?.orbitCamera, cam)
    }

    func testSceneParameterBinder() {
        var scene = Scene()
        let vol = MetaballVolume(
            box: Box(min: Vec3(-0.5, 0, -0.5), max: Vec3(0.5, 2, 0.5)),
            resolution: SIMD3(32, 48, 32), threshold: 0.25, fluid: FluidParams()
        )
        let waxId = scene.add("Wax", color: Vec4(1, 0.4, 0.1, 1), emissive: 0.5, volume: vol)
        let camId = scene.add("LockCamera", camera: CameraConfig(width: 420, height: 760, transparent: false))

        let binder = SceneParameterBinder(parameters: [
            SceneDocument.ParameterRecord(name: "heater", target: "fluid.heaterPower", min: 0.0, max: 0.5),
            SceneDocument.ParameterRecord(name: "waxColor", target: "Wax.color"),
        ])

        // Exposed alias with clamping
        let changedId = binder.setFloat("heater", value: 0.9, in: &scene)
        XCTAssertEqual(changedId, waxId)
        XCTAssertEqual(scene[waxId]?.volume?.fluid.heaterPower, 0.5)

        // Direct dotted path
        XCTAssertEqual(binder.setFloat("fluid.buoyancy", value: 0.42, in: &scene), waxId)
        XCTAssertEqual(scene[waxId]?.volume?.fluid.buoyancy, 0.42)

        // Vec4 color alias
        binder.setVec4("waxColor", Vec4(0.2, 0.9, 0.4, 1.0), in: &scene)
        XCTAssertEqual(scene[waxId]?.color, Vec4(0.2, 0.9, 0.4, 1.0))

        // Bool property on camera
        binder.setBool("LockCamera.transparent", true, in: &scene)
        XCTAssertEqual(scene[camId]?.camera?.transparent, true)
    }
}
