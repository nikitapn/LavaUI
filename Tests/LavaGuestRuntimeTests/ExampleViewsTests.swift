import Foundation
import LavaBinaryCoding
import LavaGuestHost
import LavaGuestRuntime
import LavaUI
import XCTest

/// Verifies the compiled example `view.wasm` extensions (`Examples/JSONOverview`
/// and `Examples/SwiftTestRunner`) run cleanly inside `ViewGuest` and produce
/// valid `EmbeddedDrawFrame`s. Skips gracefully if the `.wasm` artifacts have
/// not been built yet via `Examples/*/build.sh`.
final class ExampleViewsTests: XCTestCase {
    private static let repoRoot = URL(fileURLWithPath: #filePath)
        .deletingLastPathComponent()
        .deletingLastPathComponent()
        .deletingLastPathComponent()

    func testJSONOverviewViewRendersValidAndInvalidJSON() throws {
        let wasmURL = Self.repoRoot.appendingPathComponent("Examples/JSONOverview/view.wasm")
        guard FileManager.default.fileExists(atPath: wasmURL.path) else {
            throw XCTSkip("Run Examples/JSONOverview/build.sh to build view.wasm")
        }
        let bytes = Array(try Data(contentsOf: wasmURL))
        let view = try ViewGuest(wasm: bytes, fonts: GuestFonts())
        try view.run()

        XCTAssertTrue(view.setDocument(
            path: "/workspace/sample.json",
            text: #"{"zebra": 1, "alpha": {"ok": true, "items": ["hello", null, 42]}}"#
        ))
        let validFrame = try XCTUnwrap(try view.render(width: 640, height: 480, scale: 1))
        XCTAssertGreaterThan(validFrame.commands.count, 0)
        XCTAssertGreaterThan(validFrame.glyphs.count, 0)
        XCTAssertNotNil(EmbeddedDrawFrame(
            commands: validFrame.commands,
            glyphs: validFrame.glyphs,
            imageIDs: [],
            fontIDs: Set(view.fonts.fontMap.keys)
        ))

        // Invalid JSON mid-edit renders cleanly without trapping.
        XCTAssertTrue(view.setDocument(path: "/workspace/sample.json", text: #"{"broken":"#))
        let invalidFrame = try XCTUnwrap(try view.render(width: 640, height: 480, scale: 1))
        XCTAssertGreaterThan(invalidFrame.commands.count, 0)
        XCTAssertNotNil(EmbeddedDrawFrame(
            commands: invalidFrame.commands,
            glyphs: invalidFrame.glyphs,
            imageIDs: [],
            fontIDs: Set(view.fonts.fontMap.keys)
        ))
    }

    func testSwiftTestRunnerViewHandlesChannelResetAndSnapshot() throws {
        let wasmURL = Self.repoRoot.appendingPathComponent("Examples/SwiftTestRunner/view.wasm")
        guard FileManager.default.fileExists(atPath: wasmURL.path) else {
            throw XCTSkip("Run Examples/SwiftTestRunner/build.sh to build view.wasm")
        }
        let bytes = Array(try Data(contentsOf: wasmURL))
        let view = try ViewGuest(wasm: bytes, fonts: GuestFonts())
        XCTAssertTrue(view.takesChannelEvents, "SwiftTestRunner view.wasm must export lava_channel_event")
        try view.run()

        let initial = try XCTUnwrap(try view.render(width: 720, height: 500, scale: 1))
        XCTAssertGreaterThan(initial.commands.count, 0)

        // Deliver a reset + encoded ModelToView.snapshot matching SwiftTestProtocol.
        _ = try view.deliverChannelReset()
        let snapshotBytes = try BinaryEncoder().encode(WireModelToView.snapshot(WireRunnerSnapshot(
            workspaceRoot: "/remote/SamplePkg",
            phase: "Finished: 1 passed, 1 failed",
            busy: false,
            tests: [
                WireTestEntry(id: "SampleTests.MathTests/testAdd", suite: "SampleTests.MathTests",
                              name: "testAdd", status: 2, duration: "0.001s", output: ""),
                WireTestEntry(id: "SampleTests.MathTests/testSub", suite: "SampleTests.MathTests",
                              name: "testSub", status: 3, duration: "0.003s", output: "XCTAssertEqual failed"),
            ],
            logTail: "Executed 2 tests, with 1 failure",
            error: ""
        )))
        let wantsFrame = try view.deliverChannelMessage(snapshotBytes)
        XCTAssertTrue(wantsFrame, "receiving a new RunnerSnapshot should mark the view dirty")

        let updated = try XCTUnwrap(try view.render(width: 720, height: 500, scale: 1))
        XCTAssertGreaterThan(updated.commands.count, initial.commands.count,
                             "snapshot with 2 test rows should emit more draw commands than waiting screen")
        XCTAssertNotNil(EmbeddedDrawFrame(
            commands: updated.commands,
            glyphs: updated.glyphs,
            imageIDs: [],
            fontIDs: Set(view.fonts.fontMap.keys)
        ))
    }
}

private struct WireTestEntry: Codable {
    var id: String
    var suite: String
    var name: String
    var status: UInt8
    var duration: String
    var output: String
}

private struct WireRunnerSnapshot: Codable {
    var workspaceRoot: String
    var phase: String
    var busy: Bool
    var tests: [WireTestEntry]
    var logTail: String
    var error: String
}

private enum WireModelToView: Codable {
    case snapshot(WireRunnerSnapshot)
}
