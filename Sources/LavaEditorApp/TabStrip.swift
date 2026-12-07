import LavaUI

struct EditorTabs: View {
    @Bindable var session: EditorSession
    let appearance: EditorAppearance
    /// False when something to the left — the project sidebar — carries the
    /// window's buttons, as it does when it runs the full height of the window.
    var showsWindowControls = true
    /// The pane whose tabs these are; the focused pane's when nil, which is
    /// the window's only strip until it is split.
    var pane: EditorPane? = nil
    @State private var contextMenu: TabContextMenu.Anchor? = nil

    private var stripHeight: Float { 54 * appearance.scale }
    private var tabHeight: Float { 42 * appearance.scale }

    private var shownPane: EditorPane { pane ?? session.focusedPane }
    /// Whether this strip is the focused pane's: the one whose end scrolls
    /// it while a tab is dragged there.
    private var isFocusedStrip: Bool { shownPane.id == session.focusedPaneID }

    /// A click in another pane's strip focuses that pane first: everything
    /// a tab does acts on the focused pane.
    private func focusThisPane() {
        if !isFocusedStrip { session.focusPane(shownPane.id, keyboard: false) }
    }

    var body: some View {
        let theme = appearance.theme
        let menuStyle = TabContextMenu.style(theme: theme)
        let anchor = contextMenu
        let focusedStrip = isFocusedStrip
        let paneID = shownPane.id
        return TabStrip(
            style: .init(height: stripHeight, tabHeight: tabHeight, spacing: 4 * appearance.scale,
                         tabInsets: .zero, dragAreaMinWidth: 32),
            position: shownPane.tabScroll,
            onViewport: { if focusedStrip { session.tabViewportFrame = $0 } }
        ) {
            if showsWindowControls, WindowBridge.drawsOwnChrome {
                WindowControls(style: appearance.windowControls)
                    .padding(EdgeInsets(top: 0, leading: 20 * appearance.scale, bottom: 15 * appearance.scale, trailing: 14 * appearance.scale))
                    .flexShrink(0)
            } else {
                // Clear of the split's grab strip, so the first tab is not
                // flush against the sidebar's edge.
                Spacer().frame(width: .pt(6), height: .pt(stripHeight)).flexGrow(0)
            }
        } newButton: {
            HStack(height: .pt(tabHeight), padding: 0, alignment: .center, spacing: 0) {
                HStack(padding: 9 * appearance.scale, alignment: .center, onClick: {
                    focusThisPane()
                    session.newDocument()
                }) {
                    Mark(.plus, size: 11 * appearance.scale, color: theme.textSecondary, lineWidth: 1.8)
                }
                .hoverBackground(theme.hover)
                .cornerRadius(15)
                .cursor(.pointer)
                .tooltip("New Tab")
                .agentId("new-document")
            }
        } content: {
            ForEach(session.tabs(of: shownPane)) { document in
                tab(document)
            }
        }
        .background(theme.panel)
        .onFrame { session.stripFrames[paneID] = $0 }
        .overlayLayer {
            Canvas(label: "tab-drop", width: .pct(100), height: .pct(100),
                   continuousRedraw: session.tabDrag != nil) { list, frame in
                session.advanceTabDrag()
                if let target = session.tabDrag?.target, target.paneID == paneID, let caretX = target.caretX {
                    let x = min(max(caretX, frame.x + 2), frame.x + frame.w - 2)
                    list.roundedRect(x: x - 1, y: frame.y + 15, w: 2, h: frame.h - 20,
                                     color: theme.accent, radius: 1)
                }
            }
        }
        .agentId("tabs")
        .overlay(
            isPresented: Binding(get: { contextMenu != nil }, set: { if !$0 { contextMenu = nil } }),
            placement: OverlayPlacement { context in
                let width = context.idealSize.width
                let height = context.idealSize.height
                let x = min(max(0, anchor?.x ?? 0), max(0, context.viewport.width - width))
                let y = min(max(0, anchor?.y ?? 0), max(0, context.viewport.height - height))
                return OverlayFrame(x: x, y: y, width: width, height: height)
            },
            style: menuStyle.overlayStyle
        ) {
            if let anchor, let document = session.documents.first(where: { $0.id == anchor.id }) {
                TabContextMenu(session: session, document: document, style: menuStyle) {
                    contextMenu = nil
                }
            }
        }
    }

    private func tab(_ document: EditorDocument) -> some View {
        let selected = document.id == (session.isSplit ? shownPane.activeID : session.active.id)
        let theme = appearance.theme
        let pinned = document.tabState == .pinned
        let uprightFont = selected ? session.fonts.tabSelected : session.fonts.tab
        let font = document.tabState == .preview ? session.fonts.tabPreview ?? uprightFont : uprightFont
        return TabStripItem(
            document.name, selected: selected, modified: document.isModified,
            outlined: false, fill: theme.inset,
            style: .init(height: tabHeight, radius: 16 * appearance.scale, scale: appearance.scale,
                         font: font,
                         text: selected ? theme.textPrimary : theme.textSecondary,
                         modified: appearance.modified, closeHover: theme.selectionFill),
            closeID: pinned ? "unpin-tab-\(document.id)" : "close-tab-\(document.id)",
            leading: { [session] list, frame in
                FileIcons.draw(document.iconName, in: list, x: frame.x, y: frame.y, size: frame.w,
                               theme: theme, editor: session.imageEditor)
            },
            onUnpin: pinned ? {
                if let index = session.documents.firstIndex(where: { $0.id == document.id }) {
                    session.toggleTabPin(index)
                }
            } : nil,
            onSelect: {
                focusThisPane()
                if let index = session.documents.firstIndex(where: { $0.id == document.id }) {
                    let point = PointerState.window
                    let clicks = ClickCounter.register(x: point.x, y: point.y)
                    if index == session.activeIndex || clicks > 1 { session.keepTabOpen(index) }
                    session.activate(index)
                }
            }, onClose: {
                focusThisPane()
                if let index = session.documents.firstIndex(where: { $0.id == document.id }) {
                    session.requestClose(index)
                }
            }
        )
        .onFrame { [paneID = shownPane.id] in session.tabFrames[PaneTab(pane: paneID, document: document.id)] = $0 }
        .onDragGesture { [paneID = shownPane.id] in session.dragTab(document.id, in: paneID, $0) }
        .onAnyPress { button in
            guard button == PointerButton.right else { return }
            focusThisPane()
            let point = PointerState.window
            contextMenu = TabContextMenu.Anchor(id: document.id, x: point.x, y: point.y)
        }
        .agentId("tab-\(document.id)")
    }
}
