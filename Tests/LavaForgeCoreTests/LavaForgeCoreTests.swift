import XCTest

@testable import LavaForgeCore

final class ForgeMathTests: XCTestCase {
    private func assertClose(_ a: Vec3, _ b: Vec3, accuracy: Float = 1e-4, file: StaticString = #filePath, line: UInt = #line) {
        XCTAssertEqual(a.x, b.x, accuracy: accuracy, file: file, line: line)
        XCTAssertEqual(a.y, b.y, accuracy: accuracy, file: file, line: line)
        XCTAssertEqual(a.z, b.z, accuracy: accuracy, file: file, line: line)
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

final class SceneSummaryTests: XCTestCase {
    func testDepths() {
        func entry(_ id: Int32, _ parent: Int32) -> SceneSummary.Entry { .init(id: id, parent: parent, name: "", shape: .group) }
        let summary = SceneSummary(nodes: [entry(1, -1), entry(2, 1), entry(3, 2), entry(4, -1)], selected: -1, paused: false)
        XCTAssertEqual(summary.depths(), [0, 1, 2, 0])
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
    /// material; under a parent with a matrix.
    private func triangleModel() throws -> Data {
        let positions = bytes([Float(0), 0, 0, 1, 0, 0, 0, 1, 0])  // 36 bytes
        let indices = bytes([UInt16(0), 1, 2])  // 6 bytes
        let json: [String: Any] = [
            "asset": ["version": "2.0"],
            "scene": 0,
            "scenes": [["nodes": [0]]],
            "nodes": [
                ["name": "Holder", "children": [1],
                 "matrix": [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 5, 0, 0, 1]],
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
