import LavaBinaryCoding
import LavaJSONStream
import XCTest

/// The streaming parser reads what the whole-document parser reads, however
/// the document is cut, and skips and collects what it is told to.
final class JSONStreamParserTests: XCTestCase {
    private let documents = [
        #"{"a": 1, "b": [true, false, null], "c": {"d": "e", "f": []}, "g": {}}"#,
        #"[{"directory": "/w/out", "command": "g++ -DX=\"1\" -c a.cc", "file": "../a.cc"}, {"file": "b.cc"}]"#,
        #"  [ -0.5e+3 , 12 , 0 , 1E2 , -7 ]  "#,
        #""escapes: \" \\ \/ \b \f \n \r \t é 中 😀""#,
        #"{"nested": [[[[{"deep": [1, [2, [3]]]}]]]]}"#,
        "42",
        "null",
        #"{"ü": "ñ", "": ""}"#,
    ]

    // MARK: Equivalence

    func testEveryCutReadsTheSameAsTheWholeDocumentParser() throws {
        var random = SystemRandomNumberGenerator()
        for document in documents {
            let bytes = Array(document.utf8)
            let expected = try XCTUnwrap(JSONValue.parse(bytes), document)
            XCTAssertEqual(try rebuild([bytes]), expected, "whole: \(document)")
            XCTAssertEqual(try rebuild(bytes.map { [$0] }), expected, "a byte at a time: \(document)")
            for _ in 0..<20 {
                var pieces: [[UInt8]] = []
                var index = 0
                while index < bytes.count {
                    let length = Int.random(in: 0...7, using: &random)
                    pieces.append(Array(bytes[index..<min(bytes.count, index + length)]))
                    index += length
                }
                XCTAssertEqual(try rebuild(pieces), expected, "cut \(pieces.map(\.count)): \(document)")
            }
        }
    }

    func testSurrogatesSplitAcrossPiecesAndAloneAreDecodedLikeUTF8() throws {
        XCTAssertEqual(try strings([Array(#""\ud83d"#.utf8), Array(#"\ude00""#.utf8)]), ["😀"])
        XCTAssertEqual(try strings([Array(#""a\ud83dz""#.utf8)]), ["a\u{FFFD}z"], "a high half alone")
        XCTAssertEqual(try strings([Array(#""\ude00""#.utf8)]), ["\u{FFFD}"], "a low half alone")
        XCTAssertEqual(try strings([Array(#""\ud83d\n""#.utf8)]), ["\u{FFFD}\n"], "a high half before another escape")
    }

    func testATopLevelNumberCutInTwoEndsAtFinish() throws {
        var events: [JSONStreamEvent] = []
        var parser = JSONStreamParser()
        try parser.feed(Array("12".utf8)) { event, _ in events.append(event); return .proceed }
        try parser.feed(Array("34".utf8)) { event, _ in events.append(event); return .proceed }
        XCTAssertEqual(events, [])
        try parser.finish { event, _ in events.append(event); return .proceed }
        XCTAssertEqual(events, [.number(1234)])
    }

    func testAByteOrderMarkIsSkipped() throws {
        XCTAssertEqual(try rebuild([[0xEF, 0xBB, 0xBF] + Array("[1]".utf8)]), .array([.number(1)]))
    }

    // MARK: Depth, skipping and collecting

    func testDepthCountsTheContainerAnEventOpensOrCloses() throws {
        var seen: [String] = []
        try JSONStreamParser.parse(Array(#"[{"k": [1]}, 2]"#.utf8)) { event, depth in
            seen.append("\(event)@\(depth)")
            return .proceed
        }
        XCTAssertEqual(seen, ["beginArray@1", "beginObject@2", "key(\"k\")@2", "beginArray@3", "number(1.0)@3",
                              "endArray@3", "endObject@2", "number(2.0)@1", "endArray@1"])
    }

    func testCollectingTheEntriesOfAListHandsEachOverWhole() throws {
        let bytes = Array(documents[1].utf8)
        var entries: [JSONValue] = []
        var other: [JSONStreamEvent] = []
        var parser = JSONStreamParser()
        let handle: (JSONStreamEvent, Int) -> JSONStreamParser.Control = { event, depth in
            if event == .beginObject, depth == 2 { return .collect }
            if case .value(let entry) = event {
                XCTAssertEqual(depth, 2)
                entries.append(entry)
            } else {
                other.append(event)
            }
            return .proceed
        }
        for byte in bytes { try parser.feed([byte], handle) }
        try parser.finish(handle)
        guard case .array(let expected)? = JSONValue.parse(bytes) else { return XCTFail("fixture") }
        XCTAssertEqual(entries, expected)
        XCTAssertEqual(other, [.beginArray, .endArray], "and nothing of the entries but them")
        XCTAssertEqual(entries.first?["command"]?.string, #"g++ -DX="1" -c a.cc"#)
    }

    func testSkippingAMemberReportsNothingOfItsValue() throws {
        let document = #"{"skip": {"a": ["x\"]}", {"b": [1, 2]}], "c": "é"}, "keep": 1, "s": "drop\"me", "t": true}"#
        var events: [JSONStreamEvent] = []
        try JSONStreamParser.parse(Array(document.utf8)) { event, _ in
            events.append(event)
            if event == .key("skip") || event == .key("s") { return .skip }
            return .proceed
        }
        XCTAssertEqual(events, [.beginObject, .key("skip"), .key("keep"), .number(1), .key("s"), .key("t"), .bool(true),
                                .endObject])
    }

    func testSkippingAContainerAtItsBeginEndsWithIt() throws {
        var events: [JSONStreamEvent] = []
        try JSONStreamParser.parse(Array(#"[[1, [2]], 3, {"x": 4}]"#.utf8)) { event, depth in
            events.append(event)
            return depth == 2 && (event == .beginArray || event == .beginObject) ? .skip : .proceed
        }
        XCTAssertEqual(events, [.beginArray, .beginArray, .number(3), .beginObject, .endArray])
    }

    func testCollectingAMemberGivesItsValueEvenWhenItIsNotAContainer() throws {
        var events: [JSONStreamEvent] = []
        try JSONStreamParser.parse(Array(#"{"n": 5, "o": {"p": [1, {"q": null}]}, "z": 0}"#.utf8)) { event, _ in
            events.append(event)
            return event == .key("n") || event == .key("o") ? .collect : .proceed
        }
        var depths: [Int] = []
        try JSONStreamParser.parse(Array(#"{"n": 5, "o": {"p": [1]}, "a": [[2]]}"#.utf8)) { event, depth in
            if case .value = event { depths.append(depth) }
            if event == .key("n") || event == .key("o") { return .collect }
            return event == .beginArray && depth == 3 ? .collect : .proceed
        }
        XCTAssertEqual(depths, [1, 1, 3], "a value comes back at the depth of the event that asked, container or not")
        XCTAssertEqual(events, [
            .beginObject,
            .key("n"), .value(.number(5)),
            .key("o"), .value(.object(["p": .array([.number(1), .object(["q": .null])])])),
            .key("z"), .number(0),
            .endObject,
        ])
    }

    // MARK: Errors and limits

    func testWhatIsNotJSONIsRefusedWithWhereItWent() {
        let bad: [(String, String)] = [
            ("[1, 2,]", "a comma before the end of a container"),
            (#"{"a" 1}"#, "a colon is missing after a member name"),
            (#"{"a": 1,}"#, "a comma before the end of a container"),
            ("[1 2]", "a comma is missing"),
            ("[01]", "not a number"),
            ("[1.]", "not a number"),
            ("[-]", "not a number"),
            ("[+1]", "not a value"),
            ("[1] [2]", "something after the document"),
            ("[1],", "something after the document"),
            ("[1] x", "something after the document"),
            ("[tru]", "not a value"),
            ("[\"a\u{01}\"]", "a control character inside a string"),
            (#"["\x"]"#, "an unknown escape"),
            (#"["\u12g4"]"#, #"a \u escape needs four hex digits"#),
            ("[1}", "a } where none belongs"),
            ("{1: 2}", "a member name must be a string"),
            ("[\"open", "the document ends inside a value"),
            ("[1", "the document ends inside a container"),
            ("", "the document is empty"),
            ("   ", "the document is empty"),
        ]
        for (document, reason) in bad {
            for pieces in [[Array(document.utf8)], Array(document.utf8).map { [$0] }] {
                XCTAssertThrowsError(try rebuild(pieces), document) { error in
                    XCTAssertEqual((error as? JSONStreamError)?.reason, reason, document)
                }
            }
        }
        XCTAssertThrowsError(try rebuild([Array("[1,".utf8), Array(" ]".utf8)])) { error in
            XCTAssertEqual((error as? JSONStreamError)?.offset, 4, "counted across pieces")
        }
    }

    func testDepthAndStringLimitsHold() {
        XCTAssertThrowsError(try JSONStreamParser.parse(Array("[[[[1]]]]".utf8), maximumDepth: 3) { _, _ in .proceed }) {
            XCTAssertEqual(($0 as? JSONStreamError)?.reason, "nested deeper than 3")
        }
        XCTAssertNoThrow(try JSONStreamParser.parse(Array("[[[1]]]".utf8), maximumDepth: 3) { _, _ in .proceed })
        let long = "[\"" + String(repeating: "x", count: 100) + "\"]"
        XCTAssertThrowsError(try JSONStreamParser.parse(Array(long.utf8), maximumStringBytes: 99) { _, _ in .proceed }) {
            XCTAssertEqual(($0 as? JSONStreamError)?.reason, "a string is longer than 99 bytes")
        }
        XCTAssertNoThrow(try JSONStreamParser.parse(Array(long.utf8), maximumStringBytes: 99) { event, _ in
            event == .beginArray ? .skip : .proceed
        }, "a skipped string is not kept, so it is not limited")
    }

    func testAnErrorFromTheHandlerStopsTheParse() {
        struct Enough: Error {}
        var seen = 0
        XCTAssertThrowsError(try JSONStreamParser.parse(Array("[1, 2, 3]".utf8)) { event, _ in
            if case .number = event { seen += 1; if seen == 2 { throw Enough() } }
            return .proceed
        }) { XCTAssertTrue($0 is Enough) }
        XCTAssertEqual(seen, 2)
    }

    // MARK: Helpers

    /// The document the events describe, rebuilt as a `JSONValue`.
    private func rebuild(_ pieces: [[UInt8]]) throws -> JSONValue? {
        var stack: [(JSONValue, String?)] = []
        var key: String?
        var result: JSONValue?
        func add(_ value: JSONValue) {
            guard let (container, containerKey) = stack.popLast() else { result = value; return }
            switch container {
            case .array(var items): items.append(value); stack.append((.array(items), containerKey))
            case .object(var members): members[key ?? ""] = value; stack.append((.object(members), containerKey))
            default: break
            }
            key = nil
        }
        let handle: (JSONStreamEvent, Int) -> JSONStreamParser.Control = { event, _ in
            switch event {
            case .beginObject: stack.append((.object([:]), key)); key = nil
            case .beginArray: stack.append((.array([]), key)); key = nil
            case .endObject, .endArray:
                let (value, outerKey) = stack.removeLast()
                key = outerKey
                add(value)
            case .key(let name): key = name
            case .string(let text): add(.string(text))
            case .number(let number): add(.number(number))
            case .bool(let flag): add(.bool(flag))
            case .null: add(.null)
            case .value(let value): add(value)
            }
            return .proceed
        }
        var parser = JSONStreamParser()
        for piece in pieces { try parser.feed(piece, handle) }
        try parser.finish(handle)
        return result
    }

    private func strings(_ pieces: [[UInt8]]) throws -> [String] {
        var found: [String] = []
        var parser = JSONStreamParser()
        let handle: (JSONStreamEvent, Int) -> JSONStreamParser.Control = { event, _ in
            if case .string(let text) = event { found.append(text) }
            return .proceed
        }
        for piece in pieces { try parser.feed(piece, handle) }
        try parser.finish(handle)
        return found
    }
}
