import LavaUI
import LavaViewCore

/// Geometry and interaction state owned by the host of an image viewer.
public final class ImageViewport {
    public private(set) var mode: ZoomMode = .fit
    public private(set) var imageSize = PixelSize(width: 0, height: 0)
    private var box = PixelSize(width: 0, height: 0)
    private var viewport = Viewport()

    public init() {}

    public var scale: Float {
        ViewportMath.scale(for: mode, image: imageSize, box: box, free: viewport.scale)
    }

    public var placement: Viewport {
        ViewportMath.clamped(
            Viewport(scale: scale, offsetX: viewport.offsetX, offsetY: viewport.offsetY),
            image: imageSize, box: box
        )
    }

    public var canPan: Bool { ViewportMath.isPannable(placement, image: imageSize, box: box) }

    func setBox(width: Float, height: Float) {
        let next = PixelSize(width: width, height: height)
        guard box != next else { return }
        box = next
        viewport = placement
        ViewInvalidation.markDirty()
    }

    public func setImageSize(_ size: PixelSize, resetFit: Bool = false) {
        imageSize = size
        if resetFit { mode = .fit }
        recentre()
    }

    public func setMode(_ next: ZoomMode) {
        guard mode != next else { return }
        mode = next
        recentre()
    }

    private func recentre() {
        viewport = ViewportMath.centered(scale: scale, image: imageSize, box: box)
        ViewInvalidation.markDirty()
    }

    public func toggleFitActual() {
        setMode(mode == .actual ? .fit : .actual)
    }

    public func stepZoom(_ direction: Int) {
        guard !imageSize.isEmpty, direction != 0 else { return }
        let target = direction > 0 ? ZoomLadder.next(above: scale) : ZoomLadder.next(below: scale)
        apply(ViewportMath.zoomedCentre(placement, to: target, image: imageSize, box: box))
    }

    func wheelZoom(notches: Float, atX x: Float, atY y: Float) {
        guard !imageSize.isEmpty, notches != 0 else { return }
        apply(
            ViewportMath.zoomed(
                placement, to: ZoomLadder.wheeled(scale, notches: notches),
                anchorX: x, anchorY: y, image: imageSize, box: box
            )
        )
    }

    private func apply(_ next: Viewport) {
        mode = .free
        viewport = next
        ViewInvalidation.markDirty()
    }

    func pan(dx: Float, dy: Float) {
        guard canPan else { return }
        viewport = ViewportMath.panned(placement, dx: dx, dy: dy, image: imageSize, box: box)
        ViewInvalidation.markNeedsRedraw()
    }
}
