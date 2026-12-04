import LavaUI
import LavaViewCore

/// A picture surface with pointer-anchored wheel zoom, left-drag panning and
/// a double-click toggle between fit and actual size.
public struct ImageViewer: View {
    private let currentViewport: () -> ImageViewport
    private let minHeight: Float
    private let drawsEmptyMat: Bool
    private let image: () -> UIImage?
    private let decoration: ((DrawList, CanvasFrame, Bool) -> Void)?
    @DrawState private var dragAnchor: (viewport: ImageViewport, x: Float, y: Float)?

    public init(
        viewport: ImageViewport, minHeight: Float = 0,
        image: @escaping () -> UIImage?,
        decoration: ((DrawList, CanvasFrame, Bool) -> Void)? = nil
    ) {
        self.init(viewport: { viewport }, minHeight: minHeight, image: image, decoration: decoration)
    }

    /// Resolves the viewport after resolving the image, so a host can keep
    /// both parts of the last picture on screen until its replacement arrives.
    public init(
        viewport: @escaping () -> ImageViewport, minHeight: Float = 0, drawsEmptyMat: Bool = true,
        image: @escaping () -> UIImage?,
        decoration: ((DrawList, CanvasFrame, Bool) -> Void)? = nil
    ) {
        self.currentViewport = viewport
        self.minHeight = minHeight
        self.drawsEmptyMat = drawsEmptyMat
        self.image = image
        self.decoration = decoration
    }

    private var viewport: ImageViewport { currentViewport() }

    public var body: some View {
        Canvas(
            label: "picture", flexGrow: 1, minHeight: minHeight,
            onGesture: handleGesture,
            onWheel: { _, dy, x, y in viewport.wheelZoom(notches: dy, atX: x, atY: y) },
            paint: paint
        )
        .flexGrow(1)
        .cursor(viewport.canPan ? .pointer : .arrow)
    }

    private func handleGesture(_ gesture: CanvasGesture) {
        switch gesture.phase {
        case .began:
            guard gesture.button == PointerButton.left else { return }
            FocusManager.clear()
            let viewport = self.viewport
            if gesture.clickCount == 2 { viewport.toggleFitActual() }
            dragAnchor = (viewport, gesture.localX, gesture.localY)
        case .moved:
            guard let anchor = dragAnchor, anchor.viewport === viewport else { return }
            anchor.viewport.pan(dx: gesture.localX - anchor.x, dy: gesture.localY - anchor.y)
            dragAnchor = (anchor.viewport, gesture.localX, gesture.localY)
        case .ended:
            dragAnchor = nil
        }
    }

    private func paint(_ list: DrawList, _ frame: CanvasFrame) {
        let resolved = image()
        let viewport = self.viewport
        viewport.setBox(width: frame.w, height: frame.h)
        if drawsEmptyMat || resolved != nil {
            list.rect(x: frame.x, y: frame.y, w: frame.w, h: frame.h, color: Self.mat)
        }
        if let resolved {
            let size = PixelSize(width: resolved.pixelWidth, height: resolved.pixelHeight)
            if size != viewport.imageSize { viewport.setImageSize(size) }
            draw(resolved, viewport: viewport, in: list, frame: frame)
        }
        decoration?(list, frame, resolved != nil)
    }

    private func draw(_ image: UIImage, viewport: ImageViewport, in list: DrawList, frame: CanvasFrame) {
        // Snapped to whole pixels *here*, and nowhere else. The viewport stays
        // continuous — a wheel zoom anchors on the pointer and a drag pans by
        // fractions of one — but what is handed to the draw list must land on
        // the grid, and at `1:1` that is the difference between the viewer's
        // central promise and a lie. `ViewportMath.centered` puts the picture
        // at `(box - image) / 2`, which is a half pixel whenever that
        // difference is odd, and a half-pixel offset means every texel is
        // sampled from between two of them: a hard edge measured 240 → 130 →
        // 20 where the file has 240 → 20. "Original size" was softening the
        // pixels it exists to show exactly.
        //
        // The size is snapped too, so the far edges land on the grid like the
        // near ones. That shifts the drawn scale by under half a pixel across
        // the whole picture, which no one can see, and it is what makes the
        // hairline below one pixel wide everywhere instead of one on two sides
        // and two on the others.
        let place = viewport.placement
        let w = max(1, (viewport.imageSize.width * place.scale).rounded())
        let h = max(1, (viewport.imageSize.height * place.scale).rounded())
        let x = (frame.x + place.offsetX).rounded()
        let y = (frame.y + place.offsetY).rounded()

        // Clipped to the canvas: at any zoom past fit the picture is larger
        // than its box, and without this it would paint over the control bar.
        list.pushClip(x: frame.x, y: frame.y, w: frame.w, h: frame.h)
        checkerboard(list, frame, x: x, y: y, w: w, h: h)
        list.image(image, x: x, y: y, w: w, h: h)
        // A hairline *around* the picture, so one that is black at the edges
        // still reads as a rectangle against a near-black mat. A stroke, not
        // a filled rect behind it — that version was invisible on every
        // opaque photograph and showed through every transparent PNG.
        list.strokedRect(x: x - 1, y: y - 1, w: w + 2, h: h + 2, color: Self.edge)
        list.popClip()
    }

    /// The grey chequer every image editor puts behind transparency.
    ///
    /// Without it a transparent PNG is indistinguishable from one that is
    /// genuinely the colour of the mat, which is the single most common thing
    /// people open a viewer to check about a PNG.
    ///
    /// Only over the part of the picture that is actually on screen: at 3200%
    /// the picture is tens of thousands of pixels across and the squares
    /// outside the window are cells nobody can see. Bounded that way it is a
    /// few thousand quads of one colour with no texture change between them,
    /// so the renderer emits them as a single batch.
    private func checkerboard(
        _ list: DrawList, _ frame: CanvasFrame,
        x: Float, y: Float, w: Float, h: Float
    ) {
        let cell: Float = 12
        list.rect(x: x, y: y, w: w, h: h, color: Self.checkerLight)

        let left = max(x, frame.x)
        let top = max(y, frame.y)
        let right = min(x + w, frame.x + frame.w)
        let bottom = min(y + h, frame.y + frame.h)
        guard right > left, bottom > top else { return }

        // Indices are counted from the picture's own origin, not the window's,
        // so the pattern is anchored to the image and does not crawl when it
        // is panned.
        let firstCol = Int(((left - x) / cell).rounded(.down))
        let lastCol = Int(((right - x) / cell).rounded(.up))
        let firstRow = Int(((top - y) / cell).rounded(.down))
        let lastRow = Int(((bottom - y) / cell).rounded(.up))

        for row in firstRow..<max(firstRow + 1, lastRow) {
            for col in firstCol..<max(firstCol + 1, lastCol) {
                guard (row + col) % 2 == 1 else { continue }
                let cx = x + Float(col) * cell
                let cy = y + Float(row) * cell
                // Clamped to the picture so the chequer never spills past the
                // edge it is standing in for.
                let cw = min(cell, x + w - cx)
                let ch = min(cell, y + h - cy)
                guard cw > 0, ch > 0 else { continue }
                list.rect(x: cx, y: cy, w: cw, h: ch, color: Self.checkerDark)
            }
        }
    }

    private static let mat = Color(r: 0.07, g: 0.07, b: 0.08)
    private static let edge = Color(r: 0.17, g: 0.17, b: 0.19)
    private static let checkerLight = Color(r: 0.29, g: 0.29, b: 0.31)
    private static let checkerDark = Color(r: 0.22, g: 0.22, b: 0.24)
}
