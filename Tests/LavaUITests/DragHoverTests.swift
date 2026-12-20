import CxxCanvas
import Synchronization
import XCTest

@testable import LavaUI

/// Nothing lights up under a pointer that is carrying something. Hover tints
/// are the renderer's, so the only lever the client has is to leave them out
/// of the frames it draws while a drag gesture is running.
final class DragHoverTests: XCTestCase {
    private func hoverTints() throws -> [UInt32] {
        let editor = try XCTUnwrap(Editor.openClient(width: 200, height: 60))
        _ = FontStore.bootstrap(assetsRoot: LavaResources.root, pixelSize: 16, into: editor)
        let host = LayoutHost()
        host.setRoot(
            VStack(width: .pt(200), height: .pt(60), alignment: .start) {
                Text("row").hoverBackground(Color(r: 0.3, g: 0.3, b: 0.3))
            }
        )
        _ = host.calculateLayout(width: 200, height: 60)
        let root = try XCTUnwrap(host.rootNode)
        let list = DrawList(editor: editor)
        list.clear()
        list.emitTree(root, viewportW: 200, viewportH: 60)
        return (0..<list.commandCount).compactMap { list.emitted(at: $0) }
            .filter { $0.kind == .endNode }
            .map(\.color)
    }

    func testHoverTintsAreLeftOutWhileADragRuns() throws {
        XCTAssertTrue(try hoverTints().contains { $0 != 0 }, "a row that hovers, to begin with")

        let id = NodeID.generate()
        DragGestureRouter.register(id, DragGestureEntry(minimumDistance: 1) { _ in })
        defer { DragGestureRouter.unregisterAll(ids: [id]) }
        DragGestureRouter.press(source: id, x: 0, y: 0)
        XCTAssertTrue(DragGestureRouter.move(x: 20, y: 0, captured: false))
        XCTAssertEqual(try hoverTints().filter { $0 != 0 }, [])

        XCTAssertTrue(DragGestureRouter.release(x: 20, y: 0))
        XCTAssertTrue(try hoverTints().contains { $0 != 0 }, "and back once it ends")
    }

    /// A window that loses the pointer without a release must not leave the
    /// press owning the cursor, and a running gesture still hears `.ended`.
    func testPointerLeaveCancelsAPressAndEndsAGesture() {
        let id = NodeID.generate()
        let phases = Mutex<[(DragGesturePhase, Float)]>([])
        DragGestureRouter.register(id, DragGestureEntry(minimumDistance: 4) { value in
            phases.withLock { $0.append((value.phase, value.x)) }
        })
        defer { DragGestureRouter.unregisterAll(ids: [id]) }

        DragGestureRouter.press(source: id, x: 0, y: 0)
        XCTAssertEqual(DragGestureRouter.cursorOwner, id)
        DragGestureRouter.cancel()
        XCTAssertNil(DragGestureRouter.cursorOwner)
        XCTAssertFalse(DragGestureRouter.move(x: 20, y: 0, captured: false), "the press is gone")
        XCTAssertTrue(phases.withLock { $0.isEmpty })

        DragGestureRouter.press(source: id, x: 0, y: 0)
        XCTAssertTrue(DragGestureRouter.move(x: 10, y: 0, captured: false))
        XCTAssertTrue(DragGestureRouter.move(x: 30, y: 0, captured: false))
        DragGestureRouter.cancel()
        XCTAssertNil(DragGestureRouter.cursorOwner)
        XCTAssertFalse(DragGestureRouter.isActive)
        XCTAssertFalse(DragGestureRouter.release(x: 30, y: 0), "nothing left to release")
        let seen = phases.withLock { $0 }
        XCTAssertEqual(seen.map(\.0), [.began, .changed, .ended])
        XCTAssertEqual(seen.last?.1, 30, "ended where the pointer was last seen")
    }

    func testHoverTintsAreLeftOutWhileAScrollbarThumbIsHeld() throws {
        ScrollbarDrag.begin(NodeID.generate(), axis: .vertical)
        XCTAssertEqual(try hoverTints().filter { $0 != 0 }, [])
        ScrollbarDrag.end()
        XCTAssertTrue(try hoverTints().contains { $0 != 0 })
    }
}

final class FileDialogArgumentTests: XCTestCase {
    func testTheExplorerIsAskedWhatZenityWas() {
        let args = FileDialog.explorerArguments(
            FileDialog.Request(
                mode: .save, title: "Export",
                filters: [FileDialog.Filter(name: "PNG", extensions: ["png"])],
                defaultName: "shot.png"
            ),
            output: "/tmp/o", start: "/home/me", parent: 42
        )
        XCTAssertEqual(args, [
            "--choose=save", "--title=Export", "--output=/tmp/o", "--parent=42",
            "--filter=PNG|png", "--filter=All files|", "--filename=shot.png", "/home/me",
        ])
    }
}
