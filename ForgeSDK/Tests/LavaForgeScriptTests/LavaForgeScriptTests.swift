import CLavaForgeScriptABI
import LavaForgeScript
import XCTest

final class ParametersTests: XCTestCase {
    func testParsesNumbersVectorsAndWords() throws {
        let p = try Parameters(parsing: " axis = 0, 1 0 ; speed=0.5;label = moon ;")
        XCTAssertEqual(try p.vector("axis", default: .zero), SIMD3(0, 1, 0))
        XCTAssertEqual(try p.number("speed", default: 9), 0.5)
        XCTAssertEqual(p.text("label", default: ""), "moon")
    }

    func testMissingTakesTheDefaultAndOneNumberFillsAVector() throws {
        let p = try Parameters(parsing: "scale = 2")
        XCTAssertEqual(try p.number("speed", default: 3), 3)
        XCTAssertEqual(try p.vector("scale", default: .zero), SIMD3(repeating: 2))
    }

    func testMalformedIsAnError() {
        XCTAssertThrowsError(try Parameters(parsing: "speed"))
        XCTAssertThrowsError(try Parameters(parsing: "a=1; a=2"))
        XCTAssertThrowsError(try Parameters(parsing: "speed=fast").number("speed", default: 0))
        XCTAssertThrowsError(try Parameters(parsing: "axis=1 2").vector("axis", default: .zero))
    }
}

private struct Lift: NodeScript {
    @Param var height: Float = 1
    var calls = 0

    mutating func update(_ node: inout Node, _ frame: Frame) {
        calls += 1
        node.position.y = node.authored.position.y + height * Float(frame.time) + Float(calls)
    }
}

/// A process exports one table, the first asked for, so every test asks for
/// the same one.
private func testTable() -> UnsafeRawPointer { ScriptLibrary.export(Lift.self, Paint.self, Glow.self, Broken.self) }

/// The table, called the way the engine calls it: through C.
final class ScriptLibraryTests: XCTestCase {
    func testTheTableMakesRunsAndDestroysAnInstance() throws {
        let table = testTable().assumingMemoryBound(to: LFScriptLibrary.self).pointee
        XCTAssertEqual(table.abi, UInt32(LF_SCRIPT_ABI))
        XCTAssertEqual(table.count, 4)
        XCTAssertEqual(String(cString: table.name(0)!), "Lift")

        var error = [CChar](repeating: 0, count: 128)
        let instance = try XCTUnwrap(table.create(0, "height=2", &error, error.count))
        var node = LFScriptNode(
            position: (0, 5, 0), rotation: (0, 0, 0), scale: (1, 1, 1), color: (1, 1, 1, 1)
        )
        var authored = node
        node.position.1 = 100
        table.update(instance, 3, &node, &authored, 0.5, 0.1, nil)
        XCTAssertEqual(node.position.1, 5 + 1 + 1)
        // Its own state carries from frame to frame.
        table.update(instance, 3, &node, &authored, 0.5, 0.1, nil)
        XCTAssertEqual(node.position.1, 5 + 1 + 2)
        table.destroy(instance)
    }

    func testARefusedBindingSaysWhy() {
        let table = testTable().assumingMemoryBound(to: LFScriptLibrary.self).pointee
        var error = [CChar](repeating: 0, count: 128)
        XCTAssertNil(table.create(0, "height=tall", &error, error.count))
        XCTAssertTrue(String(cString: error).contains("is not a number"), String(cString: error))
    }
}

/// Paints its node, and names another, through `Frame.engine`.
private struct Paint: NodeScript {

    mutating func update(_ node: inout Node, _ frame: Frame) {
        let image = Image(width: 2, height: 1) { u, _ in SIMD4(u < 0.5 ? 1 : 0, 0, 0, 1) }
        frame.engine.setTexture(image, on: node.id, slot: .emissive)
        if let other = frame.engine.node(named: "Other") {
            frame.engine.clearTexture(on: other)
        }
    }
}

/// What the fake engine below was asked.
nonisolated(unsafe) private var calls: [String] = []

final class EngineTableTests: XCTestCase {
    func testAScriptReachesTheEngineThroughTheTable() throws {
        calls = []
        var engine = LFScriptEngine(
            context: nil,
            find_node: { _, name in String(cString: name!) == "Other" ? 9 : -1 },
            write_texture: { _, node, slot, width, height, rgba, count, _, _ in
                let bytes = Array(UnsafeBufferPointer(start: rgba, count: count))
                calls.append("write \(node) \(slot) \(width)x\(height) \(bytes)")
                return 0
            },
            clear_texture: { _, node, slot in calls.append("clear \(node) \(slot)") },
            get_node: nil, set_node: nil, parent: nil, children: nil, world_matrix: nil
        )
        let table = testTable().assumingMemoryBound(to: LFScriptLibrary.self).pointee
        var error = [CChar](repeating: 0, count: 64)
        let instance = try XCTUnwrap(table.create(1, "", &error, error.count))
        var node = LFScriptNode(position: (0, 0, 0), rotation: (0, 0, 0), scale: (1, 1, 1), color: (1, 1, 1, 1))
        var authored = node
        table.update(instance, 4, &node, &authored, 0, 0, &engine)
        table.destroy(instance)
        XCTAssertEqual(calls, ["write 4 3 2x1 [255, 0, 0, 255, 0, 0, 0, 255]", "clear 9 0"])
    }

    func testWithoutAnEngineNothingHappens() {
        XCTAssertNil(Engine().node(named: "x"))
        XCTAssertFalse(Engine().setTexture(Image(width: 1, height: 1), on: NodeID(1)))
    }
}

/// Lifts every child of its node by its index.
private struct Lift2: NodeScript {

    mutating func update(_ node: inout Node, _ frame: Frame) {
        for (i, child) in frame.engine.children(of: node.id).enumerated() {
            frame.engine[child]?.position.y += Float(i + 1)
        }
    }
}

/// Three nodes: 1 the parent of 2 and 3. What `set_node` wrote lands here.
nonisolated(unsafe) private var fakeNodes: [Int32: LFScriptNode] = [:]

extension EngineTableTests {
    func testAScriptReadsAndWritesOtherNodes() throws {
        let zero = LFScriptNode(position: (0, 0, 0), rotation: (0, 0, 0), scale: (1, 1, 1), color: (1, 1, 1, 1))
        fakeNodes = [1: zero, 2: zero, 3: zero]
        var engine = LFScriptEngine(
            context: nil, find_node: nil, write_texture: nil, clear_texture: nil,
            get_node: { _, id, out, authored in
                guard let node = fakeNodes[id] else { return -1 }
                out?.pointee = node
                authored?.pointee = node
                return 0
            },
            set_node: { _, id, value in
                guard fakeNodes[id] != nil, let value else { return -1 }
                fakeNodes[id] = value.pointee
                return 0
            },
            parent: { _, id in id == 1 ? -1 : 1 },
            children: { _, id, out, capacity in
                guard id == 1 else { return 0 }
                if let out, capacity >= 2 { out[0] = 2; out[1] = 3 }
                return 2
            },
            world_matrix: nil
        )
        var script = Lift2()
        var node = Node(id: NodeID(1))
        withUnsafePointer(to: &engine) { table in
            script.update(&node, Frame(time: 0, delta: 0, engine: Engine(testing: table)))
        }
        XCTAssertEqual(fakeNodes[2]?.position.1, 1)
        XCTAssertEqual(fakeNodes[3]?.position.1, 2)
        XCTAssertEqual(fakeNodes[1]?.position.1, 0)
    }
}

/// Every kind of field.
private struct Glow: NodeScript {
    @Param(0...10) var speed: Float = 1
    @Param(1...10_000, logarithmic: true) var intensity: Float = 100
    @Param(8...1024) var size = 128
    @Param var axis: SIMD3<Float> = [0, 1, 0]
    @Param(color: true) var tint: SIMD3<Float> = [1, 0.5, 0.25]
    @Param var enabled = true
    @Param(options: ["sine", "square"]) var wave = "sine"
    @Param(node: true, help: "What to light") var target = ""
    var frames = 0

    mutating func validate() throws {
        if wave == "square", speed > 5 { throw ParameterError("a square wave above 5 flickers") }
    }

    mutating func update(_ node: inout Node, _ frame: Frame) {
        node.position = axis * speed
        node.scale = SIMD3(repeating: Float(size))
        node.color = SIMD4(tint, enabled ? 1 : 0)
    }
}

/// A range on a text: a mistake the library reports instead of trapping.
private struct Broken: NodeScript {
    @Param(0...1) var label = "x"
    mutating func update(_ node: inout Node, _ frame: Frame) {}
}

final class FieldTests: XCTestCase {
    private var table: LFScriptLibrary { testTable().assumingMemoryBound(to: LFScriptLibrary.self).pointee }

    private func make(_ parameters: String) -> (UnsafeMutableRawPointer?, String) {
        var error = [CChar](repeating: 0, count: 256)
        let instance = table.create(2, parameters, &error, error.count)
        return (instance, String(cString: error))
    }

    func testFieldsAreSetFromTheBinding() throws {
        let (made, _) = make("speed = 2; size = 16; axis = 1 0 0; tint = 0 1 0; enabled = off; unknown = 3")
        let instance = try XCTUnwrap(made)
        var node = LFScriptNode(position: (0, 0, 0), rotation: (0, 0, 0), scale: (1, 1, 1), color: (1, 1, 1, 1))
        var authored = node
        table.update(instance, 1, &node, &authored, 0, 0, nil)
        table.destroy(instance)
        XCTAssertEqual(node.position.0, 2)
        XCTAssertEqual(node.scale.0, 16)
        XCTAssertEqual(node.color.1, 1)
        XCTAssertEqual(node.color.3, 0)
    }

    func testOutOfRangeWrongTypeAndValidateAreRefused() {
        XCTAssertTrue(make("size = 4").1.contains("size must be 8…1024, not 4"))
        XCTAssertTrue(make("size = 9.5").1.contains("is not a whole number"))
        XCTAssertTrue(make("wave = saw").1.contains("one of sine, square"))
        XCTAssertTrue(make("enabled = maybe").1.contains("true or false"))
        XCTAssertTrue(make("wave = square; speed = 8").1.contains("flickers"))
    }

    func testTheLibraryDescribesEachField() throws {
        let json = String(cString: try XCTUnwrap(table.fields(2)))
        XCTAssertTrue(json.hasPrefix("[{\"name\":\"speed\",\"kind\":\"number\",\"default\":\"1\""), json)
        XCTAssertTrue(json.contains("\"name\":\"intensity\",\"kind\":\"number\",\"default\":\"100\""), json)
        XCTAssertTrue(json.contains("\"min\":1,\"max\":10000,\"logarithmic\":true"), json)
        XCTAssertTrue(json.contains("\"name\":\"size\",\"kind\":\"number\",\"default\":\"128\",\"integer\":true"), json)
        XCTAssertTrue(json.contains("\"kind\":\"color\",\"default\":\"1 0.5 0.25\""), json)
        XCTAssertTrue(json.contains("\"options\":[\"sine\",\"square\"]"), json)
        XCTAssertTrue(json.contains("\"kind\":\"node\""), json)
        XCTAssertTrue(json.contains("\"help\":\"What to light\""), json)
        XCTAssertFalse(json.contains("frames"), "a plain stored property is not a field")
        XCTAssertTrue(String(cString: try XCTUnwrap(table.fields(0))).hasPrefix("[{\"name\":\"height\",\"kind\":\"number\""))
    }

    func testAWronglyDeclaredScriptRefusesEveryBinding() {
        var error = [CChar](repeating: 0, count: 256)
        XCTAssertNil(table.create(3, "", &error, error.count))
        XCTAssertTrue(String(cString: error).contains("a range is for numbers"), String(cString: error))
    }
}
