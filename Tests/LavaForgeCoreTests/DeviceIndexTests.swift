import XCTest
@testable import LavaForgeCore

final class DeviceIndexTests: XCTestCase {
    private func town() -> [Construct] {
        var a = Construct(id: 3, hostNodeId: 7)
        a.parts = [
            PlacedPart(id: 1, partId: "struct.cement.4", cell: Cell3(0, 0, 0)),
            PlacedPart(id: 2, partId: "struct.gate.sluice", cell: Cell3(20, 0, 0)),
            PlacedPart(id: 3, partId: "logic.hmi", cell: Cell3(40, 0, 0)),
        ]
        var b = Construct(id: 5)
        b.parts = [
            PlacedPart(id: 1, partId: "power.turbine", cell: Cell3(0, 0, 0)),
            PlacedPart(id: 2, partId: "logic.plc", cell: Cell3(20, 0, 0)),
            PlacedPart(id: 3, partId: "struct.gate.sluice", cell: Cell3(40, 0, 0)),
            PlacedPart(id: 4, partId: "no.such.part", cell: Cell3(60, 0, 0)),
        ]
        return [a, b]
    }

    func testEachDeviceIsInItsOwnListInSceneOrder() {
        var index = DeviceIndex()
        XCTAssertTrue(index.update(town(), catalog: .default))
        XCTAssertEqual(index.gates.map(\.ref.label), ["3:2", "5:3"])
        XCTAssertEqual(index.turbines.map(\.ref.label), ["5:1"])
        XCTAssertEqual(index.hmis.map(\.ref.label), ["3:3"])
        XCTAssertEqual(index.plcs.map(\.ref.label), ["5:2"])
        XCTAssertEqual(index.gates.map(\.host), [7, -1])
    }

    func testOnlyAChangeMakesTheListsAgain() {
        var index = DeviceIndex(), scene = town()
        index.update(scene, catalog: .default)
        XCTAssertFalse(index.update(scene, catalog: .default))
        XCTAssertFalse(index.update(town(), catalog: .default), "an equal copy is no change")

        // A part's state, a part more, and none at all.
        var state = PartState()
        state.controllerName = "Dam"
        scene[1].parts[1].state = state
        XCTAssertTrue(index.update(scene, catalog: .default))
        XCTAssertEqual(index.plcs.first?.part.state?.controllerName, "Dam")
        scene[0].parts.append(PlacedPart(id: 4, partId: "logic.hmi", cell: Cell3(80, 0, 0)))
        XCTAssertTrue(index.update(scene, catalog: .default))
        XCTAssertEqual(index.hmis.map(\.ref.label), ["3:3", "3:4"])
        XCTAssertTrue(index.update([], catalog: .default))
        XCTAssertTrue(index.hmis.isEmpty && index.gates.isEmpty && index.plcs.isEmpty && index.turbines.isEmpty)
    }
}
