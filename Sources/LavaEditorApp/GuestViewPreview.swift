import Foundation
import LavaGuestHost
import LavaGuestRuntime
import LavaModelRuntime
import LavaUI

/// A `viewSurface` extension in a tab: its LavaUI view runs in a WASM store
/// inside the editor (ADR 004) and lays itself out at the tab's size; the
/// editor validates each frame and replays it, as it does a native
/// extension's surface.
///
/// The guest runs on a queue of its own, one call at a time — an instance is
/// single-threaded, and the editor's loop must not wait on the interpreter.
/// All other state is the UI loop's.
///
/// Nothing here is observed: the canvas reads it in `paint`, which a redraw
/// runs. So a new frame, a failure or a model message asks for a redraw —
/// 0.36 ms of editor — not a body pass of the whole window, which every
/// frame of a scrolling view used to cost (2.3 ms with one tab open, and
/// more with many). A change of the editor's face starts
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
        let images: [UInt32: UIImage]
        let restarted: Bool
    }

    private struct Frame {
        let drawing: EmbeddedDrawFrame
        let request: Request
        let font: UIFont
        let fonts: [UInt32: UIFont]
        let images: [UInt32: UIImage]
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
            "/System/Library/Fonts",
            "/Library/Fonts",
            home + "/Library/Fonts",
        ]
    }()

    /// Configuration for a paired `model.wasm` that runs beside this view
    /// (locally or on `LavaEditorHost`).
    struct ModelConfig: Sendable {
        let extensionID: String
        let instanceKey: String
        let module: URL
        let workspaceRoot: String
        let runtime: any WorkspaceExtensions
    }

    private enum ChannelEvent {
        case reset
        case message([UInt8])
    }

    private static let maximumPendingChannelMessages = 256
    private static let maximumPendingChannelBytes = 8 << 20

    private let module: URL
    private let modelConfig: ModelConfig?
    private let queue = DispatchQueue(label: "lavaeditor.guest-view", qos: .userInitiated)
    /// The queue's alone.
    private var guest: (view: ViewGuest, face: GuestFonts.Face)?

    /// Protects channel lifecycle and incoming model → view events delivered
    /// from the model's queue or remote RPC stream.
    private let channelLock = NSLock()
    private var channel: (any ExtensionModelChannel)?
    private var pendingChannelEvents: [ChannelEvent] = []
    private var pendingChannelBytes = 0
    private var modelError: String?
    private var closed = false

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
    /// The editor's `GPUResourceHost`, handed to `GuestImages` when the guest
    /// starts so bundled images register once on the host/compositor.
    private weak var resourceHost: (any GPUResourceHost)?

    /// Where the view's and the model's output and failures are written.
    private let log: ExtensionLogSink?
    /// `extension-id/view`, as the log names this view.
    private let logOrigin: String
    private let modelLogOrigin: String
    let extensionID: String

    /// What the model asks of the editor (`open_file`, `show_notice`), from
    /// any thread.
    private let onEditorAction: (@Sendable (ModelEditorAction) -> Void)?

    init(module: URL, model: ModelConfig? = nil, extensionID: String = "extension", log: ExtensionLogSink? = nil,
         onEditorAction: (@Sendable (ModelEditorAction) -> Void)? = nil) {
        self.onEditorAction = onEditorAction
        self.module = module
        self.modelConfig = model
        self.log = log
        self.extensionID = extensionID
        self.logOrigin = "\(extensionID)/view"
        self.modelLogOrigin = "\(extensionID)/model"
    }

    deinit {
        close()
    }

    func close() {
        let activeChannel: (any ExtensionModelChannel)? = channelLock.withLock {
            closed = true
            pendingChannelEvents.removeAll()
            pendingChannelBytes = 0
            let current = channel
            channel = nil
            return current
        }
        activeChannel?.close()
    }

    private func ensureChannelStarted() -> Bool {
        guard let modelConfig else { return false }
        var alreadyOpen = false
        let shouldOpen: Bool = channelLock.withLock {
            if closed { return false }
            if channel != nil {
                alreadyOpen = true
                return false
            }
            return true
        }
        if alreadyOpen { return true }
        guard shouldOpen else { return false }
        let log = log, origin = modelLogOrigin, actions = onEditorAction
        let opened = modelConfig.runtime.openModel(
            extensionID: modelConfig.extensionID,
            instanceKey: modelConfig.instanceKey,
            modelURL: modelConfig.module,
            workspaceRoot: modelConfig.workspaceRoot,
            onMessage: { [weak self] bytes in
                self?.enqueueChannelEvent(.message(bytes))
            },
            onReset: { [weak self] in
                self?.enqueueChannelEvent(.reset)
            },
            onError: { [weak self] message in
                self?.recordModelError(message)
            },
            onLog: { line in
                log?.write(line, from: origin)
            },
            onEditorAction: { action in
                actions?(action)
            },
            onReply: { _, _ in }
        )
        let keep: Bool = channelLock.withLock {
            if closed || channel != nil { return false }
            channel = opened
            return true
        }
        if !keep {
            opened.close()
        }
        return false
    }

    private func sendToModel(_ bytes: [UInt8]) -> Int32 {
        let active: (any ExtensionModelChannel)? = channelLock.withLock {
            closed ? nil : channel
        }
        return active?.send(bytes) ?? -1
    }

    private func resetModel() {
        let active: (any ExtensionModelChannel)? = channelLock.withLock {
            closed ? nil : channel
        }
        active?.reset()
    }

    private func enqueueChannelEvent(_ event: ChannelEvent) {
        let notify: Bool = channelLock.withLock {
            guard !closed else { return false }
            switch event {
            case .reset:
                pendingChannelEvents.removeAll(keepingCapacity: true)
                pendingChannelBytes = 0
                pendingChannelEvents.append(.reset)
                return true
            case .message(let bytes):
                guard bytes.count <= ViewGuest.maximumChannelMessageBytes,
                      pendingChannelEvents.count < Self.maximumPendingChannelMessages,
                      pendingChannelBytes + bytes.count <= Self.maximumPendingChannelBytes
                else { return false }
                pendingChannelEvents.append(.message(bytes))
                pendingChannelBytes += bytes.count
                return true
            }
        }
        if notify {
            MainQueue.async { [weak self] in self?.channelActivity() }
        }
    }

    private func recordModelError(_ message: String) {
        let notify: Bool = channelLock.withLock {
            guard !closed, modelError == nil else { return false }
            modelError = message
            return true
        }
        if notify {
            log?.failure(message, from: modelLogOrigin)
            MainQueue.async { [weak self] in self?.channelActivity() }
        }
    }

    private func channelActivity() {
        let failure: String? = channelLock.withLock { modelError }
        if let failure, error == nil {
            error = failure
            events.removeAll()
            ViewInvalidation.markNeedsRedraw()
            return
        }
        if wanted != nil {
            schedule()
        }
        ViewInvalidation.markNeedsRedraw()
    }

    private var hasPendingChannelEvents: Bool {
        channelLock.withLock { !pendingChannelEvents.isEmpty }
    }

    /// The tab's text, unsaved edits included. Reaches the running view at
    /// its next frame; its state stays. False for a document too large to
    /// hand over (`ViewGuest.maximumDocumentBytes`).
    @discardableResult
    func setDocument(path: String, text: String) -> Bool {
        guard text.utf8.count <= ViewGuest.maximumDocumentBytes else { return false }
        if document.generation > 0, document.path == path, document.text == text { return true }
        document = Document(path: path, text: text, generation: document.generation + 1)
        ViewInvalidation.markNeedsRedraw()
        return true
    }

    func paint(_ list: DrawList, box: CanvasFrame, font: UIFont, foreground: Color,
               resources: (any GPUResourceHost)? = nil) {
        guard box.w > 0, box.h > 0 else { return }
        if let resources { resourceHost = resources }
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
            list.drawEmbedded(frame.drawing, in: clip, font: frame.font, fonts: frame.fonts, images: frame.images)
        } else {
            list.pushClip(x: box.x, y: box.y, w: box.w, h: box.h)
            list.text(error ?? "Starting the view…", x: box.x + 12, y: box.y + 12, w: box.w - 24, h: font.lineHeight,
                      color: foreground, font: font)
            list.popClip()
        }
    }

    /// Gives the view the keyboard: its keys and characters go to the guest
    /// until something else takes focus.
    func takeFocus() {
        FocusManager.focus(focusID, onKey: { [weak self] key in
            self?.input(.key(code: key.key, mods: key.mods, isPress: true, isRepeat: key.isRepeat)) ?? false
        }, onKeyRelease: { [weak self] key in
            _ = self?.input(.key(code: key.key, mods: key.mods, isPress: false, isRepeat: false))
        }, onChar: { [weak self] character in self?.input(.text(character)) ?? false })
        syncFocus(true)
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
        let resources = resourceHost
        queue.async { [weak self, module] in
            guard let self else { return }
            let result = Result {
                try self.work(request, events: batch, document: document, module: module, resources: resources)
            }
            if let view = self.guest?.view, let log = self.log {
                for line in view.takeOutput(flush: (try? result.get()) == nil) {
                    log.write(line, from: self.logOrigin)
                }
            }
            MainQueue.async { [weak self] in self?.finish(result, request: request, font: font) }
        }
    }

    /// On the queue: the events, then a frame if the view wants one or the
    /// request changed.
    private func work(_ request: Request, events: [EmbeddedInput], document: Document,
                      module: URL, resources: (any GPUResourceHost)?) throws -> Rendered? {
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
            let images = GuestImages(extensionBundle: module.deletingLastPathComponent().path,
                                     resourceHost: resources)
            let view = try ViewGuest(wasm: Array(data), fonts: fonts, images: images, theme: request.theme)
            view.onChannelSend = { [weak self] bytes in
                self?.sendToModel(bytes) ?? -1
            }
            try view.run()
            guest = (view, request.face)
            if ensureChannelStarted() {
                // Model was already running (e.g. font-change view restart):
                // reset both sides so the model pushes a fresh snapshot.
                _ = try view.deliverChannelReset()
                resetModel()
            }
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
        let channelBatch: [ChannelEvent] = channelLock.withLock {
            let items = pendingChannelEvents
            pendingChannelEvents.removeAll(keepingCapacity: true)
            pendingChannelBytes = 0
            return items
        }
        for event in channelBatch {
            switch event {
            case .reset:
                wants = try view.deliverChannelReset() || wants
            case .message(let bytes):
                wants = try view.deliverChannelMessage(bytes) || wants
            }
        }
        guard wants || rendered != request else { return nil }
        guard let submitted = try view.render(width: request.width, height: request.height, scale: request.scale)
        else { throw Failure("The view drew no frame.") }
        let fonts = view.fonts.fontMap
        let images = view.images.imageMap
        guard let drawing = EmbeddedDrawFrame(commands: submitted.commands, glyphs: submitted.glyphs,
                                              imageIDs: Set(images.keys), fontIDs: Set(fonts.keys))
        else { throw Failure("The view drew a frame the editor will not replay.") }
        rendered = request
        return Rendered(drawing: drawing, fonts: fonts, images: images, restarted: restarted)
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
            log?.failure(error ?? "\(failure)", from: logOrigin)
            events.removeAll()
            ViewInvalidation.markNeedsRedraw()
        case .failure(let failure):
            error = "The view failed: \(failure)"
            log?.failure(error ?? "\(failure)", from: logOrigin)
            events.removeAll()
            ViewInvalidation.markNeedsRedraw()
        case .success(let rendered?):
            frame = Frame(drawing: rendered.drawing, request: request, font: font, fonts: rendered.fonts,
                          images: rendered.images)
            if rendered.restarted {
                focused = false
                syncFocus(FocusManager.isFocused(focusID))
            }
            ViewInvalidation.markNeedsRedraw()
        case .success(nil):
            break
        }
        // The tab changed, or input/model messages arrived, while this was being done.
        if wanted != request || !events.isEmpty || hasPendingChannelEvents { schedule() }
    }

    private struct Failure: Error, CustomStringConvertible {
        let description: String
        init(_ description: String) { self.description = description }
    }
}

struct GuestViewCanvas: View {
    let preview: GuestViewPreview
    let editor: Editor?
    let font: UIFont
    let foreground: Color

    var body: some View {
        Canvas(label: "Extension view", width: .pct(100), flexGrow: 1, onGesture: { [preview] gesture in
            switch gesture.phase {
            case .began:
                // The keyboard is the view's once it is pressed, as a field's is.
                preview.takeFocus()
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
            preview.paint(list, box: box, font: font, foreground: foreground, resources: editor?.resources)
        }
        .agentId("extension-view")
    }
}
