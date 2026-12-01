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

    func testALazyListsRowsDrawTheirWholeContent() throws {
        // The Swift Test Runner's list: thousands of rows, each an icon, a
        // name, a spacer and a button, mounted lazily. The cells are built
        // from the layout pass, and drew no text at all until they mounted
        // in the environment the list was configured in: the window's face
        // reaches the view through `.font`, not `FontStore.default`.
        let (editor, font) = try fixture()
        struct Item: Identifiable { let id: String }
        struct Rows: View {
            let items = (0..<2000).map { Item(id: "t\($0)") }
            var body: some View {
                VStack(spacing: 8) {
                    Text("Header")
                    ScrollView(.vertical) {
                        LazyVStack(items, rowHeight: 30, spacing: 4) { item in
                            HStack(height: .pt(30), alignment: .center, spacing: 8) {
                                Text("o", lineLimit: 1)
                                Text(item.id, lineLimit: 1).flexShrink(1)
                                Spacer()
                                Button("Run") {}
                            }
                        }
                    }
                    .flexGrow(1)
                }
            }
        }
        let window = EmbeddedWindow(editor: editor, font: font, scope: WindowScope(label: "lazy")) { Rows() }
        let frame = window.frame(width: 600, height: 200, scale: 1)
        // "Header" plus, per visible row, "o", "tN" and "Run": well over a
        // row's icon alone.
        let drawn = glyphs(frame)
        XCTAssertGreaterThan(drawn, 6 + 4 * (1 + 2 + 3), "drew \(drawn) glyphs")
    }

    func testDraggingEmbeddedScrollbarMountsRowsAndKeepsOffsetOnRelease() throws {
        let (editor, font) = try fixture()
        let position = ScrollPosition()
        let window = EmbeddedWindow(editor: editor, font: font, scope: WindowScope(label: "thumb")) {
            ScrollView(.vertical, position: position) {
                LazyVStack(Array(0..<2000), rowHeight: 30) { row in
                    Text("Row \(row)")
                }
            }
        }
        _ = window.frame(width: 400, height: 200, scale: 1)
        window.handle(.press(x: 397, y: 5, button: 0, mods: 0))
        window.handle(.move(x: 397, y: 150))
        let dragged = window.frame(width: 400, height: 200, scale: 1)
        XCTAssertGreaterThan(position.offset, 30000)
        XCTAssertGreaterThan(glyphs(dragged), 0)
        window.handle(.release(x: 397, y: 150, button: 0))
        let offset = position.offset
        _ = window.frame(width: 400, height: 200, scale: 1)
        XCTAssertEqual(position.offset, offset)
        window.handle(.wheel(x: 50, y: 50, dx: 0, dy: 1, mods: 0))
        XCTAssertEqual(position.offset, offset - EmbeddedWindow.pixelsPerNotch)
    }

    func testAListThatShrinksUnderItsOffsetIsScrolledBackToIt() throws {
        // Scrolled far down a long list, then filtered to two rows: they
        // are drawn, not left above an empty viewport.
        let (editor, font) = try fixture()
        final class Filter { var count = 2000 }
        let filter = Filter()
        struct Item: Identifiable { let id: String }
        struct Rows: View {
            let filter: Filter
            var body: some View {
                ScrollView(.vertical) {
                    LazyVStack((0..<filter.count).map { Item(id: "r\($0)") }, rowHeight: 30) { item in
                        Text(item.id)
                    }
                }
            }
        }
        let window = EmbeddedWindow(editor: editor, font: font, scope: WindowScope(label: "shrink")) {
            Rows(filter: filter)
        }
        _ = window.frame(width: 400, height: 200, scale: 1)
        for _ in 0..<20 { window.handle(.wheel(x: 50, y: 50, dx: 0, dy: -10, mods: 0)) }
        _ = window.frame(width: 400, height: 200, scale: 1)
        filter.count = 2
        WindowScope.withCurrent(window.scopeForTesting) { ViewInvalidation.markGlobalsChanged() }
        XCTAssertEqual(glyphs(window.frame(width: 400, height: 200, scale: 1)), 4, "\"r0\" and \"r1\"")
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

    func testButtonClicksHoverAndDragCancel() throws {
        let (editor, font) = try fixture()
        final class Counter { var presses = 0 }
        let counter = Counter()
        let window = EmbeddedWindow(editor: editor, font: font, scope: WindowScope(label: "button")) {
            VStack {
                Button("Go") { counter.presses += 1 }
            }
        }
        let plain = commands(window.frame(width: 200, height: 100, scale: 1)).count

        // Hovering a Button lights its hover tint.
        window.handle(.move(x: 12, y: 12))
        XCTAssertTrue(window.needsFrame)
        let hoveredFrame = window.frame(width: 200, height: 100, scale: 1)
        let hoveredCommands = commands(hoveredFrame)
        XCTAssertEqual(hoveredCommands.count, plain + 1)

        // Pressing (holding) the Button replaces the hover tint with its press tint.
        window.handle(.press(x: 12, y: 12, button: 0, mods: 0))
        XCTAssertTrue(window.needsFrame)
        let pressedFrame = window.frame(width: 200, height: 100, scale: 1)
        let pressedCommands = commands(pressedFrame)
        XCTAssertEqual(pressedCommands.count, plain + 1)
        XCTAssertNotEqual(pressedCommands.last?.color, hoveredCommands.last?.color,
                          "held Button should draw its press tint instead of hover tint")

        // Releasing on the Button fires its action and restores the hover tint.
        window.handle(.release(x: 12, y: 12, button: 0))
        XCTAssertEqual(counter.presses, 1)
        let releasedCommands = commands(window.frame(width: 200, height: 100, scale: 1))
        XCTAssertEqual(releasedCommands.last?.color, hoveredCommands.last?.color)

        // Pressing on the Button and dragging off removes the press tint and cancels on release.
        window.handle(.press(x: 12, y: 12, button: 0, mods: 0))
        _ = window.frame(width: 200, height: 100, scale: 1)
        window.handle(.move(x: 180, y: 80))
        XCTAssertEqual(commands(window.frame(width: 200, height: 100, scale: 1)).count, plain,
                       "dragging off a held Button removes its press tint")
        window.handle(.release(x: 180, y: 80, button: 0))
        XCTAssertEqual(counter.presses, 1, "dragging off cancels a Button")

        // Leaving while holding a Button cancels it without firing.
        window.handle(.press(x: 12, y: 12, button: 0, mods: 0))
        window.handle(.leave)
        XCTAssertEqual(counter.presses, 1, "leaving while holding a Button cancels it")

        // A synthetic press/release without a prior move still fires.
        _ = window.frame(width: 200, height: 100, scale: 1)
        window.handle(.press(x: 12, y: 12, button: 0, mods: 0))
        window.handle(.release(x: 12, y: 12, button: 0))
        XCTAssertEqual(counter.presses, 2)
    }

    func testOverlaysEmitAndDismissWithEscape() throws {
        let (editor, font) = try fixture()
        final class Box { var picked = 0 }
        let box = Box()
        struct PopoverDemo: View {
            let box: Box
            @State private var open = false
            var body: some View {
                VStack {
                    Text("Open", onClick: { open = true })
                        .overlay(isPresented: $open) {
                            Text("PopupItem", onClick: {
                                box.picked += 1
                                open = false
                            })
                        }
                }
            }
        }
        let window = EmbeddedWindow(editor: editor, font: font, scope: WindowScope(label: "overlay")) {
            PopoverDemo(box: box)
        }
        let closedGlyphs = glyphs(window.frame(width: 200, height: 120, scale: 1))
        XCTAssertEqual(closedGlyphs, 4, "\"Open\"")

        // Click "Open": overlay content is now laid out and emitted.
        window.handle(.press(x: 8, y: 8, button: 0, mods: 0))
        window.handle(.release(x: 8, y: 8, button: 0))
        let openFrame = window.frame(width: 200, height: 120, scale: 1)
        XCTAssertEqual(glyphs(openFrame), 4 + 9, "\"Open\" + \"PopupItem\"")
        XCTAssertNotNil(EmbeddedDrawFrame(commands: openFrame.commands, glyphs: openFrame.glyphs, imageIDs: []))

        // Escape dismisses the overlay and stops emitting it.
        window.handle(.key(code: KeyCode.escape, mods: 0, isPress: true, isRepeat: false))
        XCTAssertTrue(window.needsFrame)
        XCTAssertEqual(glyphs(window.frame(width: 200, height: 120, scale: 1)), 4)
    }

    func testWheelUpdatesHoverUnderStationaryPointer() throws {
        let (editor, font) = try fixture()
        final class HoverLog { var hovered: [Int] = [] }
        let log = HoverLog()
        let window = EmbeddedWindow(editor: editor, font: font, scope: WindowScope(label: "wheel-hover")) {
            ScrollView(.vertical, showsIndicator: false) {
                VStack(spacing: 0) {
                    ForEach(0..<10, id: \.self) { index in
                        Text("Row \(index)", onClick: {})
                            .onHover { if $0 { log.hovered.append(index) } }
                            .frame(width: .pct(100), height: .pt(40))
                            .flexShrink(0)
                    }
                }
            }
        }
        _ = window.frame(width: 120, height: 100, scale: 1)
        window.handle(.move(x: 20, y: 10))
        XCTAssertEqual(log.hovered, [0])

        // Scrolling down one notch (72 px) moves row 2 under (20, 10).
        window.handle(.wheel(x: 20, y: 10, dx: 0, dy: -1, mods: 0))
        XCTAssertEqual(log.hovered, [0, 2])
    }

    func testKeyReleaseReachesFocusedHandler() throws {
        let (editor, font) = try fixture()
        final class KeyLog {
            var presses: [Int32] = []
            var releases: [Int32] = []
        }
        let log = KeyLog()
        let focusID = NodeID.generate()
        let window = EmbeddedWindow(editor: editor, font: font, scope: WindowScope(label: "key-release")) {
            Canvas(label: "Target", width: .pt(100), height: .pt(40), onGesture: { gesture in
                if gesture.phase == .began {
                    FocusManager.focus(
                        focusID,
                        onKey: { log.presses.append($0.key); return true },
                        onKeyRelease: { log.releases.append($0.key) },
                        onChar: { _ in false }
                    )
                }
            }, focusID: focusID) { _, _ in }
        }
        _ = window.frame(width: 120, height: 60, scale: 1)
        window.handle(.press(x: 10, y: 10, button: 0, mods: 0))
        window.handle(.release(x: 10, y: 10, button: 0))
        window.handle(.key(code: KeyCode.a, mods: 0, isPress: true, isRepeat: false))
        window.handle(.key(code: KeyCode.a, mods: 0, isPress: false, isRepeat: false))
        XCTAssertEqual(log.presses, [KeyCode.a])
        XCTAssertEqual(log.releases, [KeyCode.a])
    }
}
