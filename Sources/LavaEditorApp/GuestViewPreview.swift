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
    }

    /// Made on the queue and never changed after: handed to the UI loop.
    private struct Rendered: @unchecked Sendable {
        let drawing: EmbeddedDrawFrame
        let fonts: [UInt32: UIFont]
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

    private let module: URL
    private let queue = DispatchQueue(label: "lavaeditor.guest-view", qos: .userInitiated)
    /// The queue's alone.
    private var guest: (view: ViewGuest, face: GuestFonts.Face)?

    private var wanted: Request?
    /// The face `wanted` names, to replay slot 0 with.
    private var wantedFont: UIFont?
    private var busy = false
    private var frame: Frame?
    private var error: String?

    init(module: URL) {
        self.module = module
    }

    func paint(_ list: DrawList, box: CanvasFrame, font: UIFont, foreground: Color) {
        guard box.w > 0, box.h > 0 else { return }
        let request = Request(width: box.w, height: box.h, scale: list.displayScale, face: GuestFonts.Face(font))
        if request != wanted {
            wanted = request
            wantedFont = font
            schedule()
        }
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

    private func schedule() {
        guard !busy, error == nil, let request = wanted, let font = wantedFont else { return }
        busy = true
        queue.async { [weak self, module] in
            guard let self else { return }
            let result = Result { try self.render(request, module: module) }
            MainQueue.async { [weak self] in self?.finish(result, request: request, font: font) }
        }
    }

    /// On the queue.
    private func render(_ request: Request, module: URL) throws -> Rendered {
        if guest?.face != request.face {
            guest = nil
            let size = (try? module.resourceValues(forKeys: [.fileSizeKey]).fileSize) ?? 0
            guard size <= Self.maximumModuleBytes else {
                throw Failure("The view module is larger than \(Self.maximumModuleBytes >> 20) MiB.")
            }
            let view = try ViewGuest(wasm: Array(try Data(contentsOf: module)),
                                     fonts: GuestFonts(viewport: request.face))
            try view.run()
            guest = (view, request.face)
        }
        guard let view = guest?.view else { throw Failure("The view did not start.") }
        guard let submitted = try view.render(width: request.width, height: request.height, scale: request.scale)
        else { throw Failure("The view drew no frame.") }
        let fonts = view.fonts.fontMap
        guard let drawing = EmbeddedDrawFrame(commands: submitted.commands, glyphs: submitted.glyphs, imageIDs: [],
                                              fontIDs: Set(fonts.keys))
        else { throw Failure("The view drew a frame the editor will not replay.") }
        return Rendered(drawing: drawing, fonts: fonts)
    }

    private func finish(_ result: Result<Rendered, Error>, request: Request,
                        font: UIFont) {
        busy = false
        switch result {
        case .failure(let failure):
            error = "The view failed: \(failure)"
        case .success(let rendered):
            frame = Frame(drawing: rendered.drawing, request: request, font: font, fonts: rendered.fonts)
        }
        ViewInvalidation.markDirty()
        // The tab changed size or face while this one was laid out.
        if wanted != request { schedule() }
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
        Canvas(label: "Extension view", width: .pct(100), flexGrow: 1) { list, box in
            preview.paint(list, box: box, font: font, foreground: foreground)
        }
        .agentId("extension-view")
    }
}
