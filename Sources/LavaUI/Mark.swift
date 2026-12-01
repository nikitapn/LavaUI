#if os(WASI)
import WASILibc
#else
import Foundation
#endif


/// A small stroked symbol — a close cross, a plus, an arrow, a toolbar
/// glyph — drawn as lines.
///
/// Not a character: a `Text("×")` is a box the height of the font's line
/// with the mark sat on the baseline, so it is never centred in anything and
/// its hover fill is a tall strip. Two capsule strokes are centred by
/// construction, the size the caller says, and cost what one glyph does.
///
/// No input of its own. Put it inside the stack that is the button, so the
/// click target and the hover fill are the button's padded box:
///
/// ```swift
/// HStack(padding: 0, alignment: .center, onClick: close) {
///     Mark(.cross, size: 10, color: theme.textDim)
/// }
/// .padding(4)
/// .hoverBackground(theme.hover)
/// ```
public struct Mark: View {
    /// Which symbol.
    public enum Kind: Sendable {
        /// Close: two diagonals.
        case cross
        /// Add: a horizontal and a vertical.
        case plus
        /// Up, or previous: a shaft with a head at its top.
        case arrowUp
        /// Down, or next.
        case arrowDown
        /// Remove, or zoom out: a horizontal.
        case minus
        /// A sidebar or menu: three horizontals.
        case lines
        /// Power: an open ring with a vertical stem.
        case power
        /// Fit to width: a double-headed arrow between two uprights.
        case fitWidth
        /// Fit the whole page: a page inside four corner brackets.
        case fitPage
        /// A document with a folded corner.
        case document
        /// Text wrapping to the next line.
        case textWrap
    }

    /// Which symbol is drawn.
    public var kind: Kind
    /// Side of the square the mark is drawn in, in points.
    public var size: Float
    /// Colour of the strokes.
    public var color: Color
    /// Stroke width, in points.
    public var lineWidth: Float

    /// Creates a mark `size` points square.
    public init(_ kind: Kind, size: Float = 10, color: Color = .primary, lineWidth: Float = 1.5) {
        self.kind = kind
        self.size = size
        self.color = color
        self.lineWidth = lineWidth
    }

    public var body: some View {
        let kind = kind
        let color = color
        let lineWidth = lineWidth
        return Canvas(label: "Mark", width: .pt(size), height: .pt(size)) { list, frame in
            // Inset by half a stroke so the caps stay inside the box.
            let arm = min(frame.w, frame.h) * 0.5 - lineWidth * 0.5
            let cx = frame.x + frame.w * 0.5
            let cy = frame.y + frame.h * 0.5
            // A stroke in offsets from the centre.
            func stroke(_ x1: Float, _ y1: Float, _ x2: Float, _ y2: Float) {
                list.line(x1: cx + x1, y1: cy + y1, x2: cx + x2, y2: cy + y2,
                          color: color, width: lineWidth)
            }
            switch kind {
            case .cross:
                list.line(x1: cx - arm, y1: cy - arm, x2: cx + arm, y2: cy + arm,
                          color: color, width: lineWidth)
                list.line(x1: cx - arm, y1: cy + arm, x2: cx + arm, y2: cy - arm,
                          color: color, width: lineWidth)
            case .plus:
                list.line(x1: cx - arm, y1: cy, x2: cx + arm, y2: cy,
                          color: color, width: lineWidth)
                list.line(x1: cx, y1: cy - arm, x2: cx, y2: cy + arm,
                          color: color, width: lineWidth)
            case .arrowUp, .arrowDown:
                // A shaft, and a head of two strokes meeting it at the tip at
                // right angles, reaching back two thirds of the arm.
                let up = kind == .arrowUp
                let tip = up ? cy - arm : cy + arm
                let head = arm * 0.67
                let headY = up ? tip + head : tip - head
                list.line(x1: cx, y1: cy - arm, x2: cx, y2: cy + arm,
                          color: color, width: lineWidth)
                list.line(x1: cx - head, y1: headY, x2: cx, y2: tip,
                          color: color, width: lineWidth)
                list.line(x1: cx + head, y1: headY, x2: cx, y2: tip,
                          color: color, width: lineWidth)
            case .minus:
                stroke(-arm, 0, arm, 0)
            case .lines:
                for dy in [-arm * 0.7, 0, arm * 0.7] {
                    stroke(-arm, dy, arm, dy)
                }
            case .power:
                let radius = arm * 0.85
                let ringY = cy + arm * 0.12
                var inner: [(x: Float, y: Float)] = []
                var outer: [(x: Float, y: Float)] = []
                // Leave the top quarter open around the stem.
                for step in 0...32 {
                    let angle = -Float.pi * 0.25 + Float(step) / 32 * Float.pi * 1.5
                    let (c, s) = (cos(angle), sin(angle))
                    inner.append((cx + c * (radius - lineWidth * 0.5),
                                  ringY + s * (radius - lineWidth * 0.5)))
                    outer.append((cx + c * (radius + lineWidth * 0.5),
                                  ringY + s * (radius + lineWidth * 0.5)))
                }
                list.ring(inner: inner, outer: outer, color: color)
                stroke(0, -arm, 0, 0)
            case .fitWidth:
                // Uprights at the edges, the arrow's heads a stroke clear of
                // them so the two do not merge into one blob at ten points.
                stroke(-arm, -arm * 0.8, -arm, arm * 0.8)
                stroke(arm, -arm * 0.8, arm, arm * 0.8)
                let end = arm * 0.55
                let head = arm * 0.4
                stroke(-end, 0, end, 0)
                stroke(-end + head, -head, -end, 0)
                stroke(-end + head, head, -end, 0)
                stroke(end - head, -head, end, 0)
                stroke(end - head, head, end, 0)
            case .fitPage:
                let corner = arm * 0.4
                for (sx, sy) in [(Float(-1), Float(-1)), (1, -1), (1, 1), (-1, 1)] {
                    stroke(sx * arm, sy * arm, sx * (arm - corner), sy * arm)
                    stroke(sx * arm, sy * arm, sx * arm, sy * (arm - corner))
                }
                let pw = arm * 0.38
                let ph = arm * 0.55
                stroke(-pw, -ph, pw, -ph)
                stroke(pw, -ph, pw, ph)
                stroke(pw, ph, -pw, ph)
                stroke(-pw, ph, -pw, -ph)
            case .document:
                let side = arm * 0.78
                let fold = arm * 0.23
                stroke(-side, -arm, fold, -arm)
                stroke(fold, -arm, side, -fold)
                stroke(side, -fold, side, arm)
                stroke(side, arm, -side, arm)
                stroke(-side, arm, -side, -arm)
                stroke(fold, -arm, fold, -fold)
                stroke(fold, -fold, side, -fold)
            case .textWrap:
                stroke(-arm, -arm * 0.65, arm, -arm * 0.65)
                stroke(-arm, 0, arm * 0.65, 0)
                stroke(arm * 0.65, 0, arm, arm * 0.25)
                stroke(arm, arm * 0.25, arm * 0.65, arm * 0.55)
                stroke(arm * 0.65, arm * 0.55, arm * 0.1, arm * 0.55)
                stroke(arm * 0.1, arm * 0.55, arm * 0.33, arm * 0.3)
                stroke(arm * 0.1, arm * 0.55, arm * 0.33, arm * 0.8)
                stroke(-arm, arm * 0.55, -arm * 0.33, arm * 0.55)
            }
        }
    }
}

/// Media transport symbols — play, pause, previous, next — drawn as filled
/// shapes, for the same reason `Mark` is not a character: "▶" and "⏮" are
/// whatever the fallback font made of them, sat on its baseline, at a size
/// and weight that never match each other, and "❚❚" is two letters.
///
/// Geometry rather than a picture: a few triangles and rectangles cost what
/// a glyph does, need no texture, stay sharp at any scale, and take the
/// theme's colour as it changes. No input of its own, as `Mark`.
public struct TransportMark: View {
    public enum Kind: Sendable {
        case play
        case pause
        /// Back a track: a bar, then a triangle pointing at it.
        case previous
        /// Forward a track.
        case next
    }

    public var kind: Kind
    public var size: Float
    public var color: Color

    public init(_ kind: Kind, size: Float = 16, color: Color = .primary) {
        self.kind = kind
        self.size = size
        self.color = color
    }

    public var body: some View {
        let kind = kind
        let color = color
        return Canvas(label: "TransportMark", width: .pt(size), height: .pt(size)) { list, frame in
            let s = min(frame.w, frame.h)
            let x = frame.x + (frame.w - s) * 0.5
            let y = frame.y + (frame.h - s) * 0.5
            func p(_ u: Float, _ v: Float) -> (x: Float, y: Float) { (x + u * s, y + v * s) }
            switch kind {
            case .play:
                // A triangle's weight sits left of its box's centre; nudged
                // right so it looks centred beside a pause.
                list.polygon([p(0.24, 0.12), p(0.88, 0.5), p(0.24, 0.88)], color: color)
            case .pause:
                let w = s * 0.24
                let h = s * 0.72
                list.roundedRect(x: x + s * 0.2, y: y + s * 0.14, w: w, h: h, color: color,
                                 radius: max(1, s * 0.05))
                list.roundedRect(x: x + s * 0.56, y: y + s * 0.14, w: w, h: h, color: color,
                                 radius: max(1, s * 0.05))
            case .next:
                list.polygon([p(0.14, 0.16), p(0.68, 0.5), p(0.14, 0.84)], color: color)
                list.roundedRect(x: x + s * 0.70, y: y + s * 0.16, w: s * 0.14, h: s * 0.68,
                                 color: color, radius: max(0.75, s * 0.03))
            case .previous:
                list.polygon([p(0.86, 0.16), p(0.32, 0.5), p(0.86, 0.84)], color: color)
                list.roundedRect(x: x + s * 0.16, y: y + s * 0.16, w: s * 0.14, h: s * 0.68,
                                 color: color, radius: max(0.75, s * 0.03))
            }
        }
    }
}

/// A speaker with sound waves that light with the volume, or a cross when
/// muted — for volume buttons, drawn rather than taken from "🔊", for the
/// same reasons as `TransportMark`.
///
/// The body and horn are one polygon and the waves are thin ring segments,
/// so every edge, curved ones included, gets the renderer's antialiased
/// fringe. `paint` is the drawing on its own, for a `Canvas` that needs
/// handlers of its own (the panel's takes the wheel).
public struct SpeakerMark: View {
    /// 0...1. Each of the three waves lights at a quarter more.
    public var level: Float
    public var muted: Bool
    public var size: Float
    public var color: Color
    /// The cross when muted; `nil` uses `color`.
    public var mutedColor: Color?

    public init(
        level: Float, muted: Bool = false, size: Float = 16,
        color: Color = .primary, mutedColor: Color? = nil
    ) {
        self.level = level
        self.muted = muted
        self.size = size
        self.color = color
        self.mutedColor = mutedColor
    }

    public var body: some View {
        let (level, muted, color, mutedColor) = (level, muted, color, mutedColor)
        return Canvas(label: "SpeakerMark", width: .pt(size), height: .pt(size)) { list, frame in
            SpeakerMark.paint(
                list: list, frame: frame, level: level, muted: muted,
                color: color, mutedColor: mutedColor ?? color
            )
        }
    }

    /// Draws the mark centred in the square that fits `frame`. Unlit waves
    /// stay faintly visible, so the speaker reads the same at any volume.
    public static func paint(
        list: DrawList, frame: CanvasFrame, level: Float, muted: Bool,
        color: Color, mutedColor: Color
    ) {
        let s = min(frame.w, frame.h)
        let x = frame.x + (frame.w - s) * 0.5
        let cy = frame.y + frame.h * 0.5

        // Outline from the top of the body–horn joint, clockwise: the joint
        // sees the whole outline, so it is a valid fan pivot (`polygon`).
        let b0 = x + s * 0.08
        let b1 = x + s * 0.27
        let h1 = x + s * 0.46
        let bodyHalf = s * 0.15
        let hornHalf = s * 0.34
        list.polygon([
            (b1, cy - bodyHalf), (h1, cy - hornHalf), (h1, cy + hornHalf),
            (b1, cy + bodyHalf), (b0, cy + bodyHalf), (b0, cy - bodyHalf),
        ], color: color)

        let stroke = max(1.25, s * 0.075)
        if muted {
            let mx = x + s * 0.74
            let arm = s * 0.14
            list.line(x1: mx - arm, y1: cy - arm, x2: mx + arm, y2: cy + arm,
                      color: mutedColor, width: stroke)
            list.line(x1: mx - arm, y1: cy + arm, x2: mx + arm, y2: cy - arm,
                      color: mutedColor, width: stroke)
            return
        }

        let level = min(1, max(0, level))
        let ox = x + s * 0.40
        let spread: Float = .pi * 0.27
        for i in 0..<3 {
            let r = s * (0.20 + Float(i) * 0.14)
            let lit = level + 0.001 >= Float(i + 1) / 4
            var inner: [(x: Float, y: Float)] = []
            var outer: [(x: Float, y: Float)] = []
            let steps = 10
            for k in 0...steps {
                let a = -spread + 2 * spread * Float(k) / Float(steps)
                let (c, sn) = (cos(a), sin(a))
                inner.append((ox + c * (r - stroke * 0.5), cy + sn * (r - stroke * 0.5)))
                outer.append((ox + c * (r + stroke * 0.5), cy + sn * (r + stroke * 0.5)))
            }
            list.ring(inner: inner, outer: outer, color: lit ? color : color.opacity(0.25))
        }
    }
}
