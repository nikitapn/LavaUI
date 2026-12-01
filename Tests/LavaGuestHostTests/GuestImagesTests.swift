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
        XCTAssertEqual(images.imageMap.count, 1)

        // Requesting the same file again deduplicates to the same id.
        let second = try XCTUnwrap(images.registerFile(path: Array("/extension/dot.png".utf8), maxPixelSize: 0, turn: 0))
        XCTAssertEqual(second.id, first.id)

        images.release(key: Array("/extension/dot.png".utf8))
        XCTAssertTrue(images.imageMap.isEmpty)
    }

    func testResourceHostLoadsOnceAndReleasesOnReleaseAndDeinit() throws {
        let root = FileManager.default.temporaryDirectory
            .appendingPathComponent("guest-images-host-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: root) }
        try Data("stub".utf8).write(to: root.appendingPathComponent("a.png"))
        try Data("stub".utf8).write(to: root.appendingPathComponent("b.png"))

        let host = StubResourceHost()
        do {
            let images = GuestImages(extensionBundle: root.path, resourceHost: host)
            let a1 = try XCTUnwrap(images.registerFile(path: Array("/extension/a.png".utf8), maxPixelSize: 0, turn: 0))
            let a2 = try XCTUnwrap(images.registerFile(path: Array("/extension/a.png".utf8), maxPixelSize: 0, turn: 0))
            let b1 = try XCTUnwrap(images.registerFile(path: Array("/extension/b.png".utf8), maxPixelSize: 128, turn: 1))
            XCTAssertEqual(a1.id, a2.id)
            XCTAssertEqual(a1.width, 64)
            XCTAssertEqual(a1.height, 48)
            XCTAssertEqual(host.registerCalls.count, 2, "deduplicated path must register once on host")
            XCTAssertEqual(images.imageMap[a1.id]?.textureId, 100)
            XCTAssertEqual(images.imageMap[b1.id]?.textureId, 101)

            images.release(key: Array("guest-image:\(a1.id)".utf8))
            MainQueue.drain()
            XCTAssertEqual(host.releasedKeys, ["stub:100"])
        }
        // Dropping `GuestImages` releases remaining registered textures.
        MainQueue.drain()
        XCTAssertEqual(host.releasedKeys, ["stub:100", "stub:101"])
    }
}

private final class StubResourceHost: GPUResourceHost, @unchecked Sendable {
    private let lock = NSLock()
    private var nextTex: UInt32 = 100
    var registerCalls: [(path: String, maxPixelSize: UInt32, turn: ImageTurn)] = []
    var releasedKeys: [String] = []

    func registerFont(path: String, pixelSize26_6: UInt32, faceIndex: UInt32, rasterFlags: UInt32) -> UInt32? { nil }

    func registerImage(path: String, maxPixelSize: UInt32, turn: ImageTurn) -> UIImage? {
        lock.withLock {
            registerCalls.append((path, maxPixelSize, turn))
            let id = nextTex
            nextTex += 1
            return UIImage(path: path, cacheKey: "stub:\(id)", textureId: id, pixelWidth: 64, pixelHeight: 48)
        }
    }

    func registerImageAsync(
        path: String, maxPixelSize: UInt32, turn: ImageTurn,
        completion: @escaping @Sendable (UIImage?) -> Void
    ) {
        completion(registerImage(path: path, maxPixelSize: maxPixelSize, turn: turn))
    }

    func registerImage(data: [UInt8], maxPixelSize: UInt32) -> UIImage? { nil }

    func uploadPixels(_ pixels: UnsafeRawBufferPointer, width: UInt32, height: UInt32,
                      stride: UInt32, format: PixelFormat) -> UIImage? { nil }

    func releaseImage(key: String) {
        lock.withLock { releasedKeys.append(key) }
    }
}
