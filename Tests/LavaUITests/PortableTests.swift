import Foundation
import XCTest

@testable import LavaUI

/// `Portable.swift` stands in for Foundation in the files an extension guest
/// builds. Each helper is checked against the Foundation call it replaced.
final class PortableTests: XCTestCase {
    func testFixedMatchesPrintf() {
        let values: [Double] = [
            0, -0.0, 0.5, 1.5, 2.5, -2.5, 0.05, 0.125, 1.005, 12.345, -12.345, 99.95, 999.999,
            1_234_567.891, -0.04, 0.004, 3.14159, 1e-9, 123_456_789.5,
        ]
        for value in values {
            for digits in 0...3 {
                let expected = String(format: "%.\(digits)f", value)
                let fixed = NumberFormat.fixed(value, digits: digits)
                // printf rounds the binary value exactly; the stand-in rounds
                // the scaled double. They may differ by one in the last place
                // on a value that is a tie only in decimal.
                if fixed != expected {
                    let a = Double(fixed)!, b = Double(expected)!
                    var unit = 1.0
                    for _ in 0..<digits { unit /= 10 }
                    XCTAssertEqual(a, b, accuracy: unit * 1.01, "\(value) to \(digits)")
                }
            }
        }
        XCTAssertEqual(NumberFormat.fixed(Float(0.25), digits: 2), "0.25")
        XCTAssertEqual(NumberFormat.fixed(-0.001, digits: 2), String(format: "%.2f", -0.001))
    }

    func testHexMatchesPrintf() {
        for value in [0, 9, 10, 15, 16, 255, 0x1F600, 0x10FFFF] {
            XCTAssertEqual(NumberFormat.hex(value, width: 2), String(format: "%02X", value))
            XCTAssertEqual(NumberFormat.hex(value, width: 4), String(format: "%04X", value))
        }
        XCTAssertEqual(Color(r: 1, g: 0.5, b: 0).hex, "#FF8000")
        XCTAssertEqual(Color(r: 1, g: 0.5, b: 0, a: 0.5).hex, "#FF800080")
    }

    func testPadded() {
        // What `%5@` and `%-5@` mean; swift-corelibs-foundation ignores the
        // width on `%@`, so the probe's report never had its name column.
        XCTAssertEqual(NumberFormat.padded("ab", to: 5), "   ab")
        XCTAssertEqual(NumberFormat.padded("ab", to: -5), "ab   ")
        XCTAssertEqual(NumberFormat.padded("abcdef", to: 3), "abcdef")
    }

    func testPathsMatchNSString() {
        let bases = ["", "/", "/usr", "/usr/", "/usr//", "rel", "rel/"]
        let components = ["fonts", "/fonts", "a/b", ""]
        for base in bases {
            for component in components {
                // The same file: swift-corelibs-foundation keeps doubled and
                // trailing slashes ("/usr//fonts"), which the kernel ignores.
                XCTAssertEqual(
                    Self.normalized(FilePath.join(base, component)),
                    Self.normalized((base as NSString).appendingPathComponent(component)),
                    "\(base) + \(component)"
                )
            }
        }
        var paths = ["", "/", "a", "/a/b.ttf", "/a/b/", "a//b"]
        #if !os(macOS)
        // Darwin's answer is "/", corelibs' and ours the empty string.
        paths.append("//")
        #endif
        for path in paths {
            XCTAssertEqual(FilePath.lastComponent(path), (path as NSString).lastPathComponent, path)
        }
        XCTAssertTrue(FilePath.exists("/"))
        XCTAssertFalse(FilePath.exists("/nonexistent/\(UUID())"))
    }

    private static func normalized(_ path: String) -> String {
        let absolute = path.hasPrefix("/")
        let parts = path.split(separator: "/").joined(separator: "/")
        return absolute ? "/" + parts : parts
    }

    func testTrimmingMatchesCharacterSets() {
        for text in ["", "  ", " a b ", "\ta\t", "\na\n", " \n a \n ", "x", "\u{00A0}a\u{2003}"] {
            XCTAssertEqual(text.trimmingSpaces(), text.trimmingCharacters(in: .whitespaces), text.debugDescription)
            XCTAssertEqual(
                text.trimmingWhitespace(), text.trimmingCharacters(in: .whitespacesAndNewlines),
                text.debugDescription
            )
        }
    }

    func testByteSearchMatchesRangeOf() {
        let text = "café one\ntwo one\n\nthree é"
        for needle in ["one", "two one", "é", "three é", "", "missing", "\n\n"] {
            var start = text.startIndex
            while true {
                let expected = needle.isEmpty ? nil : text.range(of: needle, range: start..<text.endIndex)
                let found = text.firstRange(ofBytes: needle, from: start)
                if needle.isEmpty {
                    XCTAssertEqual(found, start..<start)
                    break
                }
                XCTAssertEqual(found, expected, needle)
                guard let found else { break }
                start = found.upperBound
            }
        }
    }

    func testStandardErrorAndEnvironment() {
        StandardError.write("")
        setenv("LAVAUI_PORTABLE_TEST", "yes", 1)
        XCTAssertEqual(ProcessEnvironment.value("LAVAUI_PORTABLE_TEST"), "yes")
        XCTAssertNil(ProcessEnvironment.value("LAVAUI_PORTABLE_TEST_UNSET_\(UInt32.random(in: 0...UInt32.max))"))
    }
}
