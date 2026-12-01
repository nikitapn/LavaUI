import XCTest

@testable import LavaGuestHost
import LavaUI

/// A guest's font calls answered with the engine's own faces: the same
/// answers `UIFont` gets natively, and nothing outside the allowed roots.
final class GuestFontsTests: XCTestCase {
    private let regular = "/lavaui/fonts/Figtree-Regular.ttf"
    private var nativeRegular: String { LavaResources.root + "/fonts/Figtree-Regular.ttf" }

    private func bytes(_ text: String) -> [UInt8] { Array(text.utf8) }

    func testPathsStayInsideTheRoots() {
        let fonts = GuestFonts(resources: "/opt/lava", systemFonts: ["/usr/share/fonts"])
        XCTAssertEqual(fonts.resolve("/lavaui/fonts/A.ttf"), "/opt/lava/fonts/A.ttf")
        XCTAssertEqual(fonts.resolve("/lavaui//fonts/A.ttf"), "/opt/lava/fonts/A.ttf")
        XCTAssertEqual(fonts.resolve("/usr/share/fonts/TTF/A.ttf"), "/usr/share/fonts/TTF/A.ttf")
        for refused in [
            "/lavaui", "/lavaui/", "/lavaui/../etc/passwd", "/lavaui/fonts/./A.ttf", "lavaui/fonts/A.ttf",
            "/etc/passwd", "/usr/share/fontsX/A.ttf", "/usr/share/fonts/../../../etc/shadow", "/lavauix/A.ttf",
            "/lavaui/fonts/A.ttf\0extra",
        ] {
            XCTAssertNil(fonts.resolve(refused), refused)
        }
        XCTAssertNil(fonts.guestPath(of: "/opt/lava/fonts/A.ttf\0extra"))
    }

    func testOffersTheChainAsTheGuestNamesIt() {
        let fonts = GuestFonts(resources: "/opt/lava", systemFonts: ["/usr/share/fonts"], fallbacks: [
            "/opt/lava/fonts/NotoSansSymbols2-Regular.ttf",
            "/home/someone/.fonts/Private.ttf",          // not nameable: left out
            "/usr/share/fonts/TTF/DejaVuSans.ttf",
            "/opt/lava/fonts/NotoSansSymbols2-Regular.ttf", // once
        ])
        XCTAssertEqual(fonts.fallbacks, [
            "/opt/lava/fonts/NotoSansSymbols2-Regular.ttf", "/usr/share/fonts/TTF/DejaVuSans.ttf",
        ])
        let offered = fonts.fallbackPaths().map { String(decoding: $0, as: UTF8.self) }
        XCTAssertEqual(offered, ["/lavaui/fonts/NotoSansSymbols2-Regular.ttf", "/usr/share/fonts/TTF/DejaVuSans.ttf"])
        // What is offered opens as what it was.
        XCTAssertEqual(offered.compactMap(fonts.resolve), fonts.fallbacks)
        XCTAssertNil(fonts.guestPath(of: "/opt/lava/../etc/passwd"))
        XCTAssertNil(fonts.guestPath(of: "/opt/lavaX/fonts/A.ttf"))
    }

    func testOffersTheViewportFaceOnlyWhenTheGuestCanNameIt() throws {
        let face = GuestFonts.Face(path: "/opt/lava/fonts/Figtree-Regular.ttf", size26_6: 15 * 64, faceIndex: 0, raster: 2)
        let offered = try XCTUnwrap(GuestFonts(resources: "/opt/lava", viewport: face).viewportFace())
        XCTAssertEqual(String(decoding: offered.path, as: UTF8.self), "/lavaui/fonts/Figtree-Regular.ttf")
        XCTAssertEqual(offered.params, [15 * 64, 0, 2])
        let elsewhere = GuestFonts.Face(path: "/home/someone/.fonts/Mine.ttf", size26_6: 15 * 64)
        XCTAssertNil(GuestFonts(resources: "/opt/lava", viewport: elsewhere).viewportFace())
        XCTAssertNil(GuestFonts().viewportFace())
    }

    func testTheDefaultChainStartsWithLavaUIsSymbols() {
        let offered = GuestFonts().fallbackPaths().map { String(decoding: $0, as: UTF8.self) }
        XCTAssertEqual(offered.first, "/lavaui/fonts/NotoSansSymbols2-Regular.ttf")
    }

    func testRefusesWhatItCannotOpen() {
        let fonts = GuestFonts()
        XCTAssertEqual(fonts.load(path: bytes("/etc/hostname"), size26_6: 14 * 64, faceIndex: 0, raster: 0), -1)
        XCTAssertEqual(fonts.load(path: bytes("/lavaui/fonts/Missing.ttf"), size26_6: 14 * 64, faceIndex: 0,
                                  raster: 0), -1)
        XCTAssertEqual(fonts.load(path: bytes(regular), size26_6: 0, faceIndex: 0, raster: 0), -1)
        XCTAssertEqual(fonts.load(path: [0xFF, 0xFE], size26_6: 14 * 64, faceIndex: 0, raster: 0), -1)
        XCTAssertEqual(fonts.measure(7, bytes("x"), availWidth: 0, mode: 0), [0, 0, 0, 0])
        XCTAssertEqual(fonts.shape(-1, bytes("x")), [])
        XCTAssertEqual(fonts.register(path: bytes(regular), size26_6: 14 * 64, faceIndex: 0, raster: 0x100), 0)
    }

    func testAnswersAsUIFontDoes() throws {
        let fonts = GuestFonts()
        let handle = fonts.load(path: bytes(regular), size26_6: 14 * 64, faceIndex: 0, raster: 0)
        XCTAssertGreaterThanOrEqual(handle, 0)
        let native = try XCTUnwrap(UIFont(path: nativeRegular, pixelSize: 14))

        XCTAssertEqual(fonts.digest(handle).map { String(decoding: $0, as: UTF8.self) }, native.contentDigest)
        XCTAssertNil(fonts.digest(99))

        let text = "ParserTests — 2 of 3 passed, ✓ office"
        let m = fonts.measure(handle, bytes(text), availWidth: 0, mode: 0)
        XCTAssertEqual(m[0], native.measure(text).width)
        XCTAssertEqual(m[1], native.measure(text).height)
        XCTAssertEqual(m[2], native.ascent)
        XCTAssertEqual(m[3], native.descent)

        let wrapped = fonts.measure(handle, bytes(text), availWidth: 80, mode: 2)
        let nativeWrapped = native.measure(text, availWidth: 80, mode: 2)
        XCTAssertEqual(wrapped[0], nativeWrapped.width)
        XCTAssertEqual(wrapped[1], nativeWrapped.height)
        XCTAssertGreaterThan(wrapped[1], m[1])

        // Shaped: real glyph ids, byte clusters, and the advances add up to
        // the measured width.
        let words = fonts.shape(handle, bytes("office"))
        XCTAssertEqual(words.count % 5, 0)
        let advances = stride(from: 4, to: words.count, by: 5).map { Float(bitPattern: words[$0]) }
        XCTAssertEqual(advances.reduce(0, +), native.measure("office").width, accuracy: 0.001)
        XCTAssertNotEqual(words[0], UInt32(Character("o").asciiValue!), "glyph ids, not characters")

        // The engine rebuilds wrapped lines: runs of spaces collapse.
        let lines = fonts.wrap(handle, bytes("one   two three four five six"), availWidth: 60)
            .map { String(decoding: $0, as: UTF8.self) }
        XCTAssertGreaterThan(lines.count, 1)
        XCTAssertEqual(lines.joined(separator: " "), "one two three four five six")
    }

    func testFeaturesAndTracking() {
        let fonts = GuestFonts()
        let handle = fonts.load(path: bytes(regular), size26_6: 14 * 64, faceIndex: 0, raster: 0)
        let before = fonts.measure(handle, bytes("12:00"), availWidth: 0, mode: 0)[0]
        XCTAssertEqual(fonts.setFeatures(handle, bytes("tnum")), 0)
        fonts.setTracking(handle, 2)
        let after = fonts.measure(handle, bytes("12:00"), availWidth: 0, mode: 0)[0]
        XCTAssertGreaterThan(after, before)
    }

    func testTheFontMap() {
        let fonts = GuestFonts()
        let bold = bytes("/lavaui/fonts/Figtree-Bold.ttf")
        let first = fonts.register(path: bold, size26_6: 14 * 64, faceIndex: 0, raster: 0)
        XCTAssertEqual(first, 1)
        XCTAssertEqual(fonts.register(path: bold, size26_6: 14 * 64, faceIndex: 0, raster: 0), 1, "the same face")
        XCTAssertEqual(fonts.register(path: bold, size26_6: 16 * 64, faceIndex: 0, raster: 0), 2)
        XCTAssertEqual(fonts.register(path: bytes("/lavaui/fonts/Nope.ttf"), size26_6: 896, faceIndex: 0, raster: 0), 0)
        XCTAssertEqual(fonts.fontMap.keys.sorted(), [1, 2])
        XCTAssertEqual(fonts.fontMap[2]?.pixelSize, 16)
    }
}
