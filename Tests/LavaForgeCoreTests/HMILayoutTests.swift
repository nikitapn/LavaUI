import Foundation
import LavaForgeMath
import XCTest
@testable import LavaForgeCore

final class HMILayoutTests: XCTestCase {
    func testKeepsItsPartsAndColours() throws {
        let gate = PartRef(construct: 5, part: 5)
        XCTAssertEqual(PartRef(label: gate.label), gate)
        let close = HMIWidget(kind: .button, x: 16, y: 256, w: 150, h: 52, title: "CLOSE", action: .setGate(part: gate, opening: 0), color: HMIWidget.rgb(0xCC3B3B))
        let layout = HMILayout(title: "Dam", widgets: [close])
        XCTAssertEqual(try JSONDecoder().decode(HMILayout.self, from: JSONEncoder().encode(layout)), layout)
        XCTAssertEqual(try XCTUnwrap(close.color) & 0xFF, 0xCC, "red is the low byte")
    }

    func testTheBuilderCanAlwaysBeOpened() {
        let edit = HMIWidget(id: "edit", kind: .button, x: 0, y: 0, w: 68, h: 32, title: "EDIT", action: .openBuilder)
        var layout = HMILayout(widgets: [edit, HMIWidget(id: "text", kind: .label, x: 0, y: 40, w: 68, h: 32, title: "Dam")])
        layout.remove("edit")
        XCTAssertEqual(layout.widgets.count, 2, "EDIT stays")
        layout.remove("text")
        XCTAssertEqual(layout.widgets, [edit])
    }
}
