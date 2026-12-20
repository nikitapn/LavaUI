/// Tool panels arranged in tab groups along the four edges of a workspace.
public struct DockLayout<Panel: Hashable>: Equatable {
    public struct Group: Equatable {
        public var panels: [Panel]
        public var selected: Panel
    }

    public private(set) var groups: [PaneSide: Group] = [:]
    private var shares: [PaneSide: Float] = [:]

    public init(_ panels: [PaneSide: [Panel]]) {
        var seen = Set<Panel>()
        for side in PaneSide.allCases {
            let unique = (panels[side] ?? []).filter { seen.insert($0).inserted }
            if let first = unique.first {
                groups[side] = Group(panels: unique, selected: first)
            }
        }
    }

    public mutating func select(_ panel: Panel, in side: PaneSide) {
        guard groups[side]?.panels.contains(panel) == true else { return }
        groups[side]?.selected = panel
    }

    public mutating func dock(_ panel: Panel, on destination: PaneSide) {
        guard let source = PaneSide.allCases.first(where: { groups[$0]?.panels.contains(panel) == true }),
              source != destination, var old = groups[source] else { return }
        old.panels.removeAll { $0 == panel }
        if let first = old.panels.first {
            if old.selected == panel { old.selected = first }
            groups[source] = old
        } else {
            groups[source] = nil
        }
        var target = groups[destination] ?? Group(panels: [], selected: panel)
        target.panels.append(panel)
        target.selected = panel
        groups[destination] = target
        resize(destination, to: share(on: destination))
    }

    /// The fraction of the whole workspace allotted to this edge. Keep the
    /// last share even when the dock is empty, for when a panel returns to it.
    public func share(on side: PaneSide) -> Float {
        if let share = shares[side] { return share }
        switch side {
        case .left: return 0.18
        case .right: return 0.23
        case .top, .bottom: return 0.28
        }
    }

    public func clampedShare(_ requested: Float, on side: PaneSide) -> Float {
        let opposite = side.opposite
        let opposingShare = groups[opposite] == nil ? 0 : share(on: opposite)
        return clampedShare(requested, on: side, opposingShare: opposingShare)
    }

    private func clampedShare(_ requested: Float, on side: PaneSide, opposingShare: Float) -> Float {
        guard requested.isFinite else { return share(on: side) }
        // Leave room to populate the opposing dock and keep the center usable.
        let minimum: Float = 0.12
        let maximum = min(0.60, max(minimum, 0.72 - opposingShare))
        return min(max(requested, minimum), maximum)
    }

    public mutating func resize(_ side: PaneSide, to requested: Float) {
        guard groups[side] != nil else { return }
        let share = clampedShare(requested, on: side)
        guard share != self.share(on: side) else { return }
        shares[side] = share
    }

    public func target(atX x: Float, y: Float, in bounds: PaneRect) -> PaneSide? {
        guard bounds.contains(x: x, y: y) else { return nil }
        for side in PaneSide.allCases {
            if let frame = frame(of: side, in: bounds), frame.contains(x: x, y: y) {
                return side
            }
        }
        return PaneDropZone.side(atX: x, y: y, in: contentFrame(in: bounds), stripHeight: 0)
    }

    public func frame(of side: PaneSide, in bounds: PaneRect) -> PaneRect? {
        guard groups[side] != nil else { return nil }
        let center = contentFrame(in: bounds)
        switch side {
        case .left: return PaneRect(x: bounds.x, y: center.y, w: center.x - bounds.x, h: center.h)
        case .right:
            let x = center.x + center.w
            return PaneRect(x: x, y: center.y, w: bounds.x + bounds.w - x, h: center.h)
        case .top: return PaneRect(x: bounds.x, y: bounds.y, w: bounds.w, h: center.y - bounds.y)
        case .bottom:
            let y = center.y + center.h
            return PaneRect(x: bounds.x, y: y, w: bounds.w, h: bounds.y + bounds.h - y)
        }
    }

    private func contentFrame(in bounds: PaneRect) -> PaneRect {
        func occupiedShare(_ side: PaneSide) -> Float {
            groups[side] == nil ? 0 : share(on: side)
        }
        let left = bounds.w * occupiedShare(.left), right = bounds.w * occupiedShare(.right)
        let top = bounds.h * occupiedShare(.top), bottom = bounds.h * occupiedShare(.bottom)
        return PaneRect(x: bounds.x + left, y: bounds.y + top,
                        w: bounds.w - left - right, h: bounds.h - top - bottom)
    }
}

extension DockLayout: Codable where Panel: Codable {
    private struct SavedDock: Codable {
        let side: String
        let panels: [Panel]
        let selected: Panel?
        let share: Float?
    }

    public init(from decoder: any Decoder) throws {
        let docks = try [SavedDock](from: decoder)
        var bySide: [PaneSide: SavedDock] = [:]
        for dock in docks {
            guard let side = PaneSide.allCases.first(where: { $0.settingsName == dock.side }),
                  bySide[side] == nil else { continue }
            bySide[side] = dock
        }
        self.init(bySide.mapValues(\.panels))
        for (side, dock) in bySide {
            if let selected = dock.selected { select(selected, in: side) }
            if let share = dock.share {
                shares[side] = clampedShare(share, on: side, opposingShare: 0)
            }
        }
        // Restore both sides before checking their combined size. A wide
        // saved dock may share the axis with a dock smaller than its default.
        for side in PaneSide.allCases {
            resize(side, to: share(on: side))
        }
    }

    public func encode(to encoder: any Encoder) throws {
        let docks = PaneSide.allCases.compactMap { side -> SavedDock? in
            let group = groups[side]
            guard group != nil || shares[side] != nil else { return nil }
            return SavedDock(side: side.settingsName, panels: group?.panels ?? [],
                             selected: group?.selected, share: shares[side])
        }
        try docks.encode(to: encoder)
    }
}

private extension PaneSide {
    var settingsName: String {
        switch self {
        case .left: "left"
        case .right: "right"
        case .top: "top"
        case .bottom: "bottom"
        }
    }

    var opposite: PaneSide {
        switch self {
        case .left: .right
        case .right: .left
        case .top: .bottom
        case .bottom: .top
        }
    }
}
