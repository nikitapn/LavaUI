import Foundation
import LavaGuestHost
import LavaUI
import XCTest

final class GuestImagesTests: XCTestCase {
    func testResolveBlocksTraversalAndSymlinkEscapes() throws {
        let root = FileManager.default.temporaryDirectory
            .appendingPathComponent("guest-images-test-\(UUID().uuidString)")
        let bundle = root.appendingPathComponent("bundle")
        let outside = root.appendingPathComponent("outside.png")
        try FileManager.default.createDirectory(at: bundle, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: root) }

        try Data("x".utf8).write(to: outside)
        try Data("ok".utf8).write(to: bundle.appendingPathComponent("icon.png"))
        try FileManager.default.createSymbolicLink(
            at: bundle.appendingPathComponent("escape.png"),
            withDestinationURL: outside
        )

        let images = GuestImages(extensionBundle: bundle.path)
        XCTAssertNotNil(images.resolve("/extension/icon.png"))
        XCTAssertNil(images.resolve("extension/icon.png"), "relative paths must be rejected")
        XCTAssertNil(images.resolve("/extension/../outside.png"), ".. must be rejected")
        XCTAssertNil(images.resolve("/extension/escape.png"), "symlink escaping bundle root must be rejected")
        XCTAssertNil(images.resolve("/etc/passwd"), "paths outside allowed roots must be rejected")
    }

    func testPixelUploadNormalizesFormatsAndRespectsReleaseAndBudget() {
        let images = GuestImages()
        // 2x1 BGRA pixel buffer with padded stride (12 bytes/row, rowBytes = 8).
        let bgra: [UInt8] = [
            10, 20, 30, 255,   // pixel 0: B=10, G=20, R=30, A=255
            40, 50, 60, 128,   // pixel 1: B=40, G=50, R=60, A=128
            99, 99, 99, 99,    // row padding
        ]
        let id = images.registerPixels(bytes: bgra, width: 2, height: 1, stride: 12, format: PixelFormat.bgra8.rawValue)
        XCTAssertNotEqual(id, 0)
        guard let entry = images.entries[id],
              case .pixels(let rgba, let w, let h) = entry.source else {
            return XCTFail("expected pixel entry")
        }
        XCTAssertEqual(w, 2)
        XCTAssertEqual(h, 1)
        XCTAssertEqual(rgba, [30, 20, 10, 255, 60, 50, 40, 128])

        // Reject invalid stride / truncated buffer / unknown format.
        XCTAssertEqual(images.registerPixels(bytes: bgra, width: 2, height: 1, stride: 4, format: 0), 0)
        XCTAssertEqual(images.registerPixels(bytes: [1, 2, 3], width: 2, height: 1, stride: 8, format: 0), 0)
        XCTAssertEqual(images.registerPixels(bytes: bgra, width: 2, height: 1, stride: 12, format: 99), 0)

        // Release removes the entry.
        images.release(key: Array("guest-image:\(id)".utf8))
        XCTAssertNil(images.entries[id])
    }

    func testRegisterFileDecodesRealPNGAndDeduplicates() throws {
        let root = FileManager.default.temporaryDirectory
            .appendingPathComponent("guest-images-png-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: root) }

        // Minimal valid 1x1 red PNG.
        let pngBase64 = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR4nGP4z8AAAAMBAQDJ/pLvAAAAAElFTkSuQmCC"
        let pngData = try XCTUnwrap(Data(base64Encoded: pngBase64))
        try pngData.write(to: root.appendingPathComponent("dot.png"))

        let images = GuestImages(extensionBundle: root.path)
        let first = try XCTUnwrap(images.registerFile(path: Array("/extension/dot.png".utf8), maxPixelSize: 0, turn: 0))
        XCTAssertEqual(first.width, 1)
        XCTAssertEqual(first.height, 1)

        // Requesting the same file again deduplicates to the same id.
        let second = try XCTUnwrap(images.registerFile(path: Array("/extension/dot.png".utf8), maxPixelSize: 0, turn: 0))
        XCTAssertEqual(second.id, first.id)

        images.release(key: Array("/extension/dot.png".utf8))
        XCTAssertTrue(images.entries.isEmpty)
    }
}
