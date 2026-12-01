import Foundation
@testable import LavaGuestRuntime
import LavaGuestHost
import LavaUI
import WAT
import XCTest

/// A view guest is someone else's code. These are guests that misbehave on
/// purpose: each is stopped within its deadline or at its ceiling, says
/// why, and stays stopped — never hangs the caller, never runs on.
final class ViewGuestLimitsTests: XCTestCase {
    /// Short deadlines and a small ceiling, so the tests are quick.
    private let limits = ViewGuest.Limits(callSeconds: 0.2, startSeconds: 0.3, memoryBytes: 16 << 20,
                                          tableElements: 1000)

    /// A module with the exports a view has; `start` and `frame` are the
    /// bodies of `lava_start` and `lava_frame`.
    private func module(start: String = "(i32.const 0)", frame: String = "(i32.const 0)",
                        memoryPages: Int = 1, extra: String = "") throws -> [UInt8] {
        try wat2wasm("""
            (module
              (memory (export "memory") \(memoryPages))
              \(extra)
              (func (export "lava_start") (result i32) \(start))
              (func (export "lava_frame") (param f32 f32 f32) (result i32) \(frame))
            )
            """)
    }

    private func timed<T>(_ body: () throws -> T) rethrows -> (T, Double) {
        let start = Date()
        let value = try body()
        return (value, Date().timeIntervalSince(start))
    }

    private func failure(_ body: () throws -> Any?) -> ViewGuest.Failure? {
        do {
            _ = try body()
            return nil
        } catch {
            return error as? ViewGuest.Failure
        }
    }

    func testAWellBehavedGuestRuns() throws {
        let guest = try ViewGuest(wasm: try module(), limits: limits)
        try guest.run()
        for _ in 0..<50 { XCTAssertNil(try guest.render(width: 100, height: 100, scale: 1)) }
        XCTAssertNil(guest.stopped)
    }

    func testAFrameThatNeverReturnsIsStopped() throws {
        // Draws its first frame, then never returns from the next.
        let guest = try ViewGuest(
            wasm: try module(frame: """
                (if (global.get $drawn) (then (loop $forever (br $forever))))
                (global.set $drawn (i32.const 1))
                (i32.const 0)
                """, extra: "(global $drawn (mut i32) (i32.const 0))"),
            limits: limits)
        try guest.run()
        XCTAssertNil(try guest.render(width: 100, height: 100, scale: 1))
        let (stopped, seconds) = timed { failure { try guest.render(width: 100, height: 100, scale: 1) } }
        XCTAssertEqual(stopped, .timedOut(seconds: 0.2))
        XCTAssertLessThan(seconds, 1.0, "stopped near its deadline, not after it")
        XCTAssertGreaterThanOrEqual(seconds, 0.19)

        // Stopped for good, and at once: no second wait.
        let (again, retry) = timed { failure { try guest.render(width: 100, height: 100, scale: 1) } }
        XCTAssertEqual(again, .timedOut(seconds: 0.2))
        XCTAssertLessThan(retry, 0.05)
        XCTAssertEqual(guest.stopped, .timedOut(seconds: 0.2))
    }

    func testTheFirstFrameHasTheStartDeadline() throws {
        // Where most of a guest's code first runs, and is compiled.
        let guest = try ViewGuest(wasm: try module(frame: "(loop $forever (br $forever)) (i32.const 0)"),
                                  limits: limits)
        try guest.run()
        let (stopped, seconds) = timed { failure { try guest.render(width: 100, height: 100, scale: 1) } }
        XCTAssertEqual(stopped, .timedOut(seconds: 0.3))
        XCTAssertGreaterThanOrEqual(seconds, 0.29)
        XCTAssertLessThan(seconds, 1.0)
    }

    func testAStartThatNeverReturnsIsStoppedAtTheStartDeadline() throws {
        let guest = try ViewGuest(wasm: try module(start: "(loop $forever (br $forever)) (i32.const 0)"),
                                  limits: limits)
        let (stopped, seconds) = timed { failure { try guest.run() } }
        XCTAssertEqual(stopped, .timedOut(seconds: 0.3))
        XCTAssertLessThan(seconds, 1.0)
    }

    func testGrowingPastTheCeilingIsRefusedAndStops() throws {
        // 32 MiB more than the one page it has: past the 16 MiB ceiling. A
        // refused growth returns -1, and a guest's allocator traps on it.
        let grow = "(if (i32.eq (memory.grow (i32.const 512)) (i32.const -1)) (then unreachable)) (i32.const 0)"
        let guest = try ViewGuest(wasm: try module(frame: grow), limits: limits)
        try guest.run()
        XCTAssertEqual(failure { try guest.render(width: 100, height: 100, scale: 1) },
                       .outOfMemory(limitBytes: 16 << 20))
        XCTAssertEqual(guest.stopped, .outOfMemory(limitBytes: 16 << 20))
    }

    func testGrowingWithinTheCeilingIsAllowed() throws {
        let grow = "(if (i32.eq (memory.grow (i32.const 64)) (i32.const -1)) (then unreachable)) (i32.const 0)"
        let guest = try ViewGuest(wasm: try module(frame: grow), limits: limits)
        try guest.run()
        XCTAssertNil(try guest.render(width: 100, height: 100, scale: 1), "4 MiB more: fine")
    }

    func testAModuleThatStartsPastTheCeilingIsRefused() throws {
        // 32 MiB declared up front.
        let wasm = try module(memoryPages: 512)
        XCTAssertThrowsError(try ViewGuest(wasm: wasm, limits: limits))
    }

    func testRunawayRecursionTrapsWithoutTakingTheHostDown() throws {
        let guest = try ViewGuest(
            wasm: try module(frame: "(call $deeper) (i32.const 0)", extra: "(func $deeper (call $deeper))"),
            limits: limits)
        try guest.run()
        guard case .trapped = failure({ try guest.render(width: 100, height: 100, scale: 1) }) else {
            return XCTFail("expected a trap")
        }
        XCTAssertNotNil(guest.stopped)
    }

    func testEachGuestHasItsOwnDeadline() throws {
        // A stopped guest does not stop another.
        let stuck = try ViewGuest(wasm: try module(frame: "(loop $forever (br $forever)) (i32.const 0)"),
                                  limits: limits)
        let fine = try ViewGuest(wasm: try module(), limits: limits)
        try stuck.run()
        try fine.run()
        XCTAssertNotNil(failure { try stuck.render(width: 10, height: 10, scale: 1) })
        XCTAssertNil(try fine.render(width: 10, height: 10, scale: 1))
        XCTAssertNil(fine.stopped)
    }

    func testMultiScalarTextMarksContinuationFlag() throws {
        // Guest records the last (code, flags) seen by lava_input: returns 1
        // only when it receives the final scalar (flags == 0) after seeing a
        // leading scalar with flags == 1.
        let wat = """
        (module
          (memory (export "memory") 1)
          (global $sawContinuation (mut i32) (i32.const 0))
          (func (export "lava_start") (result i32) (i32.const 0))
          (func (export "lava_frame") (param f32 f32 f32) (result i32) (i32.const 0))
          (func (export "lava_input")
            (param $kind i32) (param f32) (param f32) (param f32) (param f32)
            (param $code i32) (param $mods i32) (param $flags i32) (result i32)
            (if (i32.eq (local.get $kind) (i32.const 6))
              (then
                (if (i32.eq (local.get $flags) (i32.const 1))
                  (then
                    (global.set $sawContinuation (i32.const 1))
                    (return (i32.const 0))))
                (if (i32.and (i32.eq (local.get $flags) (i32.const 0))
                             (i32.eq (global.get $sawContinuation) (i32.const 1)))
                  (then
                    (global.set $sawContinuation (i32.const 0))
                    (return (i32.const 1))))))
            (i32.const 0)))
        """
        let guest = try ViewGuest(wasm: try wat2wasm(wat), limits: limits)
        try guest.run()
        // Single-scalar ASCII: flags == 0, sawContinuation == 0 -> returns false.
        XCTAssertFalse(try guest.input(.text("a")))
        // Multi-scalar combining character ("e" + U+0301): first sends flags=1, second flags=0 -> true!
        let combined: Character = "e\u{0301}"
        XCTAssertEqual(combined.unicodeScalars.count, 2)
        XCTAssertTrue(try guest.input(.text(combined)))
    }

    func testGuestCanRegisterAndReleaseBundleImage() throws {
        let root = FileManager.default.temporaryDirectory
            .appendingPathComponent("view-guest-img-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: root) }
        let pngBase64 = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR4nGP4z8AAAAMBAQDJ/pLvAAAAAElFTkSuQmCC"
        try XCTUnwrap(Data(base64Encoded: pngBase64)).write(to: root.appendingPathComponent("dot.png"))

        // Guest registers `/extension/dot.png` via `resource_register_image`,
        // verifies it got a non-zero id and 1x1 size, then releases it on frame.
        let wat = """
        (module
          (import "lava_ui_v1" "resource_register_image"
            (func $reg (param i32 i32 i32 i32 i32) (result i32)))
          (import "lava_ui_v1" "resource_release_image"
            (func $release (param i32 i32)))
          (memory (export "memory") 1)
          (data (i32.const 0) "/extension/dot.png")
          (data (i32.const 32) "guest-image:1")
          (func (export "lava_start") (result i32)
            (local $id i32)
            (local.set $id (call $reg (i32.const 0) (i32.const 18) (i32.const 0) (i32.const 0) (i32.const 64)))
            (if (i32.eq (local.get $id) (i32.const 0)) (then (return (i32.const 1))))
            (if (f32.ne (f32.load (i32.const 64)) (f32.const 1.0)) (then (return (i32.const 2))))
            (if (f32.ne (f32.load (i32.const 68)) (f32.const 1.0)) (then (return (i32.const 3))))
            (i32.const 0))
          (func (export "lava_frame") (param f32 f32 f32) (result i32)
            (call $release (i32.const 32) (i32.const 13))
            (i32.const 0)))
        """
        let guest = try ViewGuest(
            wasm: try wat2wasm(wat),
            images: GuestImages(extensionBundle: root.path),
            limits: limits
        )
        try guest.run()
        XCTAssertEqual(guest.images.imageMap.count, 1)
        XCTAssertEqual(guest.images.imageMap[1]?.pixelWidth, 1)
        XCTAssertEqual(guest.images.imageMap[1]?.pixelHeight, 1)
        _ = try guest.render(width: 10, height: 10, scale: 1)
        XCTAssertTrue(guest.images.imageMap.isEmpty, "resource_release_image should release the entry")
    }
}
