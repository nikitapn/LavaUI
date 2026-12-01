// Native checks for SwiftTestDiscovery: `./check-discovery.sh`. Plain
// `swiftc`, no XCTest, so it runs without building the guest SDK.

var failures = 0
func expect(_ source: String, _ expected: [DiscoveredTest], _ what: String, line: Int = #line) {
    let got = discoverSwiftTests(in: source)
    if got != expected {
        failures += 1
        print("FAIL \(what) (line \(line))\n  expected \(expected)\n  got      \(got)")
    }
}

expect("""
import XCTest

final class ParserTests: XCTestCase {
    func testEmpty() {}
    func testWith(_ x: Int) {}
    static func testStatic() {}
    class func testClass() {}
    func helper() {}
    private func testPrivate() throws {
        func testNested() {}
    }
}
""", [
    DiscoveredTest(line: 3, name: "ParserTests/testEmpty", swiftTesting: false),
    DiscoveredTest(line: 8, name: "ParserTests/testPrivate", swiftTesting: false),
], "XCTest methods: no parameters, not static, not nested")

expect("""
import Testing

@Test func topLevel() {}

@Suite struct Math {
    @Test("adds", arguments: [1, 2]) func add(_ x: Int) {}
    @Testing.Test
    func label(value: Int, _ other: String) async throws {}
    func notATest() {}
    struct Inner {
        @Test func deep() {}
    }
}

extension Math.Inner {
    @Test func extended() {}
}
""", [
    DiscoveredTest(line: 2, name: "topLevel()", swiftTesting: true),
    DiscoveredTest(line: 5, name: "Math/add(_:)", swiftTesting: true),
    DiscoveredTest(line: 6, name: "Math/label(value:_:)", swiftTesting: true),
    DiscoveredTest(line: 10, name: "Math/Inner/deep()", swiftTesting: true),
    DiscoveredTest(line: 15, name: "Math/Inner/extended()", swiftTesting: true),
], "Swift Testing: labels, nesting, extensions")

expect(#"""
final class Tricky: XCTestCase {
    // func testInComment() {}
    /* func testInBlock() { /* nested */ } */
    let text = "func testInString() { \(value("}")) }"
    let raw = #"func testRaw() { "# + #"}"#
    let block = """
        func testMultiline() {
        }
        """
    func testAfterStrings() {
        let closure = { (x: Int) -> Int in x }
        _ = closure
    }
    var computed: Int { 0 }
    func `testBackticked`() {}
}
"""#, [
    DiscoveredTest(line: 9, name: "Tricky/testAfterStrings", swiftTesting: false),
    DiscoveredTest(line: 14, name: "Tricky/testBackticked", swiftTesting: false),
], "comments, strings and braces inside them are skipped")

expect("""
protocol Testable {
    func testRequirement()
}
class Plain {
    func testNotXCTest() {}
}
final class Generic<T>: XCTestCase where T: Equatable {
    func testInGeneric() {}
}
func make(_ handler: @escaping (Int) -> Void, flag: Bool) {}
final class After: XCTestCase {
    func testAfterArrow() {}
}
""", [
    DiscoveredTest(line: 7, name: "Generic/testInGeneric", swiftTesting: false),
    DiscoveredTest(line: 11, name: "After/testAfterArrow", swiftTesting: false),
], "protocols, non-XCTest classes, generics, closure types")

expect("""
extension Later {
    func testBeforeTheClass() {}
}
final class Later: XCTestCase {
    func testInClass() {}
}
extension Later {
    func testInExtension() {}
}
extension Unknown {
    func testElsewhere() {}
}
""", [
    DiscoveredTest(line: 1, name: "Later/testBeforeTheClass", swiftTesting: false),
    DiscoveredTest(line: 4, name: "Later/testInClass", swiftTesting: false),
    DiscoveredTest(line: 7, name: "Later/testInExtension", swiftTesting: false),
], "extensions of an XCTestCase subclass in the same file")

print(failures == 0 ? "discovery: all checks passed" : "discovery: \(failures) failed")
if failures > 0 { fatalError() }
