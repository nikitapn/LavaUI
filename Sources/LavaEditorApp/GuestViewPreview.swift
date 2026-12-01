import Foundation
import LavaGuestHost
import LavaGuestRuntime
import LavaUI

/// A `viewSurface` extension in a tab: its LavaUI view runs in a WASM store
/// inside the editor (ADR 004) and lays itself out at the tab's size; the
/// editor validates each frame and replays it, as it does a native
/// extension's surface.
///
/// The guest runs on a queue of its own, one call at a time — an instance is
/// single-threaded, and the editor's loop must not wait on the interpreter.
/// All other state is the UI loop's. A change of the editor's face starts
/// the guest again: its slot 0 is that face (`font_viewport`), and a guest
/// that has laid out with one face cannot be told it is another.
final class GuestViewPreview: @unchecked Sendable {
    /// What a frame is laid out for.
    private struct Request: Equatable {
        var width: Float
        var height: Float
        var scale: Float
        var face: GuestFonts.Face
        /// The editor's theme, which the view draws in; a change reaches a
        /// running guest without a restart.
        var theme: Theme
        /// Which text of the document; the text itself travels beside.
        var documentGeneration: Int
    }

    /// The document the view previews, as the editor has it.
    private struct Document: @unchecked Sendable {
        var path = ""
        var text = ""
        var generation = 0
    }

    /// Made on the queue and never changed after: handed to the UI loop.
    private struct Rendered: @unchecked Sendable {
        let drawing: EmbeddedDrawFrame
        let fonts: [UInt32: UIFont]
        let restarted: Bool
    }

    private struct Frame {
        let drawing: EmbeddedDrawFrame
        let request: Request
        let font: UIFont
        let fonts: [UInt32: UIFont]
    }

    /// The largest module the editor reads: a LavaUI view guest is about
    /// 8 MB stripped.
    static let maximumModuleBytes = 64 << 20

    /// System and user font roots the editor may expose to a guest so a
    /// user-installed `documentFont` still matches slot 0 (`font_viewport`).
    private static let allowedFontDirectories: [String] = {
        let home = FileManager.default.homeDirectoryForCurrentUser.path
        return [
            "/usr/share/fonts",
            "/usr/local/share/fonts",
            home + "/.local/share/fonts",
            home + "/.fonts",
        ]
    }()

    private let module: URL
    private let queue = DispatchQueue(label: "lavaeditor.guest-view", qos: .userInitiated)
    /// The queue's alone.
    private var guest: (view: ViewGuest, face: GuestFonts.Face)?

    /// The last request the queue rendered; the queue's alone.
    private var rendered: Request?
    /// The document generation the guest was last given; the queue's alone.
    private var delivered = -1
    private var document = Document()

    let focusID = NodeID.generate()
    private var wanted: Request?
    /// The face `wanted` names, to replay slot 0 with.
    private var wantedFont: UIFont?
    /// Input not yet delivered, in order.
    private var events: [EmbeddedInput] = []
    private var focused = false
    private var busy = false
    private var frame: Frame?
    private var error: String?

    init(module: URL) {
        self.module = module
    }

    /// The tab's text, unsaved edits included. Reaches the running view at
    /// its next frame; its state stays. False for a document too large to
    /// hand over (`ViewGuest.maximumDocumentBytes`).
    @discardableResult
    func setDocument(path: String, text: String) -> Bool {
        guard text.utf8.count <= ViewGuest.maximumDocumentBytes else { return false }
        if document.generation > 0, document.path == path, document.text == text { return true }
        document = Document(path: path, text: text, generation: document.generation + 1)
        ViewInvalidation.markDirty()
        return true
    }

    func paint(_ list: DrawList, box: CanvasFrame, font: UIFont, foreground: Color) {
        guard box.w > 0, box.h > 0 else { return }
        let request = Request(width: box.w, height: box.h, scale: list.displayScale, face: GuestFonts.Face(font),
                              theme: Theme.current, documentGeneration: document.generation)
        if request != wanted {
            wanted = request
            wantedFont = font
            schedule()
        }
        syncFocus(FocusManager.isFocused(focusID))
        if let frame, error == nil {
            // The last frame stays up while the next is laid out.
            let clip = CanvasFrame(x: box.x, y: box.y, w: min(box.w, frame.request.width),
                                   h: min(box.h, frame.request.height))
            list.drawEmbedded(frame.drawing, in: clip, font: frame.font, fonts: frame.fonts, images: [:])
        } else {
            list.pushClip(x: box.x, y: box.y, w: box.w, h: box.h)
            list.text(error ?? "Starting the view…", x: box.x + 12, y: box.y + 12, w: box.w - 24, h: font.lineHeight,
                      color: foreground, font: font)
            list.popClip()
        }
    }

    /// Keeps the guest's keyboard focus in step with the tab's, only
    /// advancing `focused` once the event is actually queued (so a focus edge
    /// before the first frame or after a restart is retried, not lost).
    func syncFocus(_ hasFocus: Bool) {
        guard hasFocus != focused else { return }
        if input(.focus(hasFocus)) { focused = hasFocus }
    }

    /// Queues `event` for the view, in the canvas's coordinates — the
    /// frame's. A run of moves is one move, the last.
    @discardableResult
    func input(_ event: EmbeddedInput) -> Bool {
        guard error == nil, frame != nil else { return false }
        if case .move = event, case .move? = events.last {
            events[events.count - 1] = event
        } else {
            // A view that has stopped taking input stops being sent it.
            guard events.count < 256 else { return false }
            events.append(event)
        }
        schedule()
        return true
    }

    private func schedule() {
        guard !busy, error == nil, let request = wanted, let font = wantedFont else { return }
        busy = true
        let batch = events
        events.removeAll(keepingCapacity: true)
        let document = document
        queue.async { [weak self, module] in
            guard let self else { return }
            let result = Result { try self.work(request, events: batch, document: document, module: module) }
            MainQueue.async { [weak self] in self?.finish(result, request: request, font: font) }
        }
    }

    /// On the queue: the events, then a frame if the view wants one or the
    /// request changed.
    private func work(_ request: Request, events: [EmbeddedInput], document: Document,
                      module: URL) throws -> Rendered? {
        var restarted = false
        if guest?.face != request.face {
            guest = nil
            rendered = nil
            delivered = -1
            restarted = true
            guard let size = try module.resourceValues(forKeys: [.fileSizeKey]).fileSize,
                  size <= Self.maximumModuleBytes else {
                throw Failure("The view module is larger than \(Self.maximumModuleBytes >> 20) MiB.")
            }
            let data = try Data(contentsOf: module)
            guard data.count <= Self.maximumModuleBytes else {
                throw Failure("The view module is larger than \(Self.maximumModuleBytes >> 20) MiB.")
            }
            let fonts = GuestFonts(systemFonts: Self.allowedFontDirectories, viewport: request.face)
            let view = try ViewGuest(wasm: Array(data), fonts: fonts, theme: request.theme)
            try view.run()
            guest = (view, request.face)
        }
        guard let view = guest?.view else { throw Failure("The view did not start.") }
        view.theme = request.theme
        if delivered != document.generation {
            guard view.setDocument(path: document.path, text: document.text) else {
                throw Failure("The document is larger than \(ViewGuest.maximumDocumentBytes >> 20) MiB.")
            }
            delivered = document.generation
        }
        // Input meant for a view that has just been started again is about
        // a frame it never drew.
        var wants = false
        if !restarted {
            for event in events { wants = try view.input(event) || wants }
        }
        guard wants || rendered != request else { return nil }
        guard let submitted = try view.render(width: request.width, height: request.height, scale: request.scale)
        else { throw Failure("The view drew no frame.") }
        let fonts = view.fonts.fontMap
        guard let drawing = EmbeddedDrawFrame(commands: submitted.commands, glyphs: submitted.glyphs, imageIDs: [],
                                              fontIDs: Set(fonts.keys))
        else { throw Failure("The view drew a frame the editor will not replay.") }
        rendered = request
        return Rendered(drawing: drawing, fonts: fonts, restarted: restarted)
    }

    private func finish(_ result: Result<Rendered?, Error>, request: Request, font: UIFont) {
        busy = false
        switch result {
        case .failure(let failure as ViewGuest.Failure):
            switch failure {
            case .timedOut, .outOfMemory:
                // Bounded, not broken: say what it did.
                error = "The view was stopped: \(failure). Reopen the tab to start it again."
            default:
                error = "The view failed: \(failure)"
            }
            events.removeAll()
            ViewInvalidation.markDirty()
        case .failure(let failure):
            error = "The view failed: \(failure)"
            events.removeAll()
            ViewInvalidation.markDirty()
        case .success(let rendered?):
            frame = Frame(drawing: rendered.drawing, request: request, font: font, fonts: rendered.fonts)
            if rendered.restarted {
                focused = false
                syncFocus(FocusManager.isFocused(focusID))
            }
            ViewInvalidation.markDirty()
        case .success(nil):
            break
        }
        // The tab changed, or input arrived, while this was being done.
        if wanted != request || !events.isEmpty { schedule() }
    }

    private struct Failure: Error, CustomStringConvertible {
        let description: String
        init(_ description: String) { self.description = description }
    }
}

struct GuestViewCanvas: View {
    let preview: GuestViewPreview
    let font: UIFont
    let foreground: Color

    var body: some View {
        Canvas(label: "Extension view", width: .pct(100), flexGrow: 1, onGesture: { [preview] gesture in
            switch gesture.phase {
            case .began:
                // The keyboard is the view's once it is pressed, as a field's
                // is: its keys and characters go to the guest.
                FocusManager.focus(preview.focusID, onKey: { [weak preview] key in
                    preview?.input(.key(code: key.key, mods: key.mods, isPress: true, isRepeat: key.isRepeat)) ?? false
                }, onChar: { [weak preview] character in preview?.input(.text(character)) ?? false })
                preview.syncFocus(true)
                preview.input(.press(x: gesture.localX, y: gesture.localY, button: gesture.button, mods: gesture.mods))
            case .moved:
                preview.input(.move(x: gesture.localX, y: gesture.localY))
            case .ended:
                preview.input(.release(x: gesture.localX, y: gesture.localY, button: gesture.button))
            }
        }, onWheel: { dx, dy, x, y in
            preview.input(.wheel(x: x, y: y, dx: dx, dy: dy, mods: 0))
        }, onHover: { inside in
            if !inside { preview.input(.leave) }
        }, onPointerMove: { x, y in
            preview.input(.move(x: x, y: y))
            return nil
        }, focusID: preview.focusID) { list, box in
            preview.paint(list, box: box, font: font, foreground: foreground)
        }
        .agentId("extension-view")
    }
}
