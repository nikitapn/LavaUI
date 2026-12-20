import Foundation
import LavaPaneCore
import Testing

struct DockLayoutTests {
    @Test func dockingIntoAnOccupiedEdgeCreatesTabsAndKeepsTheRemainingPanel() {
        var layout = DockLayout([.left: ["Scene"], .right: ["Properties"]])
        layout.dock("Scene", on: .right)

        #expect(layout.groups[.left] == nil)
        #expect(layout.groups[.right]?.panels == ["Properties", "Scene"])
        #expect(layout.groups[.right]?.selected == "Scene")

        layout.select("Properties", in: .right)
        #expect(layout.groups[.right]?.panels == ["Properties", "Scene"])
        #expect(layout.groups[.right]?.selected == "Properties")

        layout.dock("Properties", on: .top)
        #expect(layout.groups[.right]?.panels == ["Scene"])
        #expect(layout.groups[.right]?.selected == "Scene")
        #expect(layout.groups[.top]?.selected == "Properties")
    }

    @Test func targetsAndPreviewFollowTheWorkspaceBounds() {
        var layout = DockLayout([.left: ["Scene"], .right: ["Properties"]])
        let bounds = PaneRect(x: 20, y: 40, w: 1000, h: 500)

        #expect(layout.target(atX: 120, y: 300, in: bounds) == .left)
        #expect(layout.target(atX: 800, y: 300, in: bounds) == .right)
        #expect(layout.target(atX: 500, y: 45, in: bounds) == .top)
        #expect(layout.target(atX: 500, y: 525, in: bounds) == .bottom)
        #expect(layout.target(atX: 500, y: 300, in: bounds) == nil)
        #expect(layout.target(atX: 500, y: 39, in: bounds) == nil)

        layout.dock("Scene", on: .bottom)
        #expect(layout.frame(of: .left, in: bounds) == nil)
        #expect(layout.frame(of: .bottom, in: bounds) == PaneRect(x: 20, y: 400, w: 1000, h: 140))
        #expect(layout.frame(of: .right, in: bounds) == PaneRect(x: 790, y: 40, w: 230, h: 360))
    }

    @Test func resizingUpdatesDropTargetsAndLeavesRoomForTheViewport() {
        var layout = DockLayout([.left: ["Scene"], .right: ["Properties"]])
        let bounds = PaneRect(x: 20, y: 40, w: 1000, h: 500)
        layout.resize(.left, to: 0.4)
        #expect(layout.frame(of: .left, in: bounds) == PaneRect(x: 20, y: 40, w: 400, h: 500))
        #expect(layout.target(atX: 390, y: 300, in: bounds) == .left)
        #expect(layout.share(on: .right) == 0.23)

        layout.resize(.right, to: 1)
        let left = layout.frame(of: .left, in: bounds)
        let right = layout.frame(of: .right, in: bounds)
        #expect(abs((right?.x ?? 0) - (left?.w ?? 0) - bounds.x - 280) < 0.01)

        layout.resize(.left, to: 0)
        #expect(layout.share(on: .left) == 0.12)
    }

    @Test func resizingRemembersAnEmptyDockAndClampsItWhenReopened() {
        var layout = DockLayout([.top: ["Scene"], .bottom: ["Properties"]])
        let bounds = PaneRect(x: 0, y: 0, w: 1000, h: 500)
        layout.resize(.top, to: 0.4)
        #expect(layout.frame(of: .top, in: bounds)?.h == 200)

        layout.dock("Scene", on: .left)
        layout.resize(.bottom, to: 0.5)
        #expect(layout.share(on: .top) == 0.4)
        #expect(layout.frame(of: .top, in: bounds) == nil)

        layout.dock("Scene", on: .top)
        #expect(abs((layout.frame(of: .top, in: bounds)?.h ?? 0) - 110) < 0.01)
        #expect(abs((layout.frame(of: .bottom, in: bounds)?.h ?? 0) - 250) < 0.01)
    }

    @Test func savingKeepsTabOrderSelectionAndSizesOfOccupiedAndEmptyDocks() throws {
        var layout = DockLayout([.left: ["Scene"], .right: ["Properties"]])
        layout.resize(.left, to: 0.39)
        layout.dock("Scene", on: .right)
        layout.resize(.right, to: 0.55)

        let saved = try JSONEncoder().encode(layout)
        let restored = try JSONDecoder().decode(DockLayout<String>.self, from: saved)
        #expect(restored == layout)
        #expect(restored.groups[.right]?.panels == ["Properties", "Scene"])
        #expect(restored.groups[.right]?.selected == "Scene")
        #expect(restored.share(on: .right) == 0.55)
        #expect(restored.share(on: .left) == 0.39)
    }

    @Test func restoringSizesUsesBothOpposingDocksBeforeClamping() throws {
        let saved = """
            [
              {"side":"top", "panels":["Scene"], "selected":"Scene", "share":0.60},
              {"side":"bottom", "panels":["Properties"], "selected":"Properties", "share":0.12}
            ]
            """
        let restored = try JSONDecoder().decode(DockLayout<String>.self, from: Data(saved.utf8))
        #expect(restored.share(on: .top) == 0.60)
        #expect(restored.share(on: .bottom) == 0.12)
    }
}
