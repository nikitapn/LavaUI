import LavaBinaryCoding
import Foundation
import XCTest

final class BinaryCodingTests: XCTestCase {
    // MARK: Fixtures — the kind of thing a view and a model send

    enum Status: String, Codable, Equatable { case passed, failed, skipped }

    enum Action: Codable, Equatable {
        case run(group: String, filter: String?)
        case cancel(Int)
        case expand(paths: [String], recursive: Bool)
        case refresh
    }

    struct TestCase: Codable, Equatable {
        var name: String
        var status: Status
        var seconds: Double
        var line: Int
        var output: [UInt8]
        var tags: Set<String>
    }

    struct Snapshot: Codable, Equatable {
        var revision: UInt64
        var groups: [String: [TestCase]]
        var byLine: [Int: String]
        var selected: String?
        var progress: Float
        var nested: [[Int8]]
        var empty: Empty
        struct Empty: Codable, Equatable {}
    }

    private func roundTrip<T: Codable & Equatable>(_ value: T, file: StaticString = #filePath, line: UInt = #line) throws -> [UInt8] {
        let bytes = try BinaryEncoder().encode(value)
        XCTAssertEqual(try BinaryDecoder().decode(T.self, from: bytes), value, file: file, line: line)
        return bytes
    }

    private var snapshot: Snapshot {
        Snapshot(
            revision: 9_301,
            groups: [
                "Parser": [
                    TestCase(name: "testEmpty", status: .passed, seconds: 0.002, line: 12, output: [],
                             tags: ["fast"]),
                    TestCase(name: "testÜnicode 🟠", status: .failed, seconds: 1.5, line: -40,
                             output: Array("XCTAssertEqual failed\n".utf8), tags: ["slow", "unicode"]),
                ],
                "Lexer": [],
            ],
            byLine: [12: "testEmpty", -40: "testÜnicode 🟠"],
            selected: nil,
            progress: 0.75,
            nested: [[], [Int8.min, 0, Int8.max]],
            empty: .init())
    }

    // MARK: Round trips

    func testStructsEnumsOptionalsAndCollections() throws {
        _ = try roundTrip(snapshot)
        var selected = snapshot
        selected.selected = "Parser"
        _ = try roundTrip(selected)
        for action in [Action.run(group: "Parser", filter: nil), .run(group: "", filter: "test*"),
                       .cancel(-3), .expand(paths: ["a", "b/c"], recursive: true), .refresh] {
            _ = try roundTrip(action)
        }
        _ = try roundTrip([Action.refresh, .cancel(1)])
        _ = try roundTrip(Optional<Int>.none)
        _ = try roundTrip([Int?.some(1), nil, 3])
    }

    func testTopLevelPrimitives() throws {
        _ = try roundTrip(true)
        _ = try roundTrip("")
        _ = try roundTrip("a\u{0}b é 🟠 \u{FEFF}")
        _ = try roundTrip(Int.min)
        _ = try roundTrip(Int.max)
        _ = try roundTrip(UInt64.max)
        _ = try roundTrip(Int64.min)
        _ = try roundTrip(-0.0 as Double)
        _ = try roundTrip(Double.infinity)
        _ = try roundTrip(Float.leastNonzeroMagnitude)
        _ = try roundTrip(Double.greatestFiniteMagnitude)
        let nan = try BinaryDecoder().decode(Double.self, from: BinaryEncoder().encode(Double.nan))
        XCTAssertTrue(nan.isNaN)
    }

    /// Small numbers are a byte whatever their type; bytes are not a list of
    /// numbers.
    func testCompactness() throws {
        XCTAssertEqual(try BinaryEncoder().encode(5 as Int64).count, 4)   // version, 0 keys, tag, 1 byte
        XCTAssertEqual(try BinaryEncoder().encode(-1 as Int).count, 4)
        let megabyte = [UInt8](repeating: 0xAB, count: 1 << 20)
        let bytes = try roundTrip(megabyte)
        XCTAssertLessThan(bytes.count, megabyte.count + 8)

        // A thousand structs: field names once, not a thousand times.
        let cases = (0..<1000).map {
            TestCase(name: "test\($0)", status: .passed, seconds: Double($0) / 1000, line: $0,
                     output: [], tags: [])
        }
        let binary = try roundTrip(cases)
        let json = try JSONEncoder().encode(cases)
        XCTAssertLessThan(binary.count * 2, json.count, "binary \(binary.count), JSON \(json.count)")
    }

    // MARK: A view and a model a version apart

    struct Old: Codable, Equatable { var name: String; var count: Int }
    struct New: Codable, Equatable { var name: String; var count: Int; var note: String? }
    struct Reordered: Codable, Equatable { var count: Int; var name: String }

    func testAddedFieldsAndOrder() throws {
        let new = try BinaryEncoder().encode(New(name: "a", count: 2, note: "added"))
        XCTAssertEqual(try BinaryDecoder().decode(Old.self, from: new), Old(name: "a", count: 2))
        let old = try BinaryEncoder().encode(Old(name: "a", count: 2))
        XCTAssertEqual(try BinaryDecoder().decode(New.self, from: old), New(name: "a", count: 2, note: nil))
        XCTAssertEqual(try BinaryDecoder().decode(Reordered.self, from: old), Reordered(count: 2, name: "a"))
        // A narrower integer reads a value that fits; a wider one any.
        struct Narrow: Codable { var count: UInt8 }
        XCTAssertEqual(try BinaryDecoder().decode(Narrow.self, from: old).count, 2)
    }

    // MARK: Classes

    class Base: Codable {
        var id: Int
        init(id: Int) { self.id = id }
    }

    final class Derived: Base {
        var label: String
        init(id: Int, label: String) {
            self.label = label
            super.init(id: id)
        }
        enum Keys: CodingKey { case label }
        required init(from decoder: any Decoder) throws {
            label = try decoder.container(keyedBy: Keys.self).decode(String.self, forKey: .label)
            try super.init(from: decoder.container(keyedBy: Keys.self).superDecoder())
        }
        override func encode(to encoder: any Encoder) throws {
            var container = encoder.container(keyedBy: Keys.self)
            try container.encode(label, forKey: .label)
            try super.encode(to: container.superEncoder())
        }
    }

    func testSuperclassThroughSuperEncoder() throws {
        let bytes = try BinaryEncoder().encode(Derived(id: 7, label: "x"))
        let back = try BinaryDecoder().decode(Derived.self, from: bytes)
        XCTAssertEqual(back.id, 7)
        XCTAssertEqual(back.label, "x")
    }

    // MARK: Bad input

    func testMismatchesAreErrors() throws {
        let old = try BinaryEncoder().encode(Old(name: "a", count: 300))
        struct WrongType: Codable { var name: Int }
        XCTAssertThrowsError(try BinaryDecoder().decode(WrongType.self, from: old)) { error in
            guard case DecodingError.typeMismatch(_, let context) = error else { return XCTFail("\(error)") }
            XCTAssertEqual(context.codingPath.map(\.stringValue), ["name"])
        }
        struct Missing: Codable { var other: String }
        XCTAssertThrowsError(try BinaryDecoder().decode(Missing.self, from: old)) { error in
            guard case DecodingError.keyNotFound = error else { return XCTFail("\(error)") }
        }
        struct TooSmall: Codable { var count: UInt8 }
        XCTAssertThrowsError(try BinaryDecoder().decode(TooSmall.self, from: old))
        XCTAssertThrowsError(try BinaryDecoder().decode(Old.self, from: old + [0]))
    }

    /// Every prefix of a real message is refused, never trapped on.
    func testEveryTruncationIsAnError() throws {
        let bytes = try BinaryEncoder().encode(snapshot)
        for length in 0..<bytes.count {
            XCTAssertThrowsError(try BinaryDecoder().decode(Snapshot.self, from: bytes.prefix(length)),
                                 "a prefix of \(length) bytes")
        }
    }

    func testDepthIsBounded() throws {
        indirect enum Tree: Codable { case leaf, node([Tree]) }
        // Hand-made: 10,000 nested arrays, which would overflow a recursive
        // reader's stack if nothing bounded it.
        var bytes: [UInt8] = [1, 0]
        bytes += Array(repeating: [9, 1], count: 10_000).flatMap { $0 }
        bytes += [0]
        XCTAssertThrowsError(try BinaryDecoder().decode(Tree.self, from: bytes))
    }

    /// Random bytes and random corruptions of a real message: an error or a
    /// value, never a crash or a hang.
    func testGarbageNeverTraps() throws {
        var generator = SystemRandomNumberGenerator()
        let real = try BinaryEncoder().encode(snapshot)
        for round in 0..<20_000 {
            var bytes: [UInt8]
            if round % 2 == 0 {
                bytes = (0..<Int.random(in: 0..<64, using: &generator)).map { _ in UInt8.random(in: 0...255, using: &generator) }
                if !bytes.isEmpty { bytes[0] = 1 }
            } else {
                bytes = real
                for _ in 0..<Int.random(in: 1...4, using: &generator) {
                    bytes[Int.random(in: 0..<bytes.count, using: &generator)] = UInt8.random(in: 0...255, using: &generator)
                }
            }
            _ = try? BinaryDecoder().decode(Snapshot.self, from: bytes)
            _ = try? BinaryDecoder().decode([Action].self, from: bytes)
        }
    }
}
