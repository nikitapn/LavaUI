import Foundation
import LavaExplorerCore
import LavaText
import LavaUI

/// The window: tabs, the editor, and the bars that come and go around it.
struct LavaEditorView: View {
    @Bindable var session: EditorSession
    let appearance: EditorAppearance
    /// Right-click menu on the status-bar path.
    @State private var pathMenuOpen = false

    var body: some View {
        session.watchBlameHead()
        let sidebarVisible = session.project != nil && session.showsSidebar
        return VStack(flexGrow: 1, spacing: 0) {
            // Keep the document mounted so hiding the sidebar preserves keyboard focus.
            HSplitView(
                fraction: $session.sidebarFraction,
                minLeading: 160 * appearance.scale,
                minTrailing: 360 * appearance.scale,
                collapsesLeading: !sidebarVisible
            ) {
                if sidebarVisible, let project = session.project {
                    ProjectSidebar(session: session, project: project, appearance: appearance)
                        .agentId("project")
                }
            } trailing: {
                VStack(flexGrow: 1, spacing: 0) {
                    tabChrome(showsWindowControls: !sidebarVisible)
                    documentColumn
                }
            }
            .onAnyPress { _ in session.dismissWhichKey() }
            statusBar(appearance)
                .onAnyPress { _ in session.dismissWhichKey() }
            if let page = session.whichKey {
                WhichKeyView(page: page, font: session.fonts.document, appearance: appearance)
            } else if let listing = session.vimRegisterListing {
                VimRegisterListView(lines: listing, font: session.fonts.document, appearance: appearance)
                    .onAnyPress { _ in session.vimRegisterListing = nil }
            } else if showsVimCommandLine {
                vimCommandLine(appearance)
            }
        }
        .background(appearance.theme.panel)
        .overlayLayer {
            Canvas(label: "session-checkpoint", width: .pct(100), height: .pct(100)) { list, frame in
                session.checkpointSession()
                session.tickBlame()
                drawTabGhost(list, frame: frame)
            }
        }
        // Dropping files on the window is how most people open the second one.
        .onDrop { urls in session.open(urls) }
    }

    /// The tab being dragged, beside the pointer, over the whole window so
    /// it can cross from one pane to another: accent-edged while letting go
    /// would do something.
    private func drawTabGhost(_ list: DrawList, frame: CanvasFrame) {
        guard let drag = session.tabDrag else { return }
        let theme = appearance.theme
        let scale = appearance.scale
        let font = session.fonts.tab
        let pointer = PointerState.window
        let w = 180 * scale, h = 34 * scale
        // Inside the window: splitting at the right edge is exactly where a
        // ghost hung off the right of the pointer would be cut in half.
        let x = min(max(frame.x, pointer.x + 12), frame.x + frame.w - w - 4)
        let y = min(max(frame.y, pointer.y + 8), frame.y + frame.h - h - 4)
        let lineHeight = font?.lineHeight ?? 16
        list.roundedRect(x: x, y: y, w: w, h: h, color: theme.panel.opacity(0.94), radius: 8 * scale)
        list.strokedRect(x: x, y: y, w: w, h: h, color: drag.target == nil ? theme.border : theme.accent,
                         radius: 8 * scale, width: 1)
        list.pushClip(x: x + 12 * scale, y: y, w: w - 24 * scale, h: h)
        list.text(drag.title, x: x + 12 * scale, y: y + (h - lineHeight) * 0.5, w: w - 24 * scale, h: lineHeight,
                  color: theme.textPrimary, font: font)
        list.popClip()
    }

    @ViewBuilder
    private func tabChrome(showsWindowControls: Bool) -> some View {
        // Split, each pane has a strip of its own (`paneView`).
        if session.showsTabs, !session.isSplit || session.showsOnlyFocusedPane {
            EditorTabs(session: session, appearance: appearance, showsWindowControls: showsWindowControls)
        } else if showsWindowControls, WindowBridge.drawsOwnChrome {
            let scale = appearance.scale
            HStack(height: .pt(32 * scale), padding: 0, alignment: .center, spacing: 0) {
                WindowControls(style: appearance.windowControls)
                    .padding(.leading, 14 * scale)
                    .flexShrink(0)
                Spacer()
            }
            .background(appearance.theme.panel)
            .windowDrag()
        }
    }

    // MARK: - The editor

    /// The document, and the terminal panel under it when that is open.
    ///
    /// The split is always there and collapses while the panel is closed:
    /// in an `if`, the editor would be a new view on every toggle and would
    /// draw a frame scrolled to the top before its place could be restored.
    private var documentColumn: some View {
        VSplitView(
            fraction: Binding(
                get: { session.terminal.editorFraction },
                set: { session.terminal.editorFraction = $0 }
            ),
            minTop: 120, minBottom: 80,
            collapsesBottom: !session.terminal.isOpen
        ) {
            documentStack
        } bottom: {
            TerminalPanelView(session: session, appearance: appearance)
                .agentId("terminal-panel")
        }
    }

    private var documentStack: some View {
        VStack(flexGrow: 1, spacing: 0) {
            if let side = session.sidePreview {
                HSplitView(
                    fraction: $session.sidePreviewFraction,
                    minLeading: 200,
                    minTrailing: 200
                ) {
                    panesView
                } trailing: {
                    sidePreviewPane(side, appearance: appearance)
                }
            } else {
                panesView
            }
        }
    }

    /// The panes as they are arranged; one pane — the window as it always
    /// was — until something splits it. A diff in front of the focused pane
    /// has the whole area, the others hidden until it is not.
    private var panesView: some View {
        let only = !session.isSplit || session.showsOnlyFocusedPane
        return VStack(flexGrow: 1, spacing: 0) {
            if only {
                paneView(session.focusedPane)
            } else {
                paneTree(session.paneLayout)
            }
        }
    }

    /// `AnyView` for the recursion a split tree is.
    private func paneTree(_ layout: PaneLayout) -> AnyView {
        switch layout {
        case .pane(let id):
            guard let pane = session.pane(id) else { return AnyView(Spacer()) }
            return AnyView(paneView(pane))
        case .split(let id, let axis, let first, let second):
            if axis == .columns {
                return AnyView(HSplitView(fraction: session.paneFraction(id), minLeading: 160, minTrailing: 160) {
                    paneTree(first)
                } trailing: {
                    paneTree(second)
                })
            }
            return AnyView(VSplitView(fraction: session.paneFraction(id), minTop: 80, minBottom: 80) {
                paneTree(first)
            } bottom: {
                paneTree(second)
            })
        }
    }

    /// One pane: its tab strip while the window is split (one pane uses
    /// the strip at the top of the window), the bars that belong to the
    /// focused pane, and its editor. A press anywhere in it focuses it.
    private func paneView(_ pane: EditorPane) -> some View {
        let focused = pane.id == session.focusedPaneID
        let split = session.isSplit && !session.showsOnlyFocusedPane
        let showsFind = focused && session.active.preview == nil && !session.active.showsPicture && session.find.isOpen
        return VStack(flexGrow: 1, spacing: 0) {
            if split, session.showsTabs {
                EditorTabs(session: session, appearance: appearance, showsWindowControls: false, pane: pane)
            }
            if focused, let document = session.closingDocument { unsavedBar(document) }
            if focused, let document = session.conflictDocument { conflictBar(document) }
            if focused, session.active.preview == nil, !session.active.showsPicture, session.gotoOpen { gotoBar }
            editor(appearance, pane: pane)
                .overlay(
                    alignment: .topTrailing, insets: EdgeInsets(top: 12, trailing: 32),
                    style: showsFind ? OverlayStyle(cornerRadius: 8, padding: 0) : nil
                ) {
                    if showsFind { findBar }
                }
        }
        // Which pane has the keyboard, while there is more than one.
        .border(split && focused ? appearance.theme.accent.opacity(0.6) : .clear)
        .overlayLayer {
            // Where a dragged tab would land: half the pane for a split, all
            // of it for a move. A place among the tabs is the strip's bar.
            Canvas(label: "pane-drop", width: .pct(100), height: .pct(100)) { [session, appearance] list, frame in
                guard let target = session.tabDrag?.target, target.paneID == pane.id, target.caretX == nil else { return }
                let area = PaneDropZone.preview(for: target.side,
                                                in: PaneRect(x: frame.x, y: frame.y, w: frame.w, h: frame.h))
                let inset: Float = 4
                let w = max(0, area.w - inset * 2), h = max(0, area.h - inset * 2)
                let accent = appearance.theme.accent
                list.roundedRect(x: area.x + inset, y: area.y + inset, w: w, h: h, color: accent.opacity(0.16), radius: 8)
                list.strokedRect(x: area.x + inset, y: area.y + inset, w: w, h: h, color: accent.opacity(0.7),
                                 radius: 8, width: 2)
            }
        }
        .onFrame { session.paneFrames[pane.id] = $0 }
        .onAnyPress { _ in
            if pane.id != session.focusedPaneID { session.focusPane(pane.id, keyboard: false) }
        }
        .agentId("pane-\(pane.id)")
    }

    private func sidePreviewPane(_ preview: DocumentPreview, appearance: EditorAppearance) -> some View {
        VStack(flexGrow: 1, spacing: 0) {
            HStack(spacing: 8) {
                Text(preview.tabTitle, color: appearance.theme.textSecondary, lineLimit: 1)
                Spacer()
                Text("×", color: appearance.theme.textSecondary, lineLimit: 1, onClick: {
                    session.closeSidePreview()
                })
                .padding(.horizontal, 6)
                .padding(.vertical, 2)
                .hoverBackground(appearance.theme.hover)
                .cornerRadius(4)
            }
            .padding(.horizontal, 10)
            .padding(.vertical, 6)
            .background(appearance.theme.panel)
            .flexShrink(0)
            previewBody(preview, appearance: appearance)
        }
        .agentId("side-preview")
    }

    private func previewBody(_ preview: DocumentPreview, appearance: EditorAppearance) -> some View {
        VStack(flexGrow: 1, spacing: 0) {
            switch preview.content {
            case .guestView(let view):
                if let font = session.documentFont ?? FontStore.default {
                    GuestViewCanvas(preview: view, editor: session.imageEditor, font: font,
                                    foreground: appearance.documentTheme.textPrimary)
                }
            case .terminal(let terminal):
                AgentTerminalView(session: session, terminal: terminal, appearance: appearance)
            case .chat(let transcript):
                SessionTranscriptView(session: session, transcript: transcript, appearance: appearance)
            case .text(let revision):
                // Read-only, as the diff's sides are: no caret edits, no
                // language server, the file's colours.
                EditorView(
                    text: .constant(revision.text),
                    isReadOnly: true,
                    highlighter: Language.of(revision.url).highlighter,
                    style: documentStyle(appearance),
                    font: session.documentFont,
                    showLineNumbers: session.showLineNumbers,
                    wraps: session.wraps,
                    visibleLines: 24,
                    controller: revision.controller,
                    onZoom: { session.zoom(by: $0) },
                    stateStore: session.editorStates,
                    stateKey: session.active.id,
                    overviewMarks: true,
                    cursorBlink: session.cursorBlink
                )
                .flexGrow(1)
                .theme(appearance.documentTheme)
                .agentId("revision-editor")
            case .markdown(let text):
                ScrollView(.vertical) {
                    VStack(padding: 20, spacing: 0) {
                        MarkdownView(text, font: session.documentFont) { target in
                            session.openMarkdownLink(target)
                        }
                    }
                }
                .theme(appearance.documentTheme)
                .agentId("document-preview")
            case .message(let text):
                Text(text, color: .muted).padding(20)
            }
        }
    }

    /// The editor of one pane, showing the document in front of it. The
    /// focused pane has everything; another pane shows its document with
    /// syntax colours and its own caret, and gets the language server's
    /// colours, problems, git marks, completion and chat once focused —
    /// those are kept for the document in front of the focused pane.
    private func editor(_ appearance: EditorAppearance, pane: EditorPane) -> some View {
        let focused = pane.id == session.focusedPaneID
        let doc = (focused ? session.active : session.document(in: pane)) ?? session.active
        let chat = focused ? session.inlineChat.flatMap { $0.documentID == doc.id ? $0 : nil } : nil
        let diff = focused ? session.visibleDiff : doc.diff
        return VStack(flexGrow: 1, spacing: 0) {
            if doc.isSVG, doc.isLoaded {
                HStack(spacing: 0) {
                    Spacer()
                    Button(doc.showsSVGSource ? "Show Preview" : "Show Source") {
                        session.toggleSVGSource()
                    }
                    .agentId("svg-toggle-source")
                }
                .padding(.horizontal, 10)
                .padding(.vertical, 4)
                .background(appearance.theme.panel)
                .flexShrink(0)
            } else if diff == nil, !doc.showsPicture {
                Spacer().frame(height: .pt(6)).flexGrow(0)
            }
            if let preview = doc.preview {
                previewBody(preview, appearance: appearance)
            } else if let diff {
                DiffPane(session: session, model: diff, appearance: appearance, style: documentStyle(appearance))
                    .flexGrow(1)
                    .theme(appearance.documentTheme)
            } else if let error = doc.loadError {
                // The file could not be read. Saying so beats an empty buffer,
                // which looks exactly like an empty file — and would overwrite
                // the real one on the next Ctrl+S.
                VStack(flexGrow: 1, padding: 24, alignment: .center, spacing: 12) {
                    Text(doc.name, color: .primary)
                    Text(error, color: .muted)
                }
            } else if doc.showsPicture, let image = doc.picture,
                      let url = doc.url, let editor = session.imageEditor {
                EditorPictureView(
                    picture: image, url: url,
                    svg: doc.isSVG && doc.isModified ? doc.text : nil,
                    files: session.files, editor: editor
                )
            } else {
                let indentation = focused ? session.documentIndentation : session.indentationFormat(for: doc)
                EditorView(
                    text: focused ? session.text : session.textBinding(for: doc.id),
                    isReadOnly: doc.hasInvalidUTF8,
                    highlighter: doc.language.highlighter,
                    indentation: doc.indentation,
                    indentationFormat: indentation,
                    followBuffer: doc.followBuffer,
                    highlightSource: doc.highlightSource,
                    projectionSource: focused ? session.currentProjectionSource : nil,
                    style: documentStyle(appearance),
                    font: session.documentFont(tabSize: indentation.tabSize),
                    showLineNumbers: session.showLineNumbers,
                    wraps: session.wraps,
                    visibleLines: 24,
                    search: session.find.isOpen ? session.find.search : TextSearch(),
                    decorations: session.languageDecorations(for: doc),
                    lineMarks: session.changeMarks(appearance, for: doc),
                    lineActions: focused ? session.currentLineActions : [:],
                    onDecorationTap: { session.notice = $0.message },
                    controller: pane.controller,
                    onZoom: { session.zoom(by: $0) },
                    semanticHighlights: focused ? session.languageHighlights() : nil,
                    hoverCard: focused ? session.hoverCard : nil,
                    completion: focused ? session.completionList() : nil,
                    onCompletionPick: { session.completionPicked($0) },
                    onPointerOffset: { session.pointerMoved(to: $0) },
                    onCaretDeparture: { [id = doc.id] in session.recordCaretDeparture($0, documentID: id) },
                    onKey: { session.editorKey($0) },
                    onFollow: { session.follow(at: $0) },
                    lineGaps: chat.map { [EditorLineGap(line: session.chatAnchor.line, rows: $0.rows)] } ?? [],
                    foldedLines: focused ? session.currentFoldedLines : [],
                    stateStore: session.editorStates,
                    stateKey: doc.id,
                    zone: session.chatAnchor,
                    lineEndHint: focused ? session.inlineBlameHint() : nil,
                    overviewMarks: true,
                    // A log another program writes follows its end while the
                    // reader is there; reloading any other file is the same
                    // replacement, and keeps its place unless at the end.
                    followsEnd: true
                )
                .documentVim(session, document: pane.controller)
                .flexGrow(1)
                .theme(appearance.documentTheme)
                .agentId(focused ? "editor" : "editor-pane-\(pane.id)")
                .editorZone(session.chatAnchor, rows: chat?.rows ?? 0, isPresented: chat != nil) {
                    if let chat {
                        InlineChatView(session: session, chat: chat, appearance: appearance)
                    }
                }
                .overlay(
                    isPresented: Binding(get: { focused && session.isBlameCardVisible },
                                         set: { if !$0 { session.dismissBlameCard() } }),
                    placement: BlameCard.placement(session.blame.anchor, scale: appearance.scale),
                    style: CommitCard.style(appearance)
                ) {
                    if let card = session.blame.card {
                        BlameCard(card: card, state: session.blame, appearance: appearance,
                                  fonts: session.fonts)
                    }
                }
            }
        }
        .background(appearance.theme.inset)
    }

    private func documentStyle(_ appearance: EditorAppearance) -> CodeStyle {
        let theme = appearance.theme
        var style = Language.codeStyle(theme: theme)
        style.gutterText = appearance.usesPaper ? theme.textDim : theme.textSecondary
        style.gutterBackground = theme.inset
        style.currentLine = appearance.currentLine
        style.activeGutterText = theme.accent
        style.activeGutterFont = session.documentBoldFont
        style.boldFont = session.documentBoldFont
        style.italicFont = session.documentItalicFont
        style.boldItalicFont = session.documentBoldItalicFont
        style.minimumGutterWidth = 68
        style.scrollbarColor = appearance.thumb
        style.scrollbarWidth = 7
        style.scrollbarSpansGutter = true
        if !session.active.hasInvalidUTF8 && session.active.isLoaded {
            style.placeholder = "Empty file. Start typing."
        }
        return style
    }

    // MARK: - Bars

    private var findBar: some View {
        let theme = appearance.theme
        let hasMatches = session.find.search.count > 0
        let noResults = session.find.search.isActive && !hasMatches
        return VStack(padding: 4, spacing: 4) {
            HStack(alignment: .center, spacing: 2) {
                TextField(
                    text: Binding(
                        get: { session.find.query },
                        set: { session.find.query = $0; session.runSearch() }
                    ),
                    placeholder: "Find in document",
                    font: session.fonts.tab,
                    autoFocus: true,
                    selectionOnFocus: .all,
                    onCancel: { session.closeFind() },
                    onSubmit: { session.findNext() }
                )
                .frame(width: .pt(200))
                .flexShrink(1)
                .focused($session.findQueryFocused)
                .agentId("find-query")
                Text(matchLabel, color: noResults ? appearance.modified : theme.textSecondary,
                     font: session.fonts.status, lineLimit: 1)
                    .padding(EdgeInsets(leading: 6))
                    .frame(width: .pt(90 * appearance.scale))
                    .agentId("find-status")
                Text("Aa", color: session.find.caseSensitive ? .accent : .secondary, font: session.fonts.status,
                     align: .center, onClick: {
                         session.find.caseSensitive.toggle()
                         session.runSearch()
                     })
                    .frame(width: .pt(26 * appearance.scale), height: .pt(26 * appearance.scale))
                    .hoverBackground(theme.hover)
                    .cornerRadius(4)
                    .cursor(.pointer)
                    .tooltip("Match Case")
                    .agentId("find-case")
                findIcon(.arrowUp, enabled: hasMatches, tip: "Previous Match", id: "find-prev") {
                    session.findPrevious()
                }
                findIcon(.arrowDown, enabled: hasMatches, tip: "Next Match", id: "find-next") {
                    session.findNext()
                }
                findIcon(.cross, enabled: true, tip: "Close", id: "find-close") {
                    session.closeFind()
                }
            }
            if session.find.showsReplace, !session.active.hasInvalidUTF8 {
                HStack(alignment: .center, spacing: 4) {
                    TextField(
                        text: Binding(get: { session.find.replacement }, set: { session.find.replacement = $0 }),
                        placeholder: "Replace with",
                        font: session.fonts.tab,
                        onCancel: { session.closeFind() },
                        onSubmit: { session.replaceCurrent() }
                    )
                    .flexGrow(1)
                    .agentId("replace-text")
                    Button("Replace", font: session.fonts.status, isEnabled: hasMatches) { session.replaceCurrent() }
                        .agentId("replace-one")
                    Button("Replace All", font: session.fonts.status, isEnabled: hasMatches) { session.replaceAll() }
                        .agentId("replace-all")
                }
            }
        }
        .agentId("find-bar")
    }

    private func findIcon(
        _ mark: Mark.Kind, enabled: Bool, tip: String, id: String, action: @escaping () -> Void
    ) -> some View {
        let theme = appearance.theme
        return HStack(width: .pt(26 * appearance.scale), height: .pt(26 * appearance.scale), alignment: .center, spacing: 0,
                      onClick: enabled ? action : nil) {
            Spacer()
            Mark(mark, size: (mark == .cross ? 10 : 12) * appearance.scale, color: enabled ? theme.textSecondary : theme.textDim)
            Spacer()
        }
        .hoverBackground(enabled ? theme.hover : .clear)
        .cornerRadius(4)
        .cursor(enabled ? .pointer : .arrow)
        .tooltip(tip)
        .agentId(id)
    }

    private var matchLabel: String {
        let search = session.find.search
        guard search.isActive else { return "" }
        guard let current = search.currentIndex else { return "No results" }
        return "\(current + 1) of \(search.count)"
    }

    private var gotoBar: some View {
        HStack(padding: 6, alignment: .center, spacing: 6) {
            Text("Go to line", color: .muted)
            TextField(
                text: Binding(get: { session.gotoLine }, set: { session.gotoLine = $0 }),
                placeholder: "line number",
                font: session.fonts.tab,
                autoFocus: true,
                onSubmit: { session.performGoto() }
            )
            .frame(width: .pt(120))
            .focused($session.gotoFocused)
            .agentId("goto-line")
            Button("Go") { session.performGoto() }.agentId("goto-go")
            Button("Cancel") { session.closeGoto() }.agentId("goto-cancel")
        }
        .background(Environment.current.theme.panel)
    }

    /// The unsaved-changes question, in the window rather than in a dialog.
    /// A modal in another window would work, but this keeps the file it is asking about
    /// visible behind it — which is the information the answer depends on.
    private func unsavedBar(_ document: EditorDocument) -> some View {
        HStack(padding: 8, alignment: .center, spacing: 8) {
            Text("\(document.name) has unsaved changes.", color: .primary)
            Spacer()
            Button("Save and Close") { session.resolvePendingClose(save: true) }
                .agentId("unsaved-save")
            Button("Discard") { session.resolvePendingClose(save: false) }
                .agentId("unsaved-discard")
            Button("Cancel") { session.cancelPendingClose() }.agentId("unsaved-cancel")
        }
        .background(Environment.current.theme.selectionFill)
    }

    /// A save that would overwrite another program's change to the file,
    /// asked in the window like the unsaved-changes question.
    private func conflictBar(_ document: EditorDocument) -> some View {
        HStack(padding: 8, alignment: .center, spacing: 8) {
            Text("\(document.name) changed on disk since it was opened.", color: .primary)
            Spacer()
            Button("Overwrite") { session.overwriteChangedFile() }
                .agentId("conflict-overwrite")
            Button("Load from Disk") { session.takeChangedFile() }
                .agentId("conflict-load")
            Button("Cancel") { session.cancelSaveConflict() }.agentId("conflict-cancel")
        }
        .background(Environment.current.theme.selectionFill)
    }

    /// The notice — what the last action has to say — and a pending `C-x`,
    /// in the status bar after the file's name: a line of text in the bar
    /// every window already has, rather than a bar of its own that pushed
    /// the document down each time something had a word to say. The first
    /// line of a long one; all of it in the tooltip.
    @ViewBuilder
    private func statusNotice(theme: Theme) -> some View {
        let pending = session.findFile.chordPending
        if let notice = pending ? "C-x-" : session.notice, !notice.isEmpty {
            let line = notice.split(whereSeparator: \.isNewline).first.map(String.init) ?? notice
            HStack(flexGrow: 1, padding: 0, alignment: .center, spacing: 6) {
                Text(line, color: pending ? appearance.languageText : theme.textSecondary,
                     font: session.fonts.status, lineLimit: 1)
                    .flexShrink(1)
                    .tooltip(notice)
                    .agentId("notice")
                HStack(padding: 4, alignment: .center, onClick: {
                    if pending { session.findFile.resetChord() } else { session.notice = nil }
                }) {
                    Mark(.cross, size: 8, color: .dim)
                }
                .hoverBackground(theme.hover)
                .cornerRadius(4)
                .cursor(.pointer)
                .flexShrink(0)
                .agentId("notice-dismiss")
                Spacer()
            }
            .flexShrink(1)
            .padding(.horizontal, 6)
        } else {
            Spacer()
        }
    }

    /// Vim mode gets Vim's own command line under the status bar: the
    /// prompt, a note on what it would do, the keys of an unfinished command
    /// and the last message. The status bar gives up some height for it.
    private var showsVimCommandLine: Bool {
        session.vimEnabled && session.active.preview == nil && !session.active.showsPicture
            && (session.visibleDiff != nil || session.active.loadError == nil)
    }

    private func statusBar(_ appearance: EditorAppearance) -> some View {
        let theme = appearance.theme
        let showsVim = showsVimCommandLine
        return HStack(height: .pt((showsVim ? 34 : 46) * appearance.scale), padding: 0, alignment: .center, spacing: 6) {
            if let host = session.remoteHost {
                remoteChip(host: host, appearance)
            }
            if let preview = session.active.preview {
                Text(preview.tabTitle, color: theme.textSecondary, font: session.fonts.status)
                statusNotice(theme: theme)
            } else if session.active.showsPicture {
                pathLabel(theme: theme)
                statusNotice(theme: theme)
            } else {
                if showsVim {
                    let label = session.vimStatus
                    Text(label.hasPrefix("/") || label.hasPrefix("?") || label.hasPrefix(":") ? VimEditing.Mode.normal.rawValue : label, color: theme.accent, font: session.fonts.status)
                        .agentId("vim-mode")
                    if let register = session.vimRecording {
                        Text("recording @" + String(register), color: theme.accent, font: session.fonts.status)
                            .agentId("vim-recording")
                    }
                }
                pathLabel(theme: theme)
                statusNotice(theme: theme)
                if session.active.hasInvalidUTF8, session.active.isLoaded {
                    Text("Read-only · invalid UTF-8", color: theme.accent,
                         font: session.fonts.status, lineLimit: 1)
                        .flexShrink(1)
                        .agentId("status-invalid-utf8")
                }
                problemStatus(theme: theme)
                lineStatus(theme: theme)
                    .padding(.horizontal, 6)
                    .agentId("status-lines")
                Text(session.active.language.title, color: appearance.languageText, font: session.fonts.status)
                    .padding(EdgeInsets(top: 4, leading: 10, bottom: 4, trailing: 10))
                    .background(appearance.languageFill)
                    .cornerRadius(12)
                    .agentId("status-language")
                wrapButton(appearance)
            }
        }
        .padding(EdgeInsets(top: 0, leading: 20, bottom: 0, trailing: 14))
        .background(theme.panel)
    }

    /// Which machine the folder is on, and whether it is answering: a
    /// remote window must not pass for a local one.
    private func remoteChip(host: String, _ appearance: EditorAppearance) -> some View {
        let theme = appearance.theme
        let (dot, state): (Color, String) = switch session.remoteStatus {
        case .connected: (appearance.connected, "connected")
        case .reconnecting: (theme.accent, "reconnecting…")
        case .failed(let reason): (DiagnosticSeverity.error.defaultColor, "not connected: \(reason)")
        }
        let root = session.project?.tree.root.path ?? ""
        return HStack(padding: 0, alignment: .center, spacing: 7) {
            HStack(padding: 0) {}
                .frame(width: .pt(7), height: .pt(7))
                .background(dot)
                .cornerRadius(3.5)
            Text(host, color: appearance.languageText, font: session.fonts.statusEmphasis, lineLimit: 1)
        }
        .padding(EdgeInsets(top: 4, leading: 10, bottom: 4, trailing: 10))
        .background(appearance.languageFill)
        .cornerRadius(12)
        .flexShrink(0)
        .tooltip("\(host):\(root) — \(state)")
        .agentId("status-remote")
    }

    /// Errors and warnings in every file the editor knows about, as VS
    /// Code's status bar has them; a click opens the Problems view.
    private func problemStatus(theme: Theme) -> some View {
        let list = session.problemList
        let errors = String(list.errors), warnings = String(list.warnings)
        let font = session.fonts.status ?? FontStore.default
        let gap = 5 * appearance.scale, icon = 13 * appearance.scale
        let errorsWidth = font?.shapedRun(errors).width ?? 8
        let warningsWidth = font?.shapedRun(warnings).width ?? 8
        let width = icon * 2 + gap * 2 + errorsWidth + warningsWidth + 10
        return Canvas(label: "Problems status", width: .pt(width + 16),
                      height: .pt((font?.lineHeight ?? 16) + 8),
                      onTap: { [session] in session.toggleProblems() }) { draw, frame in
            guard let font else { return }
            let mid = frame.y + frame.h / 2
            let y = mid - font.lineHeight / 2
            var x = frame.x + 8
            for (severity, count, countWidth) in [(LavaUI.DiagnosticSeverity.error, errors, errorsWidth),
                                                  (.warning, warnings, warningsWidth)] {
                let lit = count != "0"
                draw.strokeIcon(ProblemsView.icon(severity), x: x, y: mid - icon / 2, size: icon,
                                color: lit ? severity.defaultColor : theme.textSecondary, strokeWidth: 1.8)
                x += icon + gap
                draw.text(count, x: x - 4, y: y, w: countWidth, h: font.lineHeight,
                          color: theme.textSecondary, font: font)
                x += countWidth + 10
            }
        }
        .hoverBackground(theme.hover)
        .hoverSnap()
        .cornerRadius(6)
        .cursor(.pointer)
        .tooltip("Problems (Ctrl+Shift+M)")
        .agentId("status-problems")
    }

    private func vimCommandLine(_ appearance: EditorAppearance) -> some View {
        let theme = appearance.theme
        let font = session.fonts.document ?? FontStore.default
        let diff = session.visibleDiff
        let message = session.vimMessage
        let error = DiagnosticSeverity.error.defaultColor
        return Canvas(label: "Vim command line", width: .pct(100),
                      height: .pt((font?.lineHeight ?? 18) + 8 * appearance.scale)) { draw, frame in
            guard let font else { return }
            // Read at paint time: the prompt changes with every key, and the
            // editor redraws for each one already.
            let controller = diff.map { $0.oldController.isFocused ? $0.oldController : $0.newController } ?? session.controller
            let prompt = controller.vimPrompt
            let pending = prompt.isEmpty ? controller.pendingVimInput : ""
            let y = frame.y + (frame.h - font.lineHeight) / 2
            let left = frame.x + 20 * appearance.scale
            let right = frame.x + frame.w - 14 * appearance.scale
            draw.pushClip(x: frame.x, y: frame.y, w: frame.w, h: frame.h)
            if !prompt.isEmpty {
                let promptWidth = font.shapedRun(prompt).width
                // The end being typed stays visible however long the prompt.
                let x = min(left, right - promptWidth - 200 * appearance.scale)
                // A block on the character at the cursor, behind the text.
                let cursor = min(controller.vimPromptCursor, prompt.count)
                let caretX = x + font.shapedRun(String(prompt.prefix(cursor))).width
                let under = cursor < prompt.count ? String(prompt.dropFirst(cursor).prefix(1)) : " "
                let cell = font.shapedRun(under).width
                draw.rect(x: caretX, y: y, w: cell, h: font.lineHeight, color: theme.accent.opacity(0.55))
                // `:`, `/` or `?` in the accent; `:s///c`'s question is all text.
                let lead = ":/?".contains(prompt.first!) ? String(prompt.prefix(1)) : ""
                draw.text(lead, x: x - 4, y: y, w: 20, h: font.lineHeight, color: theme.accent, font: font)
                let leadWidth = font.shapedRun(lead).width
                draw.text(String(prompt.dropFirst(lead.count)), x: x + leadWidth - 4, y: y, w: promptWidth,
                          h: font.lineHeight, color: theme.textPrimary, font: font)
                let endX = x + promptWidth
                if let hint = controller.vimPromptHint {
                    let label = "[" + hint.text + "]"
                    draw.text(label, x: endX + font.shapedRun(" ").width * 2 - 4, y: y, w: font.shapedRun(label).width,
                              h: font.lineHeight, color: hint.isError ? error : theme.textMuted, font: font)
                }
            } else if let message {
                draw.text(message, x: left - 4, y: y, w: right - left, h: font.lineHeight,
                          color: error, font: font)
            }
            if !pending.isEmpty {
                let label = pending.first == " "
                    ? (pending == " " ? "SPC" : "SPC " + pending.dropFirst()) : String(pending.suffix(24))
                let width = font.shapedRun(label).width
                draw.text(label, x: right - width - 4, y: y, w: width, h: font.lineHeight,
                          color: theme.textSecondary, font: font)
            }
            draw.popClip()
        }
        .background(theme.background)
        .agentId("vim-command-line")
    }

    private func lineStatus(theme: Theme) -> some View {
        let count = session.activeLineCount
        let formattedCount = count.formatted()
        let font = session.fonts.status ?? FontStore.default
        let widestDigit = (0...9).map(String.init).max {
            (font?.shapedRun($0).width ?? 0) < (font?.shapedRun($1).width ?? 0)
        } ?? "0"
        let lineSample = formattedCount.map { $0.isNumber ? widestDigit : String($0) }.joined()
        let width = font?.shapedRun("Ln \(lineSample) · \(formattedCount) lines").width ?? 126
        // Caret moves already redraw the editor. Read its line at paint time so
        // cursor navigation can update this label without rebuilding the window.
        return Canvas(label: "Line status", width: .pt(width + 4),
                      height: .pt(font?.lineHeight ?? 16)) { list, frame in
            guard let font else { return }
            let line = min(count, session.controller.caretLine() ?? 1)
            let label = "Ln \(line.formatted()) · \(formattedCount) lines"
            let labelWidth = font.shapedRun(label).width
            list.text(label, x: frame.x + frame.w - labelWidth - 4, y: frame.y,
                      w: frame.w, h: frame.h, color: theme.textSecondary, font: font)
        }
    }

    private func wrapButton(_ appearance: EditorAppearance) -> some View {
        let theme = appearance.theme
        let color = session.wraps ? appearance.languageText : theme.textSecondary
        return HStack(padding: 0, alignment: .center, spacing: 6, onClick: {
            session.wraps.toggle()
        }) {
            Mark(.textWrap, size: 13 * appearance.scale, color: color, lineWidth: 1.55)
            Text(session.wraps ? "Wrap" : "No wrap", color: color,
                 font: session.fonts.statusEmphasis)
        }
        .padding(EdgeInsets(top: 6 * appearance.scale, leading: 12 * appearance.scale, bottom: 6 * appearance.scale, trailing: 12 * appearance.scale))
        .background(session.wraps ? appearance.languageFill : .clear)
        .hoverBackground(theme.hover)
        .cornerRadius(15)
        .border(theme.border)
        .cursor(.pointer)
        .agentId("status-wrap")
    }

    /// The path owns the right-click menu and keeps the filename emphasized.
    private func pathLabel(theme: Theme) -> some View {
        let url = session.active.url
        // As wide as the path, not the bar: the notice follows it.
        return HStack(
            padding: 3,
            alignment: .center,
            spacing: 6,
            onPointer: { _, button in
                guard button == PointerButton.right else { return }
                pathMenuOpen = true
            }
        ) {
            Mark(.document, size: 14 * appearance.scale, color: theme.textSecondary, lineWidth: 1.55)
                .flexShrink(0)
            HStack(padding: 0, alignment: .center, spacing: 0) {
                if let url {
                    let directory = url.deletingLastPathComponent().path
                    Text(directory == "/" ? directory : directory + "/",
                         color: theme.textSecondary, font: session.fonts.status, lineLimit: 1)
                        .flexShrink(2)
                }
                Text(url?.lastPathComponent ?? "Unsaved",
                     color: theme.textPrimary, font: session.fonts.statusEmphasis, lineLimit: 1)
                    .flexShrink(1)
            }
            .flexShrink(1)
        }
        .flexShrink(1)
        .clipped()
        .hoverBackground(theme.hover)
        .cornerRadius(6)
        .cursor(.pointer)
        .agentId("status-path")
        .overlay(
            isPresented: $pathMenuOpen,
            alignment: .above,
            style: {
                var style = MenuBarStyle.standard(theme: theme).overlayStyle
                style.minWidth = 200
                return style
            }()
        ) {
            pathMenu(hasPath: url != nil, theme: theme)
        }
    }

    private func pathMenu(hasPath: Bool, theme: Theme) -> some View {
        MenuDropdownPanel(
            entries: [
                .item(MenuItemModel(
                    id: MenuID("path.reveal"),
                    title: "Open File Location",
                    isEnabled: hasPath
                )),
                .item(MenuItemModel(
                    id: MenuID("path.copy"),
                    title: "Copy File Path",
                    isEnabled: hasPath
                )),
            ],
            onActivate: { id in
                switch id.raw {
                case "path.reveal": session.revealActiveInFileManager()
                case "path.copy": session.copyActivePath()
                default: break
                }
                pathMenuOpen = false
            },
            style: .standard(theme: theme)
        )
    }
}

extension EditorView {
    /// A snapshot shares the window's register and pickers. Only a live
    /// document has a save target and offsets its language server understands.
    func documentVim(_ session: EditorSession, document: EditorController?) -> Self {
        var view = self
        view.vimLeaderCommands = WhichKeyCatalog.leaderCommands(includeNotes: !session.isRemote)
        view.cursorBlink = session.cursorBlink
        view.vimRegisters = session.vimEnabled ? session.vimRegisters : nil
        let markBuffer = document == nil ? nil : (session.visibleDiff?.documentID ?? session.active.id)
        if session.vimEnabled {
            view.vimFileMark = { session.vimMarkTarget($0, in: markBuffer) }
        }
        // `"%`: relative to the open folder when inside it, as Vim names a
        // file relative to its working directory.
        if document != nil, let url = (session.active.url ?? session.visibleDiff?.url)?.standardizedFileURL {
            let root = session.project.map { $0.tree.root.standardizedFileURL.path + "/" }
            view.vimFileName = root.flatMap { url.path.hasPrefix($0) ? String(url.path.dropFirst($0.count)) : nil }
                ?? url.path
        }
        if let markBuffer {
            let file = (session.active.url ?? session.visibleDiff?.url)?.standardizedFileURL
            let follow = view.followBuffer
            view.followBuffer = { state in
                session.rebaseVimMarks(in: markBuffer, file: file, state: state)
                follow?(state)
            }
        }
        if document === session.controller, session.eldocMode {
            view.onVimHover = { session.vimHoverMoved(to: $0) }
        }
        view.onVimStatus = {
            if session.vimStatus != $0 { session.vimStatus = $0 }
            // Vim keeps its last message until the next command or mode.
            if $0 != VimEditing.Mode.normal.rawValue, session.vimMessage != nil { session.vimMessage = nil }
        }
        view.onVimPending = {
            session.updateWhichKey(pending: $0)
        }
        func perform(_ action: VimAction) {
            switch action {
            case .sequence(let actions):
                actions.forEach(perform)
            case .recording(let register):
                session.vimRecording = register
            case .registers(let listing):
                session.vimRegisterListing = listing
            case .command("file.save") where document == nil:
                session.vimMessage = "This comparison is read-only."
            case .command(let id):
                session.commandMenu().resolve().actions.activate(MenuID(id))
            case .definition:
                if let offset = document?.caretOffset() { session.follow(at: offset) }
                else { session.vimMessage = "Go to Definition requires a working document." }
            case .notice(let message):
                session.vimMessage = message
            case .setMark(let name, let position):
                guard let markBuffer else {
                    session.vimMessage = "Set marks in an editable document."
                    return
                }
                session.vimMarks[name] = EditorVimMark(documentID: markBuffer, file: nil, position: position)
                session.vimMessage = nil
            case .jumpToMark(let name, let linewise):
                session.jumpToVimMark(name, linewise: linewise)
            case .closeTab(let write, let onlyIfModified, let force) where session.isSplit && document != nil:
                // Split, `:q` closes the pane, as Vim's closes the window. Its
                // tabs are not closed — they join the pane that takes focus —
                // so nothing unsaved is at stake.
                if write, !onlyIfModified || session.active.isModified {
                    guard session.save() else { return }
                }
                _ = force
                session.closePane()
            case .closeTab(let write, let onlyIfModified, let force):
                guard document != nil else { session.vimMessage = "This comparison has no file to close."; return }
                if write, !onlyIfModified || session.active.isModified {
                    guard session.save() else { return }
                }
                if !force, session.active.isModified {
                    session.vimMessage = "No write since last change (add ! to override)"
                    return
                }
                session.close(session.activeIndex)
            case .edit(let path, let force):
                if path.isEmpty {
                    if force {
                        session.commandMenu().resolve().actions.activate(MenuID("file.revert"))
                    } else if session.active.isModified {
                        session.vimMessage = "No write since last change (add ! to override)"
                    } else {
                        session.reload()
                    }
                    return
                }
                // As Vim reads a relative name: from the current file's
                // folder, else the project's.
                var expanded = path
                if expanded == "~" || expanded.hasPrefix("~/") {
                    expanded = NSHomeDirectory() + expanded.dropFirst()
                }
                let base = session.active.url?.deletingLastPathComponent() ?? session.project?.tree.root
                let url = expanded.hasPrefix("/") || base == nil
                    ? URL(fileURLWithPath: expanded) : URL(fileURLWithPath: expanded, relativeTo: base).standardizedFileURL
                session.open([url])
            case .switchTab(let next):
                session.cycleBuffers(forward: next)
            case .window(let command):
                session.performWindowCommand(command)
            }
        }
        view.onVimAction = perform
        return view
    }
}
