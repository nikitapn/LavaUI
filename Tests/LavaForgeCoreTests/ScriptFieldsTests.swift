import LavaForgeCore
import XCTest

final class ScriptFieldsTests: XCTestCase {
    func testDecodesWhatTheSDKWrites() {
        let json = #"[{"name":"intensity","kind":"number","default":"100","integer":false,"components":1,"min":1,"max":10000,"logarithmic":true,"label":"Intensity"},{"name":"wave","kind":"choice","default":"sine","integer":false,"components":1,"options":["sine","square"],"label":"Wave","help":"Shape"}]"#
        let fields = ScriptField.decode(json)
        XCTAssertEqual(fields.count, 2)
        XCTAssertEqual(fields[0].kind, .number)
        XCTAssertEqual(fields[0].logarithmic, true)
        XCTAssertEqual(fields[0].max, 10000)
        XCTAssertEqual(fields[1].options ?? [], ["sine", "square"])
        XCTAssertEqual(fields[1].help, "Shape")
        XCTAssertEqual(ScriptField.decode("not json"), [])
    }

    func testEditingOneFieldKeepsTheRestAndDropsDefaults() {
        let speed = ScriptField(name: "speed", kind: .number, default: "1", label: "Speed", integer: false, components: 1)
        var parameters = ScriptParameters(parsing: "axis = 0 1 0;  speed = 3 ; oddity")
        XCTAssertEqual(parameters.value(of: speed), "3")
        parameters.set(speed, "2.5")
        XCTAssertEqual(parameters.text, "axis = 0 1 0; speed = 2.5; oddity")
        parameters.set(speed, "1")
        XCTAssertEqual(parameters.text, "axis = 0 1 0; oddity")
        XCTAssertEqual(parameters.value(of: speed), "1")
    }

    func testNumbersFormatShortAndReadBack() {
        XCTAssertEqual(ScriptParameters.format(2), "2")
        XCTAssertEqual(ScriptParameters.format(0.123456), "0.1235")
        XCTAssertEqual(ScriptParameters.format(127.6, integer: true), "128")
        XCTAssertEqual(ScriptParameters.numbers("1, 2 3"), [1, 2, 3])
        XCTAssertNil(ScriptParameters.numbers("1 x"))
    }
}
