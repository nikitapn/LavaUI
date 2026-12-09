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

/// The table, called the way the engine calls it: through C.
final class ScriptLibraryTests: XCTestCase {
    func testTheTableMakesRunsAndDestroysAnInstance() throws {
        let table = ScriptLibrary.export(Lift.self).assumingMemoryBound(to: LFScriptLibrary.self).pointee
        XCTAssertEqual(table.abi, UInt32(LF_SCRIPT_ABI))
        XCTAssertEqual(table.count, 1)
        XCTAssertEqual(String(cString: table.name(0)!), "Lift")

        var error = [CChar](repeating: 0, count: 128)
        let instance = try XCTUnwrap(table.create(0, "height=2", &error, error.count))
        var node = LFScriptNode(
            position: (0, 5, 0), rotation: (0, 0, 0), scale: (1, 1, 1), color: (1, 1, 1, 1)
        )
        var authored = node
        node.position.1 = 100
        table.update(instance, &node, &authored, 0.5, 0.1)
        XCTAssertEqual(node.position.1, 5 + 1 + 1)
        // Its own state carries from frame to frame.
        table.update(instance, &node, &authored, 0.5, 0.1)
        XCTAssertEqual(node.position.1, 5 + 1 + 2)
        table.destroy(instance)
    }

    func testARefusedBindingSaysWhy() {
        let table = ScriptLibrary.export(Lift.self).assumingMemoryBound(to: LFScriptLibrary.self).pointee
        var error = [CChar](repeating: 0, count: 128)
        XCTAssertNil(table.create(0, "height=tall", &error, error.count))
        XCTAssertTrue(String(cString: error).contains("not a number"), String(cString: error))
    }
}
