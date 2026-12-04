import Foundation
import LavaImageViewer
import LavaProjectCore
import LavaUI
import LavaViewCore

/// The picture and its viewport belong to the tab, so returning from SVG
/// source or switching tabs keeps its zoom and pan.
final class EditorPicture: @unchecked Sendable {
    private enum Source: Equatable, Sendable {
        case file(URL)
        case svg(URL, String)

        var url: URL {
            switch self {
            case .file(let url), .svg(let url, _): url
            }
        }
    }

    private enum State {
        case preparing
        case ready(StagedFile)
        case failed
    }

    let viewport = ImageViewport()
    private var source: Source?
    private var state: State = .preparing
    private var emptyReturns = 0
    private var generation = 0

    var failed: Bool {
        if case .failed = state { return true }
        return false
    }

    func invalidate() {
        generation += 1
        source = nil
        state = .preparing
    }

    func image(at url: URL, svg: String?, files: any WorkspaceFiles, editor: Editor) -> UIImage? {
        let requested = svg.map { Source.svg(url, $0) } ?? .file(url)
        if source != requested { prepare(requested, files: files) }
        guard case .ready(let staged) = state else { return nil }

        let path = staged.url.path
        let side = ImageFormats.displayDecodeSide(for: url.path)
        let loading = ImageStore.isLoading(path: path, maxPixelSize: side)
        if let image = ImageStore.imageIfLoaded(path: path, maxPixelSize: side, into: editor) {
            emptyReturns = 0
            return image
        }
        // An empty result may also mean the cache evicted this image, so let
        // another decode finish before treating the file as unreadable.
        if !loading { emptyReturns += 1 }
        if emptyReturns > 2 {
            state = .failed
        } else {
            FrameScheduler.requestRedraw(in: 0.25)
        }
        return nil
    }

    private func prepare(_ source: Source, files: any WorkspaceFiles) {
        self.source = source
        state = .preparing
        emptyReturns = 0
        generation += 1
        let request = generation
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            let staged = try? StagedFile(source: source, files: files)
            MainQueue.async { [weak self] in
                guard let self, generation == request else { return }
                state = staged.map(State.ready) ?? .failed
                ViewInvalidation.markNeedsRedraw()
            }
        }
    }

    /// A fresh path gives each SVG buffer version or reload a distinct
    /// texture key. The compositor can read this path even for remote files.
    private final class StagedFile: Sendable {
        let url: URL
        private let directory: URL

        init(source: Source, files: any WorkspaceFiles) throws {
            let manager = FileManager.default
            let directory = manager.temporaryDirectory.appendingPathComponent("lava-image-\(UUID())", isDirectory: true)
            self.directory = directory
            let filename = source.url.lastPathComponent
            try manager.createDirectory(at: directory, withIntermediateDirectories: false,
                                        attributes: [.posixPermissions: 0o700])
            do {
                switch source {
                case .svg(_, let text):
                    url = directory.appendingPathComponent(filename)
                    try Data(text.utf8).write(to: url)
                case .file(let original) where files is LocalWorkspaceFiles:
                    // Alias the folder so a saved SVG keeps access to images
                    // it references relative to its own path.
                    let alias = directory.appendingPathComponent("source")
                    url = alias.appendingPathComponent(filename)
                    try manager.createSymbolicLink(at: alias, withDestinationURL: original.deletingLastPathComponent())
                case .file(let original):
                    url = directory.appendingPathComponent(filename)
                    try files.read(original).write(to: url)
                }
            } catch {
                try? manager.removeItem(at: directory)
                throw error
            }
        }

        deinit { try? FileManager.default.removeItem(at: directory) }
    }
}

struct EditorPictureView: View {
    let picture: EditorPicture
    let url: URL
    let svg: String?
    let files: any WorkspaceFiles
    let editor: Editor

    private struct Presentation {
        let viewport: ImageViewport
        let cacheKey: String
    }

    // Owned by the image pane, so consecutive picture tabs share it and
    // switching to a text editor discards it.
    @DrawState private var presentation: Presentation?

    var body: some View {
        ImageViewer(viewport: { presentation?.viewport ?? picture.viewport },
                    drawsEmptyMat: false, image: resolveImage) { list, frame, hasImage in
            guard !hasImage, picture.failed,
                  let font = Environment.current.font ?? FontStore.default else { return }
            let message = "Could not open image"
            let width = font.measure(message).width + 8
            list.text(message, x: frame.x + (frame.w - width) / 2,
                      y: frame.y + (frame.h - font.lineHeight) / 2,
                      w: width, h: font.lineHeight, color: Environment.current.theme.textPrimary, font: font)
        }
        .agentId("image-viewer")
    }

    private func resolveImage() -> UIImage? {
        if let image = picture.image(at: url, svg: svg, files: files, editor: editor) {
            if presentation?.viewport !== picture.viewport || presentation?.cacheKey != image.cacheKey {
                presentation = Presentation(viewport: picture.viewport, cacheKey: image.cacheKey)
                ViewInvalidation.markDirty()
            }
            return image
        }
        if !picture.failed, let key = presentation?.cacheKey,
           let outgoing = ImageStore.cachedImage(forKey: key) {
            return outgoing
        }
        if presentation != nil {
            presentation = nil
            ViewInvalidation.markDirty()
        }
        return nil
    }
}
