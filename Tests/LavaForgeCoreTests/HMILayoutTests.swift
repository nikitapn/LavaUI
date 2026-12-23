import Foundation
import LavaForgeMath
import XCTest
@testable import LavaForgeCore

final class HMILayoutTests: XCTestCase {
    /// A ray from in front of a chosen pixel comes back as that pixel, however
    /// the panel and its construct are turned, 10 km from the origin.
    func testScreenPointOnATurnedConstruct() throws {
        let catalog = PartCatalog.default
        var construct = Construct(id: 5, name: "c", hostNodeId: -1)
        construct.origin = [4320.27, 6268.82, 6545.16]
        construct.orientation = [0.4150601, 0.25918248, -0.12463322, 0.86314315]
        let rect = ProceduralPartMeshes.hmiScreenRect(cellSize: construct.cellSize)

        for (k, raw) in [UInt8(0), 7, 18, 22].enumerated() {
            let rot = try XCTUnwrap(Orientation24(rawValue: raw))
            let part = try XCTUnwrap(
                construct.place(partId: "logic.hmi", at: Cell3(Int32(k) * 20, 3, -7), rot: rot, state: nil, catalog: catalog))
            // Where the renderer puts the panel.
            let model = construct.partMatrixRelative(to: construct.originVec, part: part)
            func world(_ v: Vec3) -> SIMD3<Double> {
                let p = model.transformPoint(v)
                return construct.originVec + SIMD3(Double(p.x), Double(p.y), Double(p.z))
            }
            for pixel in [SIMD2<Float>(91, 282), SIMD2(466, 26), SIMD2(256, 344)] {
                let on = Vec3(
                    rect.minX + (rect.maxX - rect.minX) * pixel.x / HMILayout.width,
                    rect.maxY - (rect.maxY - rect.minY) * pixel.y / HMILayout.height,
                    rect.z)
                let front = world(on + Vec3(0.4, -0.3, 2)), back = world(on + Vec3(0.4, -0.3, -2)), to = world(on)
                let hit = try XCTUnwrap(construct.hmiScreenPoint(of: part, origin: front, dir: to - front))
                XCTAssertEqual(hit.x, pixel.x, accuracy: 1)
                XCTAssertEqual(hit.y, pixel.y, accuracy: 1)
                XCTAssertNil(construct.hmiScreenPoint(of: part, origin: back, dir: to - back), "pressed from behind")
            }
        }
    }

    func testDeviceNumbersTellConstructsApart() throws {
        let catalog = PartCatalog.default
        var scene = Scene()
        // Part 1 is a wall in the first construct and a gate in the others.
        for (k, partId) in ["struct.cement.1", "struct.gate.sluice", "struct.gate.sluice"].enumerated() {
            let id = scene.addConstruct(name: "c\(k)", hostNodeId: -1)
            scene.updateConstruct(id) { _ = $0.place(partId: partId, at: Cell3(0, 0, 0), rot: .identity, state: nil, catalog: catalog) }
        }
        let ids = scene.constructs.map(\.id)
        func gate(_ number: Int32, near own: UInt32?) -> PartRef? {
            scene.device(number, near: own) { catalog[$0.partId]?.panel != nil }
        }
        let wall = PartRef(construct: ids[0], part: 1), second = PartRef(construct: ids[2], part: 1)
        XCTAssertEqual(gate(second.deviceNumber, near: nil), second)
        XCTAssertNil(gate(wall.deviceNumber, near: nil))
        XCTAssertEqual(gate(1, near: ids[2]), second, "its own construct first")
        XCTAssertEqual(gate(1, near: ids[0])?.construct, ids[1], "never the wall")
        XCTAssertNil(gate(-1, near: nil))
        XCTAssertEqual(PartRef(label: second.label), second)
    }

    func testLayoutKeepsItsPartsAndColours() throws {
        let gate = PartRef(construct: 5, part: 5), turbine = PartRef(construct: 1, part: 4)
        let layout = HMILayout.defaultDashboard(gates: [gate], turbines: [turbine])
        XCTAssertEqual(try JSONDecoder().decode(HMILayout.self, from: JSONEncoder().encode(layout)), layout)
        let close = try XCTUnwrap(layout.widgets.first { $0.title == "CLOSE GATE" })
        XCTAssertEqual(close.action, .setGate(part: gate, opening: 0))
        XCTAssertEqual(try XCTUnwrap(close.color) & 0xFF, 0xCC, "red is the low byte")
    }

    func testTheBuilderCanAlwaysBeOpened() throws {
        var layout = HMILayout.defaultDashboard(gates: [], turbines: [])
        let edit = try XCTUnwrap(layout.widgets.first { $0.opensBuilder })
        let count = layout.widgets.count
        layout.remove(edit.id)
        XCTAssertEqual(layout.widgets.count, count, "EDIT stays")
        layout.remove("pwr-made")
        XCTAssertEqual(layout.widgets.count, count - 1)
        XCTAssertEqual(layout.editable, layout)

        // One saved without it, and one with a button over it.
        layout.widgets.removeAll { $0.opensBuilder }
        XCTAssertEqual(layout.editable.widgets.last, edit)
        layout = layout.editable
        layout.widgets.append(HMIWidget(kind: .button, x: 400, y: 0, w: 112, h: 60, title: "OVER", action: .publishBool(channel: 1, value: true)))
        XCTAssertEqual(layout.hitTestButton(px: 440, py: 20), edit)
    }
}
