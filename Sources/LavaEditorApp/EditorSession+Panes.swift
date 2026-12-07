import Foundation
import LavaProjectCore
import LavaText
import LavaUI

/// Splitting the editor into panes, Vim's windows with a tab strip each.
///
/// `documents` stays the window's open files and `activeIndex` the document
/// in front of the focused pane; each pane lists the documents it has tabs
/// for (`EditorPane.tabIDs`). Two hooks keep that true whatever edits the
/// list — `syncPanesWithDocuments` when `documents` changes,
/// `syncFocusedPaneActive` when `activeIndex` does — so the code that opens,
/// closes and replaces documents works on the focused pane without knowing
/// panes exist.
extension EditorSession {
    // MARK: Keeping panes and documents in step

    /// New documents join the focused pane; closed ones leave every pane,
    /// whose tab in front then moves to a neighbour. A pane left with no
    /// tabs closes, unless it is the last.
    func syncPanesWithDocuments(from old: [EditorDocument]) {
        guard documents.count != old.count || !documents.elementsEqual(old, by: { $0.id == $1.id }) else { return }
        // A document replaced where it stood — a preview tab giving way to
        // the next preview, as a temporary diff opens — takes over its tab:
        // same place in every pane, and in front where the old one was.
        // `activate` of the same index does nothing, so nothing else would.
        if documents.count == old.count {
            let before = Set(old.map(\.id))
            var replaced: [Int: Int] = [:]
            for (was, now) in zip(old, documents) where was.id != now.id && !before.contains(now.id) {
                replaced[was.id] = now.id
            }
            if !replaced.isEmpty {
                for pane in panes {
                    let mapped = pane.tabIDs.map { replaced[$0] ?? $0 }
                    if mapped != pane.tabIDs { pane.tabIDs = mapped }
                    if let now = replaced[pane.activeID] { pane.activeID = now }
                }
            }
        }
        let ids = Set(documents.map(\.id))
        for pane in panes {
            let before = pane.tabIDs
            let kept = before.filter(ids.contains)
            if kept != before { pane.tabIDs = kept }
            if !kept.contains(pane.activeID) {
                // The tab to its left in the strip, as closing one does.
                let at = before.firstIndex(of: pane.activeID) ?? 0
                pane.activeID = before[..<at].last(where: ids.contains) ?? kept.first ?? -1
            }
        }
        let shown = Set(panes.flatMap(\.tabIDs))
        let added = documents.map(\.id).filter { !shown.contains($0) }
        if !added.isEmpty {
            let pane = focusedPane
            pane.tabIDs += added
            if !pane.tabIDs.contains(pane.activeID) { pane.activeID = added.last! }
        }
        for pane in panes where pane.tabIDs.isEmpty && panes.count > 1 { closePane(pane.id) }
    }

    /// The document in front is the focused pane's, and has a tab there:
    /// opening a file another pane shows gives this pane a tab for it too.
    func syncFocusedPaneActive() {
        guard documents.indices.contains(activeIndex) else { return }
        let pane = focusedPane
        let id = documents[activeIndex].id
        if pane.activeID != id { pane.activeID = id }
        if !pane.tabIDs.contains(id) {
            let after = pane.tabIDs.firstIndex(of: pane.activeID).map { $0 + 1 } ?? pane.tabIDs.count
            pane.tabIDs.insert(id, at: min(after, pane.tabIDs.count))
        }
    }

    // MARK: Asking about panes

    var isSplit: Bool { panes.count > 1 }

    func pane(_ id: Int) -> EditorPane? { panes.first { $0.id == id } }

    /// A pane's tabs, in its order.
    func tabs(of pane: EditorPane) -> [EditorDocument] {
        // One pane is the window as it always was: every document is a tab,
        // in the list's order. Its own list only matters once split, and
        // `splitPane` fills it then.
        guard isSplit else { return documents }
        let byID = Dictionary(documents.map { ($0.id, $0) }, uniquingKeysWith: { a, _ in a })
        return pane.tabIDs.compactMap { byID[$0] }
    }

    /// The focused pane's tabs: what the tab strip, `:bn` and dragging use.
    var paneTabs: [EditorDocument] { tabs(of: focusedPane) }

    /// The document a pane shows, if it still exists.
    func document(in pane: EditorPane) -> EditorDocument? {
        guard isSplit else { return active }
        return documents.first { $0.id == pane.activeID } ?? tabs(of: pane).first
    }

    /// A diff in front of the focused pane takes the whole editor area, the
    /// other panes hidden until it is not in front any more.
    var showsOnlyFocusedPane: Bool { isSplit && active.diff != nil }

    // MARK: Splitting, focusing, closing

    /// `Ctrl+W v` / `:vsplit` (columns) and `Ctrl+W s` / `:split` (rows):
    /// the focused pane in two, the new half showing the same document at
    /// the same place, and focused — after or below the old, as Vim's
    /// 'splitright' and 'splitbelow' put it. With a path, that file opens in
    /// the new pane instead.
    func splitPane(_ axis: PaneAxis, opening url: URL? = nil) {
        guard documents.indices.contains(activeIndex) else { return }
        stashPosition()
        let current = focusedPane
        if !isSplit {
            current.tabIDs = documents.map(\.id)
            current.activeID = active.id
        }
        let pane = EditorPane(id: nextPaneID, tabIDs: [current.activeID], activeID: current.activeID)
        let splitID = nextPaneID + 1
        nextPaneID += 2
        panes.append(pane)
        paneLayout = paneLayout.splitting(current.id, axis: axis, newPane: pane.id, splitID: splitID)
        paneFractions[splitID] = 0.5
        focusedPaneID = pane.id
        // Both halves at the same place: the old pane's editor is rebuilt
        // inside the split, and the new one starts where it was.
        let position = documents[activeIndex].position ?? .start
        current.controller.restore(position)
        pane.controller.restore(position)
        if let url { open([url]) }
        let controller = pane.controller
        FrameTasks.after { controller.focus() }
    }

    /// Makes `id` the pane commands act on, and, unless `keyboard` is
    /// false (a click already put it there), gives its editor the keyboard.
    func focusPane(_ id: Int, keyboard: Bool = true) {
        guard let pane = pane(id) else { return }
        if id != focusedPaneID {
            stashPosition()
            dismissWhichKey()
            recentPanes.removeAll { $0 == focusedPaneID }
            recentPanes.insert(focusedPaneID, at: 0)
            focusedPaneID = id
            if let index = documents.firstIndex(where: { $0.id == pane.activeID }) {
                if index == activeIndex { syncFocusedPaneActive() } else { activeIndex = index }
            }
            // Matches found in the other pane's document mean nothing here.
            find.search = TextSearch()
            if find.isOpen, !find.query.isEmpty { runSearch() }
        }
        if keyboard {
            let controller = pane.controller
            FrameTasks.after { controller.focus() }
        }
    }

    /// `Ctrl+W w` and `Ctrl+W W`: the next or previous pane, round.
    func focusNextPane(backward: Bool = false) {
        let order = paneLayout.paneIDs
        guard order.count > 1, let at = order.firstIndex(of: focusedPaneID) else { return }
        focusPane(order[(at + (backward ? order.count - 1 : 1)) % order.count])
    }

    /// `Ctrl+W h j k l` (and the arrows): the pane that way, by where they
    /// were laid out. Left of the leftmost pane is the sidebar, when it is
    /// open, as a file tree is a window of its own in Vim.
    func focusPane(toward direction: PaneDirection) {
        if isSplit, let from = paneFrames[focusedPaneID] {
            let others = paneFrames.filter { $0.key != focusedPaneID && pane($0.key) != nil }
                .map { (id: $0.key, frame: $0.value) }
            if let id = direction.neighbor(of: from, among: others, recent: recentPanes) {
                focusPane(id)
                return
            }
        }
        if direction == .left { _ = focusSidebar() }
    }

    /// Gives the keyboard to what the open sidebar view holds: the file
    /// tree, the Source Control list, the search box, an extension's view.
    /// False when the sidebar is closed or the view has nothing to take it.
    @discardableResult
    func focusSidebar() -> Bool {
        guard showsSidebar else { return false }
        switch sidebarView {
        case .search:
            projectSearch.queryFocused = true
        case .explorer:
            guard let project else { return false }
            project.treeFocused = true
        case .sourceControl:
            guard let project, project.isInRepository else { return false }
            project.sourceControl.listFocused = true
        case .agents:
            return false
        case .extensionView(let key):
            guard let guest = sidebarGuest(key) else { return false }
            guest.takeFocus()
        }
        return true
    }

    /// `Ctrl+W` then `→`, `l` or `w` in the file tree or the Source Control
    /// list: back to the editor, the way `Ctrl+W ←` came. Those lists have
    /// no Vim of their own to read the chord; a text field (the search box)
    /// keeps `Ctrl+W` for deleting a word.
    func handleSidebarWindowChord(_ event: InputEvent) -> Bool {
        guard vimEnabled, event.x > 0 else { return false }
        let mods = Int32(event.y) & (KeyMods.control | KeyMods.shift | KeyMods.alt | KeyMods.superKey)
        if sidebarWindowChord {
            if (KeyCode.leftShift...KeyCode.rightSuper).contains(event.button) { return false }
            sidebarWindowChord = false
            updateWhichKey(pending: "")
            let back = [KeyCode.right, KeyCode.l, KeyCode.w].contains(event.button)
                && (mods == 0 || mods == KeyMods.control)
            if back {
                project?.treeFocused = false
                project?.sourceControl.listFocused = false
                focusPane(focusedPaneID)
            }
            LavaApp.suppressRawKeyText()
            return true
        }
        let listFocused = project.map { $0.treeFocused || $0.sourceControl.listFocused } ?? false
        guard listFocused, mods == KeyMods.control, event.button == KeyCode.w else { return false }
        sidebarWindowChord = true
        LavaApp.suppressRawKeyText()
        return true
    }

    /// `Ctrl+W q`, `:q` while split: the pane goes, and its sibling takes
    /// its room and the focus. Its files are not closed — a tab only this
    /// pane had moves to the pane that takes focus, as Vim keeps a buffer
    /// when its window closes — except `dropping`, which is being closed.
    func closePane(_ id: Int? = nil, dropping: Int? = nil) {
        let id = id ?? focusedPaneID
        guard isSplit, let closing = pane(id), let layout = paneLayout.removing(id) else { return }
        let target = sibling(of: id) ?? panes.first { $0.id != id }!
        let elsewhere = Set(panes.filter { $0.id != id }.flatMap(\.tabIDs))
        let moving = closing.tabIDs.filter { !elsewhere.contains($0) && $0 != dropping }
        if !moving.isEmpty { target.tabIDs += moving }
        panes.removeAll { $0.id == id }
        paneLayout = layout
        paneFrames[id] = nil
        if focusedPaneID == id {
            focusedPaneID = target.id
            if let index = documents.firstIndex(where: { $0.id == target.activeID }) {
                if index == activeIndex { syncFocusedPaneActive() } else { activeIndex = index }
            }
            let controller = target.controller
            FrameTasks.after { controller.focus() }
        }
    }

    /// `Ctrl+W o`, `:only`: every pane but the focused one closes, their
    /// tabs joining it.
    func closeOtherPanes() {
        for pane in panes where pane.id != focusedPaneID { closePane(pane.id) }
    }

    /// The first pane of the arrangement beside `id`'s: the one that takes
    /// its room when it closes.
    private func sibling(of id: Int) -> EditorPane? {
        func find(_ layout: PaneLayout) -> Int? {
            guard case .split(_, _, let first, let second) = layout else { return nil }
            if first == .pane(id) { return second.paneIDs.first }
            if second == .pane(id) { return first.paneIDs.last }
            return find(first) ?? find(second)
        }
        return find(paneLayout).flatMap(pane)
    }

    /// Closing the focused pane's tab for `id`, while split. Handled here —
    /// true — when another pane still shows the file: only this pane's tab
    /// goes, and the pane with it if that was its last. When the file is in
    /// no other pane and was this pane's last tab, the pane closes and the
    /// caller closes the file (false). Otherwise the caller closes the file
    /// and `closedTabNeighbour` says which tab comes to the front.
    func closeTabInPane(_ id: Int) -> Bool {
        guard isSplit else { return false }
        let pane = focusedPane
        let elsewhere = panes.contains { $0.id != pane.id && $0.tabIDs.contains(id) }
        if pane.tabIDs == [id] {
            closePane(pane.id, dropping: id)
            return elsewhere
        }
        guard elsewhere else { return false }
        let neighbour = closedTabNeighbour(of: id)
        pane.tabIDs.removeAll { $0 == id }
        if let neighbour, let index = documents.firstIndex(where: { $0.id == neighbour }) { activate(index) }
        return true
    }

    /// The tab that comes to the front of the focused pane when `id`'s
    /// closes: the one after it, else the one before.
    func closedTabNeighbour(of id: Int) -> Int? {
        let tabs = paneTabs.map(\.id)
        guard let at = tabs.firstIndex(of: id) else { return nil }
        return at + 1 < tabs.count ? tabs[at + 1] : (at > 0 ? tabs[at - 1] : nil)
    }

    /// Vim's `Ctrl+W` keys and window Ex commands.
    func performWindowCommand(_ command: VimWindowCommand) {
        switch command {
        case .split(let columns, let path):
            splitPane(columns ? .columns : .rows, opening: path.map(resolveEditPath))
        case .new(let columns):
            splitPane(columns ? .columns : .rows)
            newDocument()
        case .next: focusNextPane()
        case .previous: focusNextPane(backward: true)
        case .left: focusPane(toward: .left)
        case .down: focusPane(toward: .down)
        case .up: focusPane(toward: .up)
        case .right: focusPane(toward: .right)
        case .close:
            if isSplit { closePane() } else { vimMessage = "Cannot close the last pane" }
        case .only: closeOtherPanes()
        }
    }

    /// A path typed after `:e` or `:split`, as Vim reads it: from the
    /// current file's folder, else the project's.
    func resolveEditPath(_ path: String) -> URL {
        var expanded = path
        if expanded == "~" || expanded.hasPrefix("~/") {
            expanded = NSHomeDirectory() + expanded.dropFirst()
        }
        let base = active.url?.deletingLastPathComponent() ?? project?.tree.root
        return expanded.hasPrefix("/") || base == nil
            ? URL(fileURLWithPath: expanded) : URL(fileURLWithPath: expanded, relativeTo: base).standardizedFileURL
    }

    /// A binding to a split's divider, for its `SplitView`.
    func paneFraction(_ splitID: Int) -> Binding<Float> {
        Binding(get: { [weak self] in self?.paneFractions[splitID] ?? 0.5 },
                set: { [weak self] in self?.paneFractions[splitID] = $0 })
    }

    // MARK: Persistence

    /// Encodes the split tree for `EditorSessionSnapshot`. Nil when not split
    /// (or when only one pane has saved file tabs), keeping single-pane
    /// snapshots unchanged.
    func snapshotPaneLayout() -> EditorSessionSnapshot.PaneNode? {
        guard isSplit else { return nil }
        let pathByID: [Int: String] = Dictionary(
            uniqueKeysWithValues: documents.compactMap { doc in
                doc.url.map { (doc.id, $0.standardizedFileURL.path) }
            }
        )
        func encode(_ layout: PaneLayout) -> EditorSessionSnapshot.PaneNode? {
            switch layout {
            case .pane(let id):
                guard let pane = pane(id) else { return nil }
                var seen = Set<String>()
                let tabs = pane.tabIDs.compactMap { pathByID[$0] }.filter { seen.insert($0).inserted }
                guard !tabs.isEmpty else { return nil }
                let active = pathByID[pane.activeID] ?? tabs.first
                return .pane(tabs: tabs, activePath: active, focused: id == focusedPaneID ? true : nil)
            case .split(let id, let axis, let first, let second):
                let a = encode(first)
                let b = encode(second)
                switch (a, b) {
                case (let a?, let b?):
                    let savedAxis: EditorSessionSnapshot.PaneNode.Axis = axis == .columns ? .columns : .rows
                    return .split(axis: savedAxis, fraction: paneFractions[id] ?? 0.5, first: a, second: b)
                case (let single?, nil), (nil, let single?):
                    return single
                case (nil, nil):
                    return nil
                }
            }
        }
        guard case .split? = encode(paneLayout) else { return nil }
        return encode(paneLayout)
    }

    /// Rebuilds `panes`, `paneLayout`, `paneFractions`, and `focusedPaneID`
    /// from a saved snapshot after `documents` has been populated. Falls back
    /// cleanly to a single pane when `saved` is nil or collapses to one pane.
    func restorePanes(from saved: EditorSessionSnapshot.PaneNode?) {
        func resetSinglePane() {
            let activeID = documents.indices.contains(activeIndex) ? documents[activeIndex].id : -1
            let root = EditorPane(id: 0, tabIDs: documents.map(\.id), activeID: activeID)
            panes = [root]
            paneLayout = .pane(0)
            focusedPaneID = 0
            paneFractions = [:]
            paneFrames = [:]
            recentPanes = []
            nextPaneID = 1
        }

        guard let saved else {
            resetSinglePane()
            return
        }

        var idByPath: [String: Int] = [:]
        for doc in documents {
            if let path = doc.url?.standardizedFileURL.path, idByPath[path] == nil {
                idByPath[path] = doc.id
            }
        }

        var nextID = 0
        var newPanes: [EditorPane] = []
        var newFractions: [Int: Float] = [:]
        var restoredFocusedID: Int?

        func decode(_ node: EditorSessionSnapshot.PaneNode) -> PaneLayout? {
            switch node {
            case .pane(let tabs, let activePath, let focused):
                var seen = Set<Int>()
                let tabIDs = tabs.compactMap { idByPath[URL(fileURLWithPath: $0).standardizedFileURL.path] }
                    .filter { seen.insert($0).inserted }
                guard !tabIDs.isEmpty else { return nil }
                let resolvedActive = activePath
                    .flatMap { idByPath[URL(fileURLWithPath: $0).standardizedFileURL.path] }
                    .flatMap { tabIDs.contains($0) ? $0 : nil }
                    ?? tabIDs[0]
                let id = nextID
                nextID += 1
                newPanes.append(EditorPane(id: id, tabIDs: tabIDs, activeID: resolvedActive))
                if focused == true, restoredFocusedID == nil { restoredFocusedID = id }
                return .pane(id)
            case .split(let axis, let fraction, let first, let second):
                let a = decode(first)
                let b = decode(second)
                switch (a, b) {
                case (let a?, let b?):
                    let splitID = nextID
                    nextID += 1
                    newFractions[splitID] = min(0.9, max(0.1, fraction))
                    return .split(id: splitID, axis: axis == .columns ? .columns : .rows, first: a, second: b)
                case (let single?, nil), (nil, let single?):
                    return single
                case (nil, nil):
                    return nil
                }
            }
        }

        guard let layout = decode(saved), newPanes.count > 1 else {
            resetSinglePane()
            return
        }

        let targetFocus = restoredFocusedID ?? newPanes[0].id
        let shown = Set(newPanes.flatMap(\.tabIDs))
        let orphans = documents.map(\.id).filter { !shown.contains($0) }
        if !orphans.isEmpty, let focused = newPanes.first(where: { $0.id == targetFocus }) {
            focused.tabIDs += orphans
        }

        panes = newPanes
        paneLayout = layout
        paneFractions = newFractions
        focusedPaneID = targetFocus
        paneFrames = [:]
        recentPanes = []
        nextPaneID = nextID

        if let focused = pane(targetFocus),
           let index = documents.firstIndex(where: { $0.id == focused.activeID }) {
            activeIndex = index
        }
    }
}
