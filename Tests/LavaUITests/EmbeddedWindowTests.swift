import CxxCanvas
@testable import LavaUI
import XCTest

/// An extension's view kept between frames: state survives, and input goes
/// through LavaUI's own walks to the view's handlers.
final class EmbeddedWindowTests: XCTestCase {
    private func glyphs(_ frame: (commands: [UInt8], glyphs: [UInt8])) -> Int { frame.glyphs.count / 16 }

    private func commands(_ frame: (commands: [UInt8], glyphs: [UInt8])) -> [canvas.DrawCommand] {
        frame.commands.withUnsafeBytes { buffer in
            stride(from: 0, to: buffer.count, by: 32).map {
                buffer.loadUnaligned(fromByteOffset: $0, as: canvas.DrawCommand.self)
            }
        }
    }

    private func fixture() throws -> (Editor, UIFont) {
        let editor = try XCTUnwrap(Editor.openClient())
        let font = try XCTUnwrap(UIFont(path: LavaResources.root + "/fonts/Figtree-Regular.ttf", pixelSize: 14))
        return (editor, font)
    }

    func testStateSurvivesAndClicksReachTheView() throws {
        let (editor, font) = try fixture()
        final class Clicks { var count = 0 }
        let clicks = Clicks()
        struct Counter: View {
            let clicks: Clicks
            @State private var count = 0
            var body: some View {
                VStack {
                    Text("\(count)", onClick: {
                        count += 1
                        clicks.count += 1
                    })
                }
            }
        }
        let window = EmbeddedWindow(editor: editor, font: font, scope: WindowScope(label: "counter")) {
            Counter(clicks: clicks)
        }
        XCTAssertTrue(window.needsFrame)
        XCTAssertEqual(glyphs(window.frame(width: 200, height: 100, scale: 1)), 1, "\"0\"")
        XCTAssertFalse(window.needsFrame)

        for _ in 0..<10 {
            window.handle(.press(x: 3, y: 8, button: 0, mods: 0))
            window.handle(.release(x: 3, y: 8, button: 0))
            XCTAssertTrue(window.needsFrame)
            _ = window.frame(width: 200, height: 100, scale: 1)
        }
        XCTAssertEqual(clicks.count, 10)
        XCTAssertEqual(glyphs(window.frame(width: 200, height: 100, scale: 1)), 2, "\"10\": the state was kept")

        // A press nowhere near the text does nothing.
        window.handle(.press(x: 150, y: 80, button: 0, mods: 0))
        XCTAssertEqual(clicks.count, 10)
        let frame = window.frame(width: 200, height: 100, scale: 1)
        XCTAssertNotNil(EmbeddedDrawFrame(commands: frame.commands, glyphs: frame.glyphs, imageIDs: []))
    }

    func testTypingGoesToTheFocusedField() throws {
        let (editor, font) = try fixture()
        final class Box { var text = "" }
        let box = Box()
        struct Form: View {
            let box: Box
            @State private var text = ""
            var body: some View {
                TextField(text: Binding(get: { text }, set: { text = $0; box.text = $0 }))
                    .frame(width: .pt(180))
            }
        }
        let window = EmbeddedWindow(editor: editor, font: font, scope: WindowScope(label: "form")) { Form(box: box) }
        _ = window.frame(width: 200, height: 60, scale: 1)

        // Unfocused, typing goes nowhere.
        window.handle(.text("x"))
        XCTAssertEqual(box.text, "")

        window.handle(.focus(true))
        window.handle(.press(x: 20, y: 10, button: 0, mods: 0))
        window.handle(.release(x: 20, y: 10, button: 0))
        _ = window.frame(width: 200, height: 60, scale: 1)
        for character in "hi!" { window.handle(.text(character)) }
        window.handle(.key(code: KeyCode.backspace, mods: 0, isPress: true, isRepeat: false))
        XCTAssertEqual(box.text, "hi")
        XCTAssertTrue(window.needsFrame)
        XCTAssertGreaterThanOrEqual(glyphs(window.frame(width: 200, height: 60, scale: 1)), 2)

        // The tab losing the keyboard takes the field's focus with it.
        window.handle(.focus(false))
        window.handle(.text("z"))
        XCTAssertEqual(box.text, "hi")
    }

    func testTheWheelScrollsByTheProducersOffset() throws {
        let (editor, font) = try fixture()
        let window = EmbeddedWindow(editor: editor, font: font, scope: WindowScope(label: "scroll")) {
            ScrollView(.vertical, showsIndicator: false) {
                VStack(spacing: 0) {
                    ForEach(0..<20, id: \.self) { index in
                        Canvas(width: .pct(100), height: .pt(40)) { list, box in
                            list.rect(x: box.x, y: box.y, w: box.w, h: box.h, color: index == 0 ? .red : .blue)
                        }.flexShrink(0)
                    }
                }
            }
        }
        func firstRow() -> Float? {
            commands(window.frame(width: 100, height: 100, scale: 1))
                .first { $0.kind == DrawKind.rect.rawValue }?.y
        }
        XCTAssertEqual(firstRow(), 0)
        window.handle(.wheel(x: 50, y: 50, dx: 0, dy: -1, mods: 0))
        XCTAssertTrue(window.needsFrame)
        // One notch is 72 px: row 0 (40 px) is culled, row 1 is the first drawn.
        XCTAssertEqual(firstRow(), 40 - EmbeddedWindow.pixelsPerNotch, "one notch down")
        for _ in 0..<100 { window.handle(.wheel(x: 50, y: 50, dx: 0, dy: -1, mods: 0)) }
        let rows = commands(window.frame(width: 100, height: 100, scale: 1)).filter { $0.kind == DrawKind.rect.rawValue }
        XCTAssertEqual(rows.last.map { $0.y + $0.h }, 100, "clamped at the end")
    }

    /// No renderer tints a flat frame: the hovered node's tint is drawn into
    /// it, and goes when the pointer does.
    func testTheHoveredNodeIsTintedInTheFrame() throws {
        let (editor, font) = try fixture()
        let window = EmbeddedWindow(editor: editor, font: font, scope: WindowScope(label: "hover")) {
            VStack { Text("row", onClick: {}) }
        }
        let plain = commands(window.frame(width: 200, height: 100, scale: 1)).count
        window.handle(.move(x: 150, y: 80))
        XCTAssertFalse(window.needsFrame, "nothing hovered, nothing to draw")
        window.handle(.move(x: 3, y: 8))
        XCTAssertTrue(window.needsFrame)
        let hovered = commands(window.frame(width: 200, height: 100, scale: 1))
        XCTAssertEqual(hovered.count, plain + 1)
        window.handle(.move(x: 4, y: 8))
        XCTAssertFalse(window.needsFrame, "the same node, the same frame")
        window.handle(.leave)
        XCTAssertTrue(window.needsFrame)
        XCTAssertEqual(commands(window.frame(width: 200, height: 100, scale: 1)).count, plain)
    }
}
