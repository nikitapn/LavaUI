import XCTest

@testable import LavaForgeCore

final class ForgeMathTests: XCTestCase {
    private func assertClose(_ a: Vec3, _ b: Vec3, accuracy: Float = 1e-4, file: StaticString = #filePath, line: UInt = #line) {
        XCTAssertEqual(a.x, b.x, accuracy: accuracy, file: file, line: line)
        XCTAssertEqual(a.y, b.y, accuracy: accuracy, file: file, line: line)
        XCTAssertEqual(a.z, b.z, accuracy: accuracy, file: file, line: line)
    }

    func testInverseUndoesATransform() throws {
        let m = Transform(position: Vec3(1, 2, 3), rotation: Vec3(0.3, 1.1, -0.4), scale: Vec3(2, 2, 2)).matrix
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
    func testChildrenInheritTheirParentsTransform() {
        var scene = Scene()
        let parent = scene.add("Parent", transform: Transform(position: Vec3(10, 0, 0)), shape: .group)
        scene.add("Child", parent: parent, transform: Transform(position: Vec3(0, 1, 0)))
        let world = scene.worldMatrices()
        XCTAssertEqual(world[1].transformPoint(.zero), Vec3(10, 1, 0))
    }

    func testPickFindsTheNearestCube() {
        var scene = Scene()
        let far = scene.add("Far", transform: Transform(position: Vec3(0, 0, -5)))
        let near = scene.add("Near", transform: Transform(position: Vec3(0, 0, 0)))
        _ = far
        let ray = Ray(origin: Vec3(0, 0, 10), direction: Vec3(0, 0, -1))
        XCTAssertEqual(scene.pick(ray), near)
    }

    func testPickRespectsScaleAndRotation() {
        var scene = Scene()
        let wide = scene.add("Wide", transform: Transform(scale: Vec3(6, 1, 1)))
        XCTAssertEqual(scene.pick(Ray(origin: Vec3(2.5, 0, 10), direction: Vec3(0, 0, -1))), wide)
        scene.update(wide) { $0.transform.rotation.y = .pi / 2 }
        XCTAssertNil(scene.pick(Ray(origin: Vec3(2.5, 0, 10), direction: Vec3(0, 0, -1))))
    }

    func testGroupsAreNotPickable() {
        var scene = Scene()
        scene.add("Group", shape: .group)
        XCTAssertNil(scene.pick(Ray(origin: Vec3(0, 0, 10), direction: Vec3(0, 0, -1))))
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
        let group = scene.add("Orbit", shape: .group, script: ScriptBinding("Spin", "speed = 2"))
        scene.add("Still", parent: group)
        let summary = SceneSummary(scene, selected: -1, paused: false)
        XCTAssertEqual(summary.nodes.map(\.script), ["Spin", ""])
        XCTAssertEqual(scene[group]?.script, ScriptBinding("Spin", "speed = 2"))
    }

    func testSummaryDepths() {
        var scene = Scene()
        let a = scene.add("A", shape: .group)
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
