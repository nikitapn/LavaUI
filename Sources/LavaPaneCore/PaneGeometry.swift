/// Which way two panes share their space.
public enum PaneAxis: Equatable, Sendable {
    /// Side by side, the divider running top to bottom.
    case horizontal
    /// One above the other.
    case vertical
}

/// Where a new pane goes, relative to the pane it splits.
public enum PaneSide: Hashable, Sendable, CaseIterable {
    case left
    case right
    case top
    case bottom

    public var axis: PaneAxis {
        self == .left || self == .right ? .horizontal : .vertical
    }

    /// Whether the new pane comes first in its split.
    public var leads: Bool { self == .left || self == .top }
}

/// A rectangle, in whatever coordinates the caller works in.
public struct PaneRect: Equatable, Sendable {
    public var x: Float
    public var y: Float
    public var w: Float
    public var h: Float

    public init(x: Float, y: Float, w: Float, h: Float) {
        self.x = x
        self.y = y
        self.w = w
        self.h = h
    }

    public func contains(x px: Float, y py: Float) -> Bool {
        px >= x && px < x + w && py >= y && py < y + h
    }
}

/// Where a tab dragged over a pane would land.
public enum PaneDropZone {
    /// How far in from an edge, as a share of the pane, still means "a new
    /// pane on that side". Past it, the middle, is "into this pane" — the
    /// bigger target, because it is the more common intent.
    public static let edgeShare: Float = 0.25

    /// The side a drop at `x`,`y` splits `rect` on, or nil for into the pane.
    ///
    /// Over the pane's tab strip is always into: that is where its tabs are,
    /// and a drop among them means "one more of these".
    public static func side(
        atX x: Float, y: Float, in rect: PaneRect, stripHeight: Float
    ) -> PaneSide? {
        if y < rect.y + stripHeight { return nil }
        let u = (x - rect.x) / max(rect.w, 1)
        let v = (y - rect.y) / max(rect.h, 1)
        let nearest = [
            (PaneSide.left, u), (.right, 1 - u), (.top, v), (.bottom, 1 - v),
        ].min { $0.1 < $1.1 }!
        return nearest.1 <= edgeShare ? nearest.0 : nil
    }

    /// The gap in a strip a tab let go of at `x` goes into: 0 before the
    /// first tab, `spans.count` after the last. A tab counts as passed once
    /// the pointer is beyond its middle, which is where every browser puts
    /// the line. `spans` are the tabs in strip order.
    public static func gap(atX x: Float, tabSpans spans: [(x: Float, w: Float)]) -> Int {
        spans.filter { x > $0.x + $0.w / 2 }.count
    }

    /// The part of `rect` a drop on `side` would occupy — what to highlight.
    public static func preview(for side: PaneSide?, in rect: PaneRect) -> PaneRect {
        switch side {
        case nil: return rect
        case .left?: return PaneRect(x: rect.x, y: rect.y, w: rect.w / 2, h: rect.h)
        case .right?: return PaneRect(x: rect.x + rect.w / 2, y: rect.y, w: rect.w / 2, h: rect.h)
        case .top?: return PaneRect(x: rect.x, y: rect.y, w: rect.w, h: rect.h / 2)
        case .bottom?: return PaneRect(x: rect.x, y: rect.y + rect.h / 2, w: rect.w, h: rect.h / 2)
        }
    }
}
