#if os(macOS)
import AppKit

/// Dragging files on macOS, both ways: what the compositor does for a client
/// on Linux, done by AppKit.
///
/// Out: `DragBridge.startFileDrag` becomes a dragging session, with the chip
/// drawn once by the engine as its picture. In: GLFW's view hears a drop and
/// nothing before it, so the rest of a drag's visit — where it is, that it
/// left, what it may do here — is answered on its behalf.
@MainActor
enum CocoaDrags {
    /// What the drag over one of our windows asks of a drop, by the modifiers
    /// held and by what its source allows.
    private(set) static var operation: DropOperation?

    nonisolated static func fillBridge() {
        DragBridge.startFileDrag = { paths, chip, offsetX, offsetY, window in
            MainActor.assumeIsolated {
                start(paths, chip: chip, offset: (offsetX, offsetY), from: WindowID(raw: window))
            }
        }
        // AppKit carries a drag on the left button.
        DragBridge.buttons = [PointerButton.left]
        DropBridge.operation = { MainActor.assumeIsolated { operation } }
    }

    // MARK: - Out

    private static let source = Source()

    private static func start(
        _ paths: [String], chip: DragChipImage?, offset: (x: Float, y: Float), from id: WindowID
    ) -> Bool {
        // The button is up when the frame came late; a session begun now would
        // hang on a pointer nobody is pressing.
        guard NSEvent.pressedMouseButtons & 1 != 0, let editor = LavaApp.editor,
              let window = CocoaWindows.window(id), let view = window.contentView,
              let event = CocoaWindows.lastPointerEvent, event.window === window
        else { return false }

        let pointer = view.convert(event.locationInWindow, from: nil)
        let items = paths.enumerated().map { index, path in
            let item = NSDraggingItem(pasteboardWriter: NSURL(fileURLWithPath: path))
            // One picture for all of them, as the chip says how many there are.
            var picture: NSImage?
            if index == 0, let chip { picture = image(of: chip, scale: window.backingScaleFactor, editor: editor) }
            let size = picture?.size ?? NSSize(width: 1, height: 1)
            // The offset goes down from the pointer; the view's y goes up.
            item.setDraggingFrame(
                NSRect(x: pointer.x + CGFloat(offset.x), y: pointer.y - CGFloat(offset.y) - size.height,
                       width: size.width, height: size.height),
                contents: picture)
            return item
        }
        let session = view.beginDraggingSession(with: items, event: event, source: source)
        session.draggingFormation = .none
        session.animatesToStartingPositionsOnCancelOrFail = true
        // AppKit has the pointer from here and keeps the release, which the
        // tree is waiting for to end the press.
        editor.releasePointer(x: Float(pointer.x), y: Float(view.bounds.height - pointer.y), window: id)
        return true
    }

    private final class Source: NSObject, NSDraggingSource {
        func draggingSession(
            _ session: NSDraggingSession, sourceOperationMaskFor context: NSDraggingContext
        ) -> NSDragOperation {
            // As Finder offers its own: it moves on the same disk and copies
            // to another, unless Option or Command says which.
            [.copy, .move, .generic, .link]
        }
    }

    static func image(of chip: DragChipImage, scale: CGFloat, editor: Editor) -> NSImage? {
        guard let picture = editor.render(chip, scale: Float(scale)),
              let data = CGDataProvider(data: Data(picture.rgba) as CFData),
              let space = CGColorSpace(name: CGColorSpace.sRGB),
              let bitmap = CGImage(
                width: picture.width, height: picture.height, bitsPerComponent: 8, bitsPerPixel: 32,
                bytesPerRow: picture.width * 4, space: space,
                bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue),
                provider: data, decode: nil, shouldInterpolate: false, intent: .defaultIntent)
        else { return nil }
        return NSImage(cgImage: bitmap, size: NSSize(width: Int(chip.width), height: Int(chip.height)))
    }

    // MARK: - In

    private static var answering = false

    /// Adds to GLFW's view what it leaves out of `NSDraggingDestination`.
    static func answer(for view: NSView) {
        guard !answering, let type = object_getClass(view) else { return }
        answering = true
        let over: @convention(block) (NSView, any NSDraggingInfo) -> UInt = { view, info in
            MainActor.assumeIsolated { moved(over: view, info).rawValue }
        }
        let left: @convention(block) (NSView, (any NSDraggingInfo)?) -> Void = { view, _ in
            MainActor.assumeIsolated { exited(view) }
        }
        for selector in [#selector(NSView.draggingEntered), #selector(NSView.draggingUpdated)] {
            class_replaceMethod(type, selector, imp_implementationWithBlock(over), "Q@:@")
        }
        class_replaceMethod(type, #selector(NSView.draggingExited), imp_implementationWithBlock(left), "v@:@")
    }

    private static func moved(over view: NSView, _ info: any NSDraggingInfo) -> NSDragOperation {
        guard let window = view.window, let id = CocoaWindows.id(of: window), let editor = LavaApp.editor
        else { return [] }
        let point = view.convert(info.draggingLocation, from: nil)
        let answer = resolve(info.draggingSourceOperationMask)
        operation = answer.asks
        editor.postInputEvent(
            InputEvent(kind: .dragOver, x: Float(point.x), y: Float(view.bounds.height - point.y), button: 0),
            window: id)
        // Drawn from in here: a drag of our own keeps the loop waiting in
        // AppKit until it is dropped. AppKit asks again while the pointer
        // rests, which is what opens a folder it rests on.
        LavaApp.turnWhileWaiting()
        return DropRouter.isOverTarget ? answer.shows : []
    }

    private static func exited(_ view: NSView) {
        guard let window = view.window, let id = CocoaWindows.id(of: window), let editor = LavaApp.editor
        else { return }
        editor.postInputEvent(InputEvent(kind: .dragLeave, x: 0, y: 0, button: 0), window: id)
        LavaApp.turnWhileWaiting()
    }

    /// What a drop is to do, and what the pointer says of it. AppKit has cut
    /// `allowed` down to the modifiers held: Option leaves copy, Command leaves
    /// the source's plain operation, and neither leaves the choice to us.
    static func resolve(_ allowed: NSDragOperation) -> (asks: DropOperation?, shows: NSDragOperation) {
        let moves = allowed.contains(.generic) || allowed.contains(.move)
        if allowed.contains(.copy) {
            // No badge while it is open: whether it copies depends on the
            // disk, which the target knows.
            return moves ? (nil, allowed.contains(.generic) ? .generic : .move) : (.copy, .copy)
        }
        if moves { return (.move, allowed.contains(.move) ? .move : .generic) }
        return (nil, [])
    }
}
#endif
