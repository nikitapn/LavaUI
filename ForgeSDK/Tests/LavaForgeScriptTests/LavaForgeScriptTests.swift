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
    var height: Float
    var calls = 0

    init(_ parameters: Parameters) throws {
        height = try parameters.number("height", default: 1)
    }

    mutating func update(_ node: inout Node, _ frame: Frame) {
        calls += 1
        node.position.y = node.authored.position.y + height * Float(frame.time) + Float(calls)
    }
}

/// A process exports one table, the first asked for, so every test asks for
/// the same one.
private func testTable() -> UnsafeRawPointer { ScriptLibrary.export(Lift.self, Paint.self) }

/// The table, called the way the engine calls it: through C.
final class ScriptLibraryTests: XCTestCase {
    func testTheTableMakesRunsAndDestroysAnInstance() throws {
        let table = testTable().assumingMemoryBound(to: LFScriptLibrary.self).pointee
        XCTAssertEqual(table.abi, UInt32(LF_SCRIPT_ABI))
        XCTAssertEqual(table.count, 2)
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
        XCTAssertTrue(String(cString: error).contains("not a number"), String(cString: error))
    }
}

/// Paints its node, and names another, through `Frame.engine`.
private struct Paint: NodeScript {
    init(_ parameters: Parameters) throws {}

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
            clear_texture: { _, node, slot in calls.append("clear \(node) \(slot)") }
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
