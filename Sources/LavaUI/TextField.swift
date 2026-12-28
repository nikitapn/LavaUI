/// Single-line editable text.
///
/// Step 1 of the plan's Phase 7 ladder: Latin, no IME, no multi-line. The
/// editing logic itself is `TextEditingState` in `LavaText` (pure, tested
/// headlessly); this type is only the view/node plumbing around it.
///
/// The buffer lives on the *node*, not in `@State`, because a `PrimitiveView`
/// has no body and so never goes through `CompositeNode`'s state transplant.
/// The node persists across rebuilds, which is the same guarantee.
///
/// Focus chrome comes from `Theme.focusRingStyle` by default (a full rounded
/// outline). Pass `focusRing:` / `focusRingWidth:` / `focusRingColor:` to
/// override per field — e.g. `.underline` for the historical top+bottom bars.
/// What a text control shows of its selection once focus has moved
/// elsewhere. Only focus moving inside the window counts: switching to
/// another window leaves every control's focus, and selection, as it was.
public enum UnfocusedSelection: Equatable, Sendable {
    /// The selection collapses to its caret when focus leaves. Right for a
    /// form, where a highlight left behind in the field before reads as the
    /// field still being the one typed into. `TextField`'s default.
    case cleared
    /// Kept, and drawn halfway to the background — the selection is still
    /// there for a command to act on, but plainly not where keys go.
    /// `EditorView`'s default, as in most code editors.
    case dimmed
    /// Kept and drawn as if focused.
    case kept
}

public struct TextField: PrimitiveView {
    /// The text being edited.
    @Binding public var text: String
    /// Dim text shown while the field is empty.
    public var placeholder: String
    /// The field's font, or `nil` for the environment's.
    public var font: UIFont?
    /// Called when Enter is pressed in a single-line field.
    public var onSubmit: (() -> Void)?
    /// Called instead of resigning focus when Escape is pressed.
    public var onCancel: (() -> Void)?
    /// When true, Enter inserts a newline instead of submitting, and the box
    /// grows to fit its lines. Hard line breaks only for now — soft wrap is a
    /// separate step, because a wrapped visual line is no longer a logical one
    /// and every index mapping has to account for that.
    public var isMultiline: Bool
    /// Height cap in rows when multi-line; the box grows up to this.
    public var maxLines: Int
    /// Wrap long lines to the field width instead of letting them overflow.
    public var wraps: Bool
    /// Take the caret as soon as this field appears.
    ///
    /// For the window whose entire purpose is one field — a launcher, a search
    /// overlay, a rename prompt. Without it the user has to click the box
    /// before typing, which is asking them to aim at something before saying
    /// what they want.
    ///
    /// Only on mount, and only when no other text is being typed in: a field
    /// that re-took focus on every reconcile would steal the caret back from
    /// wherever the user had since put it.
    public var autoFocus: Bool = false
    /// What is selected when focus arrives without a click — `autoFocus`, or
    /// a `.focused` flag set from code — so typing replaces a suggested value
    /// rather than appending to it: all of a new folder's offered name, a
    /// file's name up to its extension when renaming, all of an address
    /// after Ctrl+L. A click places the caret where it lands instead.
    public var selectionOnFocus: FocusSelection = .none

    /// What a field selects when it takes focus without a click.
    public enum FocusSelection: Equatable, Sendable {
        /// Nothing is selected.
        case none
        /// The whole text.
        case all
        /// The first this many characters: "report" of "report.pdf".
        case leading(Int)
        /// Nothing selected, the caret after the last character — a field
        /// that opens holding a path to add to, as a minibuffer does.
        case end
    }
    /// Overrides `Theme.focusRingStyle` when set.
    public var focusRing: FocusRingStyle?
    /// Width of the focus ring, overriding the theme's.
    public var focusRingWidth: Float?
    /// Colour of the focus ring, overriding the theme's.
    public var focusRingColor: Color?
    /// Whether the field draws its edge while it is not focused, overriding
    /// `Theme.restingOutline`. `nil` follows the theme — except that a field
    /// whose `focusRing` is `.none` is taken to want no chrome at all, and
    /// draws none unless this says `true`.
    public var restingOutline: Bool?
    /// Shows a dot per character instead of the text — a password.
    public var isSecure: Bool
    /// What happens to the selection when focus moves to another control.
    public var unfocusedSelection: UnfocusedSelection = .cleared
    /// Sees each key before the field does; returning true keeps it from the
    /// field. Set with `.onKey(_:)`.
    public var onKey: ((KeyEvent) -> Bool)?
    /// The same, told where the caret is. Set with `.onKey(_:)` taking a
    /// `KeyContext`.
    public var onKeyInContext: ((KeyEvent, KeyContext) -> Bool)?

    /// Where the caret is when a key arrives, for a handler that moves on at
    /// an edge: Right at the end of a search box to the buttons beside it.
    public struct KeyContext {
        public let caretAtStart: Bool
        public let caretAtEnd: Bool
        public let hasSelection: Bool
        fileprivate let moveToEnd: () -> Void

        /// Puts the caret after the last character. Text set through the
        /// binding next then keeps it there, as typed text would: a history
        /// entry recalled into the field is text to go on typing after.
        public func moveCaretToEnd() { moveToEnd() }
    }

    /// Creates a text field.
    /// - Parameters:
    /// - text: The text being edited.
    /// - placeholder: Dim text shown while the field is empty.
    /// - font: The field's font; `nil` uses the environment's.
    /// - multiline: Whether Enter inserts a newline rather than submitting.
    /// - maxLines: Most lines a multiline field grows to before it scrolls.
    /// - wraps: Whether a multiline field breaks long lines at its width.
    /// - autoFocus: Whether the field takes focus when it mounts.
    /// - selectionOnFocus: What focus without a click selects.
    /// - focusRing: The focus chrome; `nil` uses the theme's.
    /// - focusRingWidth: Width of the focus ring; `nil` uses the theme's.
    /// - focusRingColor: Colour of the focus ring; `nil` uses the theme's.
    /// - restingOutline: Whether the unfocused field draws its edge; `nil`
    ///   follows the theme.
    /// - secure: Shows a dot per character instead of the text, and refuses
    ///   copy, cut and undo. Single-line only.
    /// - onCancel: Called when Escape is pressed.
    /// - onSubmit: Called when Enter is pressed in a single-line field.
    public init(
        text: Binding<String>,
        placeholder: String = "",
        font: UIFont? = nil,
        multiline: Bool = false,
        maxLines: Int = 8,
        wraps: Bool = false,
        autoFocus: Bool = false,
        selectionOnFocus: FocusSelection = .none,
        focusRing: FocusRingStyle? = nil,
        focusRingWidth: Float? = nil,
        focusRingColor: Color? = nil,
        restingOutline: Bool? = nil,
        secure: Bool = false,
        onCancel: (() -> Void)? = nil,
        onSubmit: (() -> Void)? = nil
    ) {
        self._text = text
        self.placeholder = placeholder
        self.font = font
        self.isMultiline = multiline
        self.maxLines = maxLines
        self.wraps = wraps
        self.autoFocus = autoFocus
        self.selectionOnFocus = selectionOnFocus
        self.focusRing = focusRing
        self.focusRingWidth = focusRingWidth
        self.focusRingColor = focusRingColor
        self.restingOutline = restingOutline
        self.isSecure = secure && !multiline
        self.onCancel = onCancel
        self.onSubmit = onSubmit
    }

    /// The font the field draws with: `font`, or the environment's when that is `nil`.
    public var resolvedFont: UIFont? { font ?? Environment.current.font }

    public var dumpDetail: String {
        isSecure ? "\(text.count) hidden characters" : "\"\(text)\""
    }

    public func mountPrimitive() -> any AnyViewNode {
        let leaf = LeafNode(kind: .textField, label: "TextField", width: .auto, height: .auto)
        // The buffer first: `configure` copies it to `leaf.text`, which is
        // what the first layout measures. The other way round a field was
        // measured empty until its first rebuild.
        if isSecure {
            leaf.secureText = Array(text)
            leaf.editing = TextEditingState(LeafNode.masked(text.count))
        } else {
            leaf.editing = TextEditingState(text)
        }
        configure(leaf)
        leaf.installTextMeasure()
        // Not over another field being typed in, but over a focused list
        // yes: a rename prompt that opens from the file list is where the
        // keys should go next.
        if autoFocus, !FocusManager.isEditingText {
            leaf.focusSelf(binding: _text, onSubmit: onSubmit)
            Self.select(selectionOnFocus, in: leaf)
        }
        return leaf
    }

    private static func select(_ selection: FocusSelection, in leaf: LeafNode) {
        switch selection {
        case .none:
            break
        case .all:
            leaf.editing.selectAll()
        case .leading(let count):
            let text = leaf.editing.text
            let end = text.index(
                text.startIndex, offsetBy: min(max(0, count), text.count)
            )
            leaf.editing.setCursor(text.startIndex)
            leaf.editing.setCursor(end, extending: true)
        case .end:
            leaf.editing.moveToEnd()
        }
    }

    /// The same field, with `handler` seeing each key first — Down in a
    /// search field moving into its results, say. Return true for a key the
    /// handler used; anything else reaches the field as usual. Escape still
    /// reaches `onCancel` when the handler declines it.
    public func onKey(_ handler: @escaping (KeyEvent) -> Bool) -> TextField {
        var copy = self
        copy.onKey = handler
        return copy
    }

    /// The same field, with `handler` seeing each key first and where the
    /// caret is. Runs after a plain `onKey(_:)` handler that declined it.
    public func onKey(_ handler: @escaping (KeyEvent, KeyContext) -> Bool) -> TextField {
        var copy = self
        copy.onKeyInContext = handler
        return copy
    }

    /// The same field, doing `policy` with its selection when focus leaves.
    public func unfocusedSelection(_ policy: UnfocusedSelection) -> TextField {
        var copy = self
        copy.unfocusedSelection = policy
        return copy
    }

    public func reconcilePrimitive(_ node: any AnyViewNode) -> any AnyViewNode {
        guard let leaf = node as? LeafNode, leaf.kind == .textField else {
            return mountPrimitive()
        }
        // Turning masking on or off is a different field, not an edit.
        guard isSecure == (leaf.secureText != nil) else { return mountPrimitive() }
        // The binding is the source of truth for *content*; the node owns the
        // cursor. Only resync when the outside value actually diverged, or an
        // in-progress edit would have its caret reset on every frame.
        if let real = leaf.secureText {
            if String(real) != text {
                leaf.secureText = Array(text)
                leaf.editing.setText(LeafNode.masked(text.count), keepingCursor: true)
            }
        } else if leaf.editing.text != text {
            // A caret at the end stays at the end: text the app rewrote
            // under it — a path completed to `src/render/` — is text to go
            // on typing after, not a place in the middle to keep.
            let atEnd = !leaf.editing.hasSelection && leaf.editing.focus == leaf.editing.text.endIndex
            leaf.editing.setText(text, keepingCursor: !atEnd)
        }
        configure(leaf)
        if !leaf.usesTextMeasure { leaf.installTextMeasure() }
        leaf.markMeasureDirty()
        return leaf
    }

    private func configure(_ leaf: LeafNode) {
        let theme = Environment.current.theme
        leaf.theme = theme
        leaf.font = resolvedFont
        leaf.color = .primary
        leaf.placeholder = placeholder
        leaf.fillColor = theme.inset
        leaf.cornerRadius = theme.cornerRadius
        leaf.focusRingStyle = focusRing
        leaf.focusRingWidth = focusRingWidth
        leaf.focusRingColor = focusRingColor
        leaf.restingOutline = restingOutline
        leaf.observeFocusLoss(unfocusedSelection)
        // Measure against the placeholder when empty so an empty field still
        // reserves a sensible line box.
        leaf.text = leaf.editing.text.isEmpty ? placeholder : leaf.editing.text
        leaf.minWidth = 80
        // The I-beam is what says "you can put a caret here" before anything is
        // clicked. It also makes this leaf a hit-testable scene node, which a
        // field that draws no hover fill was not — the cost of the affordance,
        // paid per field. See `View.cursor(_:)`.
        leaf.cursor = .text
        leaf.isMultiline = isMultiline
        leaf.maxLines = maxLines
        leaf.wraps = wraps && isMultiline
        let cancel = onCancel, handler = onKey, inContext = onKeyInContext
        leaf.keyInterceptor = cancel == nil && handler == nil && inContext == nil ? nil : { [weak leaf] event in
            if let handler, handler(event) { return true }
            if let inContext, let leaf {
                let editing = leaf.editing
                let context = KeyContext(
                    caretAtStart: !editing.hasSelection && editing.focus == editing.text.startIndex,
                    caretAtEnd: !editing.hasSelection && editing.focus == editing.text.endIndex,
                    hasSelection: editing.hasSelection,
                    moveToEnd: { [weak leaf] in leaf?.editing.moveToEnd() })
                if inContext(event, context) { return true }
            }
            guard let cancel, event.key == KeyCode.escape else { return false }
            cancel()
            return true
        }
        // No wrapping or sizing here: only the Yoga measure callback knows
        // the resolved width, and setting `height` after installTextMeasure()
        // has forced it to .auto never reached Yoga anyway.

        let binding = _text
        let submit = onSubmit
        // What `.focused($flag)` calls: the focus a click gives, with the
        // selection `autoFocus` would make rather than a caret at a pointer.
        let selection = selectionOnFocus
        FocusTargets.register(leaf.id) { [weak leaf] in
            guard let leaf else { return }
            leaf.focusSelf(binding: binding, onSubmit: submit)
            Self.select(selection, in: leaf)
            ViewInvalidation.markNeedsRedraw()
        }

        // Press: focus, place the caret, and start a drag session.
        leaf.onClickLocal = { [weak leaf] localX, localY, originX, originY, _, _ in
            guard let leaf, let run = leaf.shapedRun() else { return }
            leaf.focusSelf(binding: binding, onSubmit: submit)

            // Through the slide: the glyph under the pointer is `scrollX` further
            // along the row than the pointer is along the box.
            let textX = localX + leaf.scrollX
            let hit = leaf.index(atLocalX: textX, localY: Double(localY))
                ?? run.index(atX: textX - leaf.textInset)
            let clicks = ClickCounter.register(x: originX + localX, y: originY + localY)

            if clicks >= 2 {
                // Double click selects the word; a third would select all, but
                // that is left out until it is asked for.
                leaf.editing.selectWord(at: hit)
            } else {
                leaf.editing.setCursor(hit)
                // Capture so the selection keeps extending once the pointer
                // leaves the field — otherwise the hit test simply misses.
                PointerCapture.capture(
                    leaf.id,
                    onMove: { [weak leaf] wx, wy in
                        guard let leaf, let run = leaf.shapedRun() else { return }
                        let lx = wx - originX + leaf.scrollX
                        let ly = wy - originY
                        let target = leaf.index(atLocalX: lx, localY: Double(ly))
                            ?? run.index(atX: lx - leaf.textInset)
                        leaf.editing.setCursor(target, extending: true)
                        // Past either edge the selection reaches text the box
                        // is not showing, and the row slides to follow it.
                        if let font = leaf.font ?? FontStore.default {
                            leaf.scrollToCaretX(font: font)
                        }
                        CaretBlink.noteEdit()
                        // Selection lives on the retained node, not the bound
                        // text — see the identical note in EditorView.
                        ViewInvalidation.markNeedsRedraw()
                    }
                )
            }
            CaretBlink.noteEdit()
            ViewInvalidation.markNeedsRedraw()
        }
    }
}

/// What a wrap pass should do with the scroll offset it inherits.
enum WrapAnchor {
    /// Leave it. Caret-follow will place the box after the edited rows are rebuilt.
    case none
    /// Keep whichever logical line is at the top there. Rows above the
    /// viewport multiply as they are broken, and this is what stops the text
    /// creeping upward under the reader while that happens.
    case hold
    /// Bring this logical line to the top — the row table is about to mean
    /// something different, so the offset naming it cannot survive.
    case line(Int)
}

extension LeafNode {
    /// Horizontal padding inside a field, matching the draw-side inset.
    var textInset: Float { theme.controlPadding }

    /// Shapes the current buffer for caret/selection maths. Cached on `UIFont`,
    /// so this is a dictionary hit on all but the first call per string.
    func shapedRun() -> ShapedRun? {
        guard let font = font ?? FontStore.default else { return nil }
        return font.shapedRun(editing.text)
    }

    /// Recomputes row boundaries for the current text (and, while wrapping,
    /// width) and installs them on the editing state so navigation follows
    /// what is drawn.
    ///
    /// Called from layout rather than from draw: `moveUp`/`moveDown` consult
    /// these, so they have to exist before a key is handled, not just before
    /// pixels are produced. Guarded on text/width identity in both branches —
    /// `editing.layout` is read many times per frame (caret, hit test,
    /// gutter, decorations), and without this, "no wrap" meant `layout`
    /// fell back to rescanning the whole buffer character by character on
    /// *every* one of those reads, not just when it actually changed.
    func refreshVisualRows(availableWidth: Float) {
        if wraps, let f = font ?? FontStore.default, availableWidth > 0 {
            let textNow = editing.text
            let widthMoved = abs(availableWidth - lastMeasuredWidth) > 0.5
            let replanned = widthMoved || textNow != lastWrappedText
            // A pass still owes work even when nothing moved: the plan below
            // leaves most of the file unbroken and finishes it over the next
            // few frames.
            guard replanned || wrapUnmeasured > 0 || pendingFontAnchor != nil else { return }
            let previousWidth = lastMeasuredWidth
            let previousText = lastWrappedText
            lastMeasuredWidth = availableWidth
            lastWrappedText = textNow

            // The gutter is not part of the wrap width. Zero for a text
            // field, which is why this expression serves both.
            let inner = max(8, availableWidth - gutterWidth - textInset * 2)
            // An edit shifts every offset after it; a held anchor would name
            // the wrong character.
            if textNow != previousText { resizeAnchor = nil }
            // A different width re-breaks every line, so the row a scroll
            // offset names is about to mean different text. What stays put is
            // the text the reader is looking at — the caret if it is on
            // screen, else the middle of the view — at the same height on
            // screen. Not the top: holding the top kept the line numbers still
            // while every paragraph below it grew or shrank, so what was being
            // read slid off the bottom of the window as it narrowed. The
            // paragraphs reflow around the anchor instead, and the line numbers
            // are what move.
            var resizing: (offset: Int, screenY: Float)?
            if widthMoved, previousWidth > 0, pendingTopLine == nil, pendingFontAnchor == nil {
                resizing = readingAnchor(lineHeight: f.lineHeight)
            }
            var anchor: WrapAnchor
            if let line = pendingTopLine {
                anchor = .line(line)
                pendingTopLine = nil
            } else {
                // An edit follows the caret once the new wrapped rows are
                // installed. A refinement moves nothing the reader asked to
                // move, so it holds.
                anchor = replanned ? .none : .hold
            }
            if replanned {
                planWrap(
                    text: textNow, previous: wrapPlanText, widthMoved: widthMoved,
                    inner: inner, font: f
                )
            }
            // Break the destination before mapping a character offset into
            // visual rows, even deep inside one long logical line. The window
            // a pass breaks reaches a screenful and a margin past its anchor
            // line either side, so an anchor anywhere on screen is covered.
            if let position = pendingFontAnchor {
                anchor = .line(logicalLine(containingOffset: position.offset))
            } else if let resizing {
                anchor = .line(logicalLine(containingOffset: resizing.offset))
            }
            breakWrapWindow(font: f, inner: inner, anchor: anchor)
            installWrapRows()
            restoreFontAnchor(font: f)
            if let resizing {
                let row = editing.layout.rowIndex(ofOffset: resizing.offset)
                scrollY = max(0, documentY(ofRow: row, lineHeight: f.lineHeight) - Double(resizing.screenY))
                resizeAnchor = resizing
            }
            return
        }

        // No wrapping: one row per logical line, cached the same way.
        guard editing.text != lastLogicalRowsText || pendingTopLine != nil || pendingFontAnchor != nil else { return }
        seedLogicalRows()
        // Row *is* line here, so bringing a line back to the top is a
        // multiplication. Without it, turning wrapping off left an offset
        // measured in wrapped rows naming a line four times further down —
        // and on a long file, the clamp turned that into the end of it.
        if let line = pendingTopLine {
            pendingTopLine = nil
            if let f = font ?? FontStore.default {
                scrollY = max(0, documentY(ofRow: line, lineHeight: f.lineHeight))
            }
        }
        if let font = font ?? FontStore.default { restoreFontAnchor(font: font) }
    }

    /// The text a resize keeps in place, and how far below the top of the
    /// view it is: the caret when it is on screen — it is where the reader's
    /// attention is — else the row in the middle of the view.
    ///
    /// In the middle of a drag, the one the drag started on, for as long as it
    /// is still where the drag left it. Taking a fresh one at every step
    /// would anchor on the start of whatever row is there now, which is a
    /// little earlier each time and drifts the text over a long drag.
    private func readingAnchor(lineHeight: Float) -> (offset: Int, screenY: Float)? {
        let rows = editing.layout.rows
        guard !rows.isEmpty, lineHeight > 0 else { return nil }
        let visible = max(lineHeight, viewportHeight - textInset * 2)

        // Still held while its row is within a row of where it was put. Not
        // "while `scrollY` is unchanged": between two steps of a drag the
        // background refinement breaks rows above the view and moves
        // `scrollY` to keep the view still, which is not the reader
        // scrolling. A real scroll moves the held text away from its height.
        if let held = resizeAnchor {
            let row = editing.layout.rowIndex(ofOffset: held.offset)
            let screenY = self.screenY(ofRow: row, lineHeight: lineHeight)
            if abs(screenY - held.screenY) < lineHeight { return held }
        }
        resizeAnchor = nil

        let caret = focusOffset()
        let caretRow = editing.layout.rowIndex(ofOffset: caret)
        let caretY = screenY(ofRow: caretRow, lineHeight: lineHeight)
        if caretY >= 0, caretY + lineHeight <= visible {
            return (caret, caretY)
        }
        let middle = min(rows.count - 1, max(0, row(atScreenY: visible / 2, lineHeight: lineHeight)))
        return (rows[middle].lowerBound, screenY(ofRow: middle, lineHeight: lineHeight))
    }

    /// The logical line a character offset is on.
    private func logicalLine(containingOffset offset: Int) -> Int {
        let lines = logicalLineIndex.rows
        var low = 0
        var high = lines.count
        while low < high {
            let mid = (low + high) / 2
            if lines[mid].lowerBound <= offset { low = mid + 1 }
            else { high = mid }
        }
        return max(0, low - 1)
    }

    private func restoreFontAnchor(font: UIFont) {
        guard let anchor = pendingFontAnchor else { return }
        pendingFontAnchor = nil
        let row = editing.layout.rowIndex(ofOffset: anchor.offset)
        let top = documentY(ofRow: row, lineHeight: font.lineHeight)
        if pendingAnchorCentred {
            pendingAnchorCentred = false
            // As `placeCaretRow(.center)` does; the bottom is clamped at emit.
            let visible = viewportHeight > 0 ? max(font.lineHeight, viewportHeight - textInset * 2)
                : Float(max(1, maxLines)) * font.lineHeight
            scrollY = max(0, top - Double(max(0, (visible - font.lineHeight) / 2)))
            return
        }
        scrollY = max(0, top + Double(anchor.fraction) * Double(font.lineHeight))
    }

    // MARK: Soft wrap, one window at a time

    /// How long a frame will spend breaking lines it does not need yet.
    ///
    /// The file still gets wrapped — the row table every consumer reads has
    /// to cover all of it, and a row has to cover real text, so there is no
    /// honest way to leave a hole in the middle. What this buys is that none
    /// of it lands between a keystroke and the frame that answers it: the
    /// window is exact immediately, and the document's height settles over
    /// however many frames it takes.
    ///
    /// A time budget rather than a line count, because a line's cost is its
    /// length and a fixed count is either a stall on a log or pointlessly
    /// timid on source. Four milliseconds leaves the rest of a 60 Hz frame
    /// for everything else, so the settling is invisible instead of being a
    /// shorter stall in a different place.
    /// A `var` so a test can separate the two halves: at zero, a pass
    /// measures what is on screen and nothing else, which is exactly the
    /// state the window has to be correct in.
    nonisolated(unsafe) static var wrapBudget: Double = 0.004

    /// Lines broken between clock reads, so the timing is not most of the
    /// cost of the loop it is timing.
    private static let wrapBudgetGranularity = 32

    /// Lines broken either side of the viewport, so a small scroll finds its
    /// rows already there rather than waiting for the next pass.
    private static let wrapMargin = 64

    /// Rebuilds the per-line plan for a new buffer or a new width, breaking
    /// nothing: every line that cannot be reused gets provisional rows
    /// covering it whole — as many as it is expected to break into — and is
    /// queued.
    private func planWrap(
        text: String, previous: String, widthMoved: Bool, inner: Float, font: UIFont
    ) {
        // One scan for both coordinate systems, and the one `afterEdit` has
        // just done when it is still current.
        let index = lastLogicalRowsText == text && !logicalLineIndex.rows.isEmpty
            ? logicalLineIndex : VisualLayout.lineIndex(text)
        logicalLineIndex = index
        let ranges = index.rows

        // A different width breaks every line somewhere else, so nothing
        // survives it. An edit leaves all but one line alone.
        let reusableRows = widthMoved ? [] : wrapCacheRows
        let reusableMeasured = widthMoved ? [] : wrapMeasured
        let (head, tail) = reusableSpan(
            previous: previous, text: text, index: index,
            previousLines: reusableRows.count
        )

        // Taken before the table it reads is replaced below. Only a new width
        // makes a new estimate: at the same width an edit re-plans, and an
        // estimate that changed under the lines it was not about would move
        // every unbroken row above the view — which an edit does not anchor.
        let perRow = abs(inner - wrapInner) < 0.5 && wrapPerRow > 0
            ? wrapPerRow : charactersPerRow(inner: inner, font: font)
        wrapInner = inner
        wrapPerRow = perRow

        var rows: [[Range<Int>]] = []
        var measured: [Bool] = []
        rows.reserveCapacity(ranges.count)
        measured.reserveCapacity(ranges.count)
        var unmeasured = 0

        for line in ranges.indices {
            let reusedAt: Int?
            if line < head {
                reusedAt = line
            } else if line >= ranges.count - tail {
                reusedAt = reusableRows.count - (ranges.count - line)
            } else {
                reusedAt = nil
            }
            if let reusedAt, reusableRows.indices.contains(reusedAt),
               reusableMeasured.indices.contains(reusedAt), reusableMeasured[reusedAt]
            {
                rows.append(reusableRows[reusedAt])
                measured.append(true)
            } else if let reusedAt, reusableRows.indices.contains(reusedAt),
                      reusableMeasured.indices.contains(reusedAt)
            {
                // Unchanged and still unbroken: the same estimate as before,
                // so its share of the rows above the view does not move.
                rows.append(reusableRows[reusedAt])
                measured.append(false)
                unmeasured += 1
            } else {
                rows.append(Self.provisionalRows(length: ranges[line].count, perRow: perRow))
                measured.append(false)
                unmeasured += 1
            }
        }

        wrapCacheRows = rows
        wrapMeasured = measured
        wrapUnmeasured = unmeasured
        wrapCursor = 0
        wrapPlanText = text
    }

    /// About how many characters a row holds at `inner`, for the lines a pass
    /// has not broken yet.
    ///
    /// Those used to be one row each, so the document was as many rows short
    /// as its unbroken lines had wraps. The text on screen never showed it —
    /// the window is always broken exactly, and the anchor is placed in it —
    /// but the scroll offset is counted in rows, so for as long as a resize
    /// lasted the offset and the scrollbar's thumb swung by a few hundred
    /// rows from one frame to the next, as each pass broke a different share
    /// of the file. An estimate close to the real breaks keeps the total, and
    /// the thumb, where they will settle.
    ///
    /// Measured from the table being replaced — its full rows, every row of a
    /// wrapped line but the last — and scaled by the change in width; from
    /// the font when there is nothing measured to go on.
    private func charactersPerRow(inner: Float, font: UIFont) -> Double {
        var characters = 0
        var full = 0
        if wrapInner > 0, wrapCacheRows.count == wrapMeasured.count {
            // A sample, not the file: a couple of thousand full rows give the
            // same average as all of them, and this runs on the frame a
            // resize is already paying for.
            for (line, broken) in wrapCacheRows.enumerated()
            where wrapMeasured[line] && broken.count > 1 {
                for row in broken.dropLast() { characters += row.count }
                full += broken.count - 1
                if full >= 2048 { break }
            }
        }
        if full >= 8 {
            return max(1, Double(characters) / Double(full) * Double(inner / wrapInner))
        }
        let sample = "the quick brown fox jumps over the lazy dog "
        let advance = font.shapedRun(sample).width / Float(sample.count)
        return max(1, Double(inner / max(1, advance)))
    }

    /// `length` characters cut into the number of rows `perRow` says they
    /// will break into. Real text, every row of it — a row table cannot have
    /// holes — just not real break points, which the pass supplies later.
    static func provisionalRows(length: Int, perRow: Double) -> [Range<Int>] {
        let count = max(1, Int((Double(length) / perRow).rounded(.up)))
        guard count > 1 else { return [0..<length] }
        return (0..<count).map { (length * $0 / count)..<(length * ($0 + 1) / count) }
    }

    /// How many lines at each end of the buffer kept the rows they had.
    ///
    /// Found by comparing the two buffers as bytes, not by splitting them
    /// into lines and comparing those. Splitting materialises a `Substring`
    /// per line — 11,631 of them on a 4 MB log, on every keystroke — and then
    /// walks them one at a time to reach a conclusion a single memcmp-speed
    /// pass reaches: an edit is one contiguous splice, so the bytes before it
    /// and the bytes after it are unchanged, and the lines those bytes fall
    /// in are the lines that kept their rows.
    ///
    /// The two ends cannot overlap — the suffix search is bounded by what the
    /// prefix already claimed — so a line is never counted as reusable from
    /// both directions at once.
    private func reusableSpan(
        previous: String, text: String, index: LineIndex, previousLines: Int
    ) -> (head: Int, tail: Int) {
        guard previousLines > 0, !previous.isEmpty, !index.byteRanges.isEmpty else {
            return (0, 0)
        }
        let span: (head: Int, tail: Int)? = previous.utf8.withContiguousStorageIfAvailable { old in
            text.utf8.withContiguousStorageIfAvailable { new -> (Int, Int)? in
                guard let oldBase = old.baseAddress, let newBase = new.baseAddress else {
                    return nil
                }
                let a = UnsafeRawPointer(oldBase)
                let b = UnsafeRawPointer(newBase)
                let word = MemoryLayout<UInt64>.size
                let limit = min(old.count, new.count)

                // Eight bytes at a time, then bytes for the last partial
                // word. A keystroke leaves megabytes identical on both sides
                // of itself, so this loop *is* the cost of locating it — one
                // byte per iteration made finding one deleted character take
                // 2.3 ms on a 4 MB log. The answer is the same either way;
                // the word loop only stops at the word containing the first
                // difference, and the byte loop below finds it exactly.
                var prefix = 0
                while prefix + word <= limit,
                      a.loadUnaligned(fromByteOffset: prefix, as: UInt64.self)
                          == b.loadUnaligned(fromByteOffset: prefix, as: UInt64.self)
                { prefix += word }
                while prefix < limit, old[prefix] == new[prefix] { prefix += 1 }

                var suffix = 0
                let tailLimit = limit - prefix
                while suffix + word <= tailLimit,
                      a.loadUnaligned(
                          fromByteOffset: old.count - suffix - word, as: UInt64.self
                      ) == b.loadUnaligned(
                          fromByteOffset: new.count - suffix - word, as: UInt64.self
                      )
                { suffix += word }
                while suffix < tailLimit,
                      old[old.count - 1 - suffix] == new[new.count - 1 - suffix]
                { suffix += 1 }

                return (prefix, new.count - suffix)
            } ?? nil
        } ?? nil
        guard let (prefixEnd, suffixStart) = span else { return (0, 0) }

        // The line the change starts in is itself changed, so reuse stops
        // before it; likewise the line the common suffix starts in.
        let firstTouched = index.line(atByte: prefixEnd)
        let lastTouched = index.line(atByte: suffixStart)
        let lineCount = index.rows.count
        let head = max(0, min(firstTouched, lineCount))
        let tail = max(0, min(lineCount - 1 - lastTouched, lineCount - head))
        return (head, tail)
    }

    /// Breaks what the viewport can reach, then a chunk of what is left.
    ///
    /// `anchored` holds the logical line at the top of the box still: rows
    /// above the viewport multiply as they are broken, and without this the
    /// text would creep upward under the reader for as long as the
    /// refinement ran. It is off for the pass that follows a re-plan, where
    /// the caret drives the scroll instead.
    private func breakWrapWindow(font: UIFont, inner: Float, anchor: WrapAnchor) {
        guard !wrapCacheRows.isEmpty else { return }
        let lineHeight = font.lineHeight
        let anchorRow = max(0, row(atScreenY: 0, lineHeight: lineHeight))

        // Which line to keep at the top of the box, and how far into it.
        let held: (line: Int, sub: Int, fraction: Float)?
        switch anchor {
        case .none:
            held = nil
        case .hold:
            let line = wrapLine(containingRow: anchorRow)
            held = (
                line, anchorRow - wrapFirstRow(ofLine: line),
                -screenY(ofRow: anchorRow, lineHeight: lineHeight)
            )
        case .line(let requested):
            // From the top of that line: the row the offset used to name
            // belonged to a table that no longer exists, and so did the
            // fraction of a row it was part way through.
            held = (max(0, min(requested, wrapCacheRows.count - 1)), 0, 0)
        }
        // Move the box there *before* choosing what to break, so the window is
        // the one the reader is about to be looking at rather than the one
        // they were.
        if let held {
            scrollY = max(0, documentY(ofRow: wrapFirstRow(ofLine: held.line) + held.sub, lineHeight: lineHeight))
        }
        let anchorLine = held?.line ?? wrapLine(containingRow: anchorRow)
        guard wrapUnmeasured > 0 else {
            applyWrapAnchor(held, lineHeight: lineHeight)
            return
        }

        // Every line contributes at least one row, so a viewport `n` rows tall
        // can never show more than `n` lines starting at the anchor. Measuring
        // that many, plus a margin either side, is what makes the window
        // exact rather than nearly exact.
        // `viewportHeight` is set by emit, so on the very first pass it is
        // still zero; the row cap the editor was built with stands in.
        let box = max(viewportHeight, Float(maxLines) * lineHeight)
        let onScreen = Int(max(0, box) / lineHeight) + 2
        let first = max(0, anchorLine - Self.wrapMargin)
        let last = min(wrapCacheRows.count - 1, anchorLine + onScreen + Self.wrapMargin)
        if first <= last {
            for index in first...last { breakWrapLine(index, font: font, inner: inner) }
        }

        // Then whatever is next, so the scrollbar and the box height converge.
        if Self.wrapBudget > 0 {
            let deadline = FrameScheduler.now() + Self.wrapBudget
            var sinceClockRead = 0
            while wrapCursor < wrapCacheRows.count {
                if !wrapMeasured[wrapCursor] {
                    breakWrapLine(wrapCursor, font: font, inner: inner)
                    sinceClockRead += 1
                    if sinceClockRead >= Self.wrapBudgetGranularity {
                        sinceClockRead = 0
                        if FrameScheduler.now() >= deadline { wrapCursor += 1; break }
                    }
                }
                wrapCursor += 1
            }
        }

        applyWrapAnchor(held, lineHeight: lineHeight)
        // One more frame, until there is nothing left to break. Not a body
        // rebuild: nothing the app owns has changed, only how much of the
        // buffer this leaf has looked at.
        if wrapUnmeasured > 0 { ViewInvalidation.markNeedsRedraw() }
    }

    /// Puts the held line back at the top now that its rows are real.
    private func applyWrapAnchor(
        _ held: (line: Int, sub: Int, fraction: Float)?, lineHeight: Float
    ) {
        guard let held, wrapCacheRows.indices.contains(held.line) else { return }
        let sub = min(held.sub, max(0, wrapCacheRows[held.line].count - 1))
        let row = wrapFirstRow(ofLine: held.line) + sub
        scrollY = max(0, documentY(ofRow: row, lineHeight: lineHeight) + Double(held.fraction))
    }

    private func breakWrapLine(_ index: Int, font: UIFont, inner: Float) {
        guard wrapMeasured.indices.contains(index), !wrapMeasured[index] else { return }
        // Shaping is what this whole plan exists to defer: it is the cost of
        // the line, and there are as many lines as there are lines.
        PerfCounters.lineWraps += 1
        let s = wrapLineText(index)
        let advances = font.shapedRun(s).characterAdvances
        wrapCacheRows[index] = SoftWrap.rows(text: s, advances: advances, maxWidth: inner)
        wrapMeasured[index] = true
        wrapUnmeasured -= 1
    }

    /// Characters in a logical line, from the scan rather than from a fresh
    /// `count` — that would be a grapheme walk per line, O(buffer) across the
    /// install and paid even when every line came out of the cache.
    private func lineLength(_ index: Int) -> Int {
        let rows = logicalLineIndex.rows
        return rows.indices.contains(index) ? rows[index].count : 0
    }

    /// One line, cut out of the buffer by its byte range.
    ///
    /// Decoding the bytes rather than slicing with a `String.Index`: reaching
    /// a line by index means walking there, and a plan that breaks lines all
    /// over a 4 MB buffer would pay that walk for each of them.
    private func wrapLineText(_ index: Int) -> String {
        let ranges = logicalLineIndex.byteRanges
        guard ranges.indices.contains(index) else { return "" }
        let range = ranges[index]
        let sliced: String? = editing.text.utf8.withContiguousStorageIfAvailable {
            String(decoding: UnsafeBufferPointer(rebasing: $0[range]), as: UTF8.self)
        }
        return sliced ?? String(
            decoding: editing.text.utf8.dropFirst(range.lowerBound).prefix(range.count),
            as: UTF8.self
        )
    }

    /// Which logical line row `target` falls in, over the plan as it stands.
    ///
    /// A running sum rather than the installed `rowLogicalLine`, because this
    /// is asked *between* a re-plan and the install that follows it, when that
    /// table still describes the previous buffer.
    private func wrapLine(containingRow target: Int) -> Int {
        var row = 0
        for (index, broken) in wrapCacheRows.enumerated() {
            row += broken.count
            if row > target { return index }
        }
        return max(0, wrapCacheRows.count - 1)
    }

    private func wrapFirstRow(ofLine line: Int) -> Int {
        var row = 0
        for index in 0..<min(line, wrapCacheRows.count) { row += wrapCacheRows[index].count }
        return row
    }

    /// Flattens the plan into the row table everything else reads.
    private func installWrapRows() {
        var total = 0
        for broken in wrapCacheRows { total += broken.count }

        var rows: [Range<Int>] = []
        var logicalLine: [Int] = []
        var columnStart: [Int] = []
        rows.reserveCapacity(total)
        logicalLine.reserveCapacity(total)
        columnStart.reserveCapacity(total)

        var base = 0
        for (index, broken) in wrapCacheRows.enumerated() {
            for r in broken {
                rows.append((base + r.lowerBound)..<(base + r.upperBound))
                logicalLine.append(index)
                columnStart.append(r.lowerBound)
            }
            // From the byte scan, not from a fresh `line.count`: that would be
            // a grapheme walk per line, O(buffer) across the loop and paid
            // even on a pass where every line came out of the cache.
            base += lineLength(index) + 1  // + the newline that ended it
        }
        editing.setVisualRows(rows)
        rowsReplaced()
        rowLogicalLine = logicalLine
        rowColumnStart = columnStart
    }

    /// Logical line holding visual row `row`. Identity while not wrapping.
    func logicalLine(ofRow row: Int) -> Int {
        rowLogicalLine.indices.contains(row) ? rowLogicalLine[row] : row
    }

    /// Where `row` starts within its own logical line. Zero while not wrapping.
    func columnStart(ofRow row: Int) -> Int {
        rowColumnStart.indices.contains(row) ? rowColumnStart[row] : 0
    }

    /// True when `row` is where its logical line begins — the only row that
    /// gets a number in the gutter, so continuation rows read as continuations
    /// rather than as lines of their own.
    func isLineStart(ofRow row: Int) -> Bool {
        guard !rowLogicalLine.isEmpty else { return true }
        guard row > 0 else { return true }
        return logicalLine(ofRow: row) != logicalLine(ofRow: row - 1)
    }

    /// First visual row of a zero-based logical line — what "go to line 400"
    /// has to resolve to once rows and lines are no longer the same thing.
    func firstRow(ofLine line: Int) -> Int {
        guard !rowLogicalLine.isEmpty else { return line }
        return min(rowRunStart(ofLine: line), rowLogicalLine.count - 1)
    }

    /// Where the run of rows belonging to `line` begins, or the row count when
    /// `line` is past the end. Unclamped on purpose: `logicalLineRange` needs
    /// "one past the last row of this line", which a clamped answer cannot
    /// distinguish from "the last row itself".
    private func rowRunStart(ofLine line: Int) -> Int {
        // Rows are ordered by line, so this is a binary search for the first
        // row of the run belonging to `line`.
        var low = 0
        var high = rowLogicalLine.count
        while low < high {
            let mid = low + (high - low) / 2
            if rowLogicalLine[mid] < line { low = mid + 1 } else { high = mid }
        }
        return low
    }

    /// Character range of the whole logical line `row` sits in, newline
    /// excluded — a gutter click and a go-to-line both select the line, not
    /// the wrapped fragment the pointer happened to land on.
    func logicalLineRange(ofRow row: Int) -> Range<Int> {
        let rows = editing.layout.rows
        guard !rows.isEmpty else { return 0..<0 }
        let clamped = max(0, min(row, rows.count - 1))
        guard !rowLogicalLine.isEmpty else { return rows[clamped] }
        let line = logicalLine(ofRow: clamped)
        let first = min(rowRunStart(ofLine: line), rows.count - 1)
        let last = max(first, min(rowRunStart(ofLine: line + 1), rows.count) - 1)
        return rows[first].lowerBound..<rows[last].upperBound
    }

    /// Logical lines in the buffer, off the row table rather than a fresh
    /// split of the text.
    var logicalLineCount: Int {
        if let last = rowLogicalLine.last { return last + 1 }
        return editing.layout.count
    }

    /// Installs one row per logical line and marks the cache current.
    ///
    /// Called at mount as well as from layout, because `configure` reads the
    /// row count for the gutter width *before* the first measure pass. Without
    /// a table there, `editing.layout` falls back to rescanning the buffer on
    /// each access and throws the result away.
    func seedLogicalRows() {
        lastLogicalRowsText = editing.text
        // Kept, not just installed: `planWrap` wants this exact scan, and on
        // a wrapping editor it runs microseconds after this does. Byte ranges
        // only when something is going to want them — a buffer this size
        // makes a second array per keystroke worth not allocating.
        let index = VisualLayout.lineIndex(editing.text, includingBytes: wraps)
        logicalLineIndex = index
        editing.setVisualRows(index.rows)
        rowsReplaced()
        // Row *is* logical line now, which the accessors above answer without
        // a table. Leaving a stale one installed would answer for the wrap
        // this buffer no longer has.
        rowLogicalLine = []
        rowColumnStart = []
        // The wrap plan deliberately survives: `EditorView.reconcilePrimitive`
        // seeds logical rows on *every* text change, to keep the gutter width
        // honest before the measure pass runs, and a wrapping editor reaches
        // its re-wrap through that same pass. Clearing here would empty the
        // cache on exactly the edit it exists to make cheap. It is dropped
        // when wrapping is turned off — see `EditorView.configure`.
    }

    /// Drops every row table and wrap plan, for when rows are about to mean
    /// something else: wrapping turned on or off, a new font, or the editor
    /// pointed at another document's state (`EditorStateStore`) — which may
    /// even have the same text, so the staleness checks cannot be trusted
    /// to notice.
    func forgetRows() {
        lastWrappedText = ""
        lastLogicalRowsText = nil
        lastMeasuredWidth = 0
        // The plan describes rows this editor no longer has, and holds a
        // line table for a buffer it may never look at again.
        wrapCacheRows = []
        // And the rows-per-line estimate made for them: a new font fits a
        // different number of characters in the same width.
        wrapInner = 0
        wrapPerRow = 0
        wrapPlanText = ""
        wrapMeasured = []
        wrapUnmeasured = 0
        wrapCursor = 0
        logicalLineIndex = LineIndex()
        rowsReplaced()
    }

    /// Visual rows currently drawn.
    func rowCount() -> Int { editing.layout.count }

    /// Text of visual row `n`.
    func rowText(_ n: Int) -> String {
        let rows = editing.layout.rows
        guard n >= 0, n < rows.count else { return "" }
        let r = rows[n]
        return EditorProbe.measure("text.rowText", at: r.lowerBound) {
            // Through the offset anchor, and then *along the row* for its end:
            // two independent `index(atOffset:)` calls each walked from the
            // buffer's start, so reading one row near the end of a large file
            // — which is what every pointer move during a drag does — cost
            // two full walks before anything was shaped.
            let lo = textIndex(atOffset: r.lowerBound)
            let hi = editing.text.index(
                lo, offsetBy: r.upperBound - r.lowerBound,
                limitedBy: editing.text.endIndex
            ) ?? editing.text.endIndex
            return String(editing.text[lo..<hi])
        }
    }

    /// Index under a point in node-local coordinates, resolving the visual row
    /// first. Nil when there is no font to shape with.
    /// `y` is a document coordinate — below the top of the content, not of
    /// the box — so a `Double`, as `scrollY` is.
    func index(atLocalX x: Float, localY y: Double) -> String.Index? {
        guard let f = font ?? FontStore.default else { return nil }
        let inset = textInset
        let rows = editing.layout.rows
        // A blank row (`lineGaps`) answers with the row below it; folded rows are skipped.
        let slot = Int(((y - Double(inset)) / Double(f.lineHeight)).rounded(.down))
        let row = max(0, min(rows.count - 1, self.row(atDisplaySlot: slot).row))
        let line = rowText(row)
        let column: Int
        if projectionSource != nil {
            let projection = rowProjection(forRow: row, lineText: line)
            let shown = projection.displayText
            let local = EditorProbe.measure("text.shapeRow") {
                f.shapedRun(shown).index(atX: x - inset)
            }
            let displayCol = shown.distance(from: shown.startIndex, to: local)
            column = projection.bufferColumn(forDisplayColumn: displayCol)
        } else {
            let local = EditorProbe.measure("text.shapeRow") {
                f.shapedRun(line).index(atX: x - inset)
            }
            column = line.distance(from: line.startIndex, to: local)
        }
        let offset = editing.layout.offset(row: row, column: column)
        // Anchored like the row above, which for a hit test means walking from
        // the row's start to the column under the pointer.
        return EditorProbe.measure("text.hitIndex", at: offset) {
            textIndex(atOffset: offset)
        }
    }

    /// The character under a point, as a character offset — not the nearest
    /// caret position, which is what `index(atLocalX:localY:)` answers and
    /// which, past the end of a row, is still beside its last word. Nil past
    /// the end of a row and below the last one. Same coordinates as that.
    ///
    /// Works on the row's own text, never the whole buffer: it runs on every
    /// pointer move while Control is held.
    func characterUnder(localX x: Float, localY y: Double) -> (offset: Int, row: String, column: Int)? {
        guard let f = font ?? FontStore.default else { return nil }
        let inset = textInset
        let rows = editing.layout.rows
        let position = ((y - Double(inset)) / Double(f.lineHeight)).rounded(.down)
        guard position >= 0 else { return nil }
        let hit = row(atDisplaySlot: Int(min(position, Double(Int.max / 2))))
        // Nothing is under a blank row.
        guard !hit.isGap, hit.row < rows.count else { return nil }
        let row = hit.row
        let line = rowText(row)
        var column: Int
        if projectionSource != nil {
            let projection = rowProjection(forRow: row, lineText: line)
            let shown = projection.displayText
            let run = f.shapedRun(shown)
            let local = run.index(atX: x - inset)
            var displayCol = shown.distance(from: shown.startIndex, to: local)
            if x - inset < run.caretX(for: local) { displayCol -= 1 }
            guard displayCol >= 0, displayCol < projection.displayCount else { return nil }
            column = projection.bufferColumn(forDisplayColumn: displayCol)
        } else {
            let run = f.shapedRun(line)
            let local = run.index(atX: x - inset)
            column = line.distance(from: line.startIndex, to: local)
            // The nearest boundary is to the right of the pointer when the pointer
            // is over the right half of a glyph; the glyph is then the one before.
            if x - inset < run.caretX(for: local) { column -= 1 }
        }
        guard column >= 0, column < line.count else { return nil }
        return (editing.layout.offset(row: row, column: column), line, column)
    }

    /// The identifier under a point, as character offsets: letters, digits and
    /// underscores, the run double-click selects. Nil over anything else.
    func wordUnder(localX x: Float, localY y: Double) -> Range<Int>? {
        guard let hit = characterUnder(localX: x, localY: y) else { return nil }
        let characters = Array(hit.row)
        guard TextEditingState.isWordCharacter(characters[hit.column]) else { return nil }
        var lower = hit.column
        while lower > 0, TextEditingState.isWordCharacter(characters[lower - 1]) { lower -= 1 }
        var upper = hit.column + 1
        while upper < characters.count, TextEditingState.isWordCharacter(characters[upper]) { upper += 1 }
        let start = hit.offset - (hit.column - lower)
        return start..<(start + upper - lower)
    }

    // MARK: Secure fields
    //
    // A secure field's buffer is dots, so everything that measures, draws or
    // hit-tests it — the caret, the selection, scrolling — works unchanged
    // and never sees the password. The real characters live beside it in
    // `secureText`, and each edit is folded into them afterwards.
    //
    // That needs no knowledge of *which* edit ran. Before it, every character
    // was a dot; after it, whatever is not a dot was just typed or pasted, and
    // it sits as one run ending at the caret. Where the edit started is the
    // earlier of the old selection's start and the start of that run — the
    // caret itself for Backspace, which inserts nothing and moves left — and
    // how much it removed is what the dot count lost.

    static let secureMask: Character = "\u{2022}"

    static func masked(_ count: Int) -> String {
        String(repeating: secureMask, count: count)
    }

    /// The selection's start and the length, in characters, before an edit.
    func secureSnapshot() -> (start: Int, count: Int)? {
        guard secureText != nil else { return nil }
        let shown = editing.text
        return (shown.distance(from: shown.startIndex, to: editing.selectedRange.lowerBound), shown.count)
    }

    /// The text the binding should now hold. For a secure field, folds the
    /// edit into `secureText` and puts dots back where it typed.
    func committedText(after before: (start: Int, count: Int)?) -> String {
        guard let before, var real = secureText else { return editing.text }
        let shown = editing.text
        let typed = shown.filter { $0 != Self.secureMask }
        let caret = shown.distance(from: shown.startIndex, to: editing.focus)
        let start = max(0, min(before.start, caret - typed.count, real.count))
        let removed = max(0, min(before.count - (shown.count - typed.count), real.count - start))
        real.replaceSubrange(start..<start + removed, with: typed)
        secureText = real
        // Typing a dot itself reads as "nothing typed" above; the redraw
        // below drops it, so what is shown never disagrees with what is held.
        let mask = Self.masked(real.count)
        if shown != mask {
            let caretAfter = min(start + typed.count, real.count)
            editing.setText(mask)
            editing.setCursor(mask.index(mask.startIndex, offsetBy: caretAfter))
        }
        return String(real)
    }

    /// Applies `policy` when focus leaves this control: a `.cleared` one
    /// collapses its selection to the caret. Drawing reads the policy too
    /// (`.dimmed`), so it is kept on the node.
    func observeFocusLoss(_ policy: UnfocusedSelection) {
        unfocusedSelection = policy
        FocusLoss.register(id) { [weak self] in
            self?.cancelVim()
            guard let self, self.unfocusedSelection == .cleared, self.editing.hasSelection else { return }
            self.editing.setCursor(self.editing.focus)
            ViewInvalidation.markNeedsRedraw()
        }
    }

    /// The selection's fill, as `unfocusedSelection` says to draw it.
    func selectionColor(focused: Bool) -> Color {
        guard !focused, unfocusedSelection == .dimmed else { return theme.selectionFill }
        return theme.selectionFill.mixed(with: fillColor ?? theme.inset, 0.5)
    }

    func focusSelf(binding: Binding<String>, onSubmit: (() -> Void)?) {
        FocusManager.focus(
            id,
            hasTextSelection: { [weak self] in self?.editing.hasSelection ?? false },
            onKey: { [weak self] event in
                guard let self else { return false }
                if let intercept = self.keyInterceptor, intercept(event) {
                    if event.key == KeyCode.escape, self.vim?.mode == .insert {
                        return self.handleVimKey(event, binding: binding)
                    }
                    return true
                }
                if self.handleVimKey(event, binding: binding) { return true }
                return self.handleKey(event, binding: binding, onSubmit: onSubmit)
            },
            onChar: { [weak self] character in
                guard let self else { return false }
                if let vim = self.vim, vim.mode != .insert {
                    self.vimCharacter(character, vim: vim, binding: binding)
                    return true
                }
                guard !self.isReadOnly else { return true }
                // The register `Ctrl+R` waits for, typed in instead.
                if let vim = self.vim, vim.awaitsInsertRegister {
                    vim.willInsert(in: self.editing)
                    self.performVimInput(binding: binding) { _ = vim.insertRegister(character, in: &$0); return nil }
                    return true
                }
                self.vim?.willInsert(in: self.editing)
                let before = self.secureSnapshot()
                self.lastCaretKeyTime = nil
                self.editing.insert(String(character))
                binding.wrappedValue = self.committedText(after: before)
                self.afterEdit()
                // As after a key: typing at the right edge of a field too
                // narrow for its text slides the row, or the caret walks out
                // of the box and the user types blind.
                self.followCaret()
                return true
            }
        )
    }

    func cancelVim() {
        guard let vim else { return }
        onVimHover?(nil)
        let previous = vim.label
        let previousPending = vim.pendingInput
        vimPromptScroll = nil
        // Not the user's Escape: a `:s///c` in progress is dropped, not applied.
        vim.cancel(in: &editing, completeCount: false, applyConfirmed: false)
        if vim.label != previous { onVimStatus?(vim.label) }
        if !previousPending.isEmpty { onVimPending?("") }
        ViewInvalidation.markNeedsRedraw()
    }

    private func vimCharacter(_ key: Character, vim: VimEditing, binding: Binding<String>) {
        let navigation = vim.navigation(for: key)
        performVimInput(binding: binding, navigation: navigation) {
            vim.input(key, in: &$0, readOnly: self.isReadOnly)
        }
    }

    var vimHoverOffset: Int? {
        guard let vim, vim.mode == .normal, vim.pendingInput.isEmpty, vim.commandLine.isEmpty else { return nil }
        return focusOffset()
    }

    private func performVimInput(binding: Binding<String>, navigation: VimEditing.Navigation = .none,
                                 _ input: (inout TextEditingState) -> VimAction?) {
        guard let vim else { return }
        let revision = editing.revision
        let focus = editing.focus
        let anchor = editing.anchor
        let mode = vim.mode
        let label = vim.label
        let pending = vim.pendingInput
        let viewTop = scrollY
        let now = MonotonicTime.seconds()
        let capture = navigation == .jump || (navigation == .move && lastCaretKeyTime.map { now - $0 > 0.6 } != false)
        let departure = capture ? captureCaretDeparture() : nil
        vim.visibleLines = visibleLogicalLines()
        // `gj`/`gk`: by screen row, which only the wrap knows. A copy of the
        // rows, taken now: the closure runs while `editing` is borrowed for
        // the input below, and reading the leaf's would be a second access.
        let layout = editing.layout
        vim.screenRows = { offset, delta in
            let rows = layout.rows
            guard !rows.isEmpty else { return nil }
            let row = layout.rowIndex(ofOffset: offset)
            let target = max(0, min(rows.count - 1, row + delta))
            guard target != row else { return nil }
            let column = offset - rows[row].lowerBound
            return rows[target].lowerBound + min(column, max(0, rows[target].count - 1))
        }
        let action = input(&editing)
        if revision == editing.revision, focus != editing.focus, !editing.hasSelection {
            skipFoldedCaret(from: focus)
        }
        if label != vim.label { onVimStatus?(vim.label) }
        if pending != vim.pendingInput { onVimPending?(vim.pendingInput) }
        if revision != editing.revision {
            lastCaretKeyTime = nil
            binding.wrappedValue = editing.text
            afterEdit()
            followCaret()
        } else if focus != editing.focus || anchor != editing.anchor || label != vim.label {
            reportCaretDeparture(departure)
            if navigation == .move { lastCaretKeyTime = now }
            CaretBlink.noteEdit()
            followCaret()
            ViewInvalidation.markNeedsRedraw()
        } else if pending != vim.pendingInput {
            ViewInvalidation.markNeedsRedraw()
        }
        if let request = vim.takeScrollRequest() { placeCaretRow(request, viewTop: viewTop) }
        followVimPreview(vim)
        if let onVimHover {
            if vim.mode != .normal || !vim.pendingInput.isEmpty || !vim.commandLine.isEmpty {
                onVimHover(nil)
            } else if focus != editing.focus || mode != .normal {
                onVimHover(focusOffset())
            }
        }
        if let action { onVimAction?(action) }
    }

    /// Places the caret's row after `zz`/`zt`/`zb`, a search or a mark jump.
    /// `.centerIfHidden` centres only a row that was off screen before.
    func placeCaretRow(_ placement: VimEditing.Scroll, viewTop: Double? = nil) {
        let lineHeight = (font ?? FontStore.default)?.lineHeight ?? 18
        let rows = editing.layout.rows
        guard !rows.isEmpty else { return }
        let row = displayCaretPosition().row
        let visible = viewportHeight > 0 ? max(lineHeight, viewportHeight - textInset * 2)
            : Float(max(1, maxLines)) * lineHeight
        let top = documentY(ofRow: row, lineHeight: lineHeight)
        let target: Double
        switch placement {
        case .centerIfHidden:
            // Judged from where the view was before the jump: following the
            // caret has already scrolled it just far enough to show the row.
            let before = viewTop ?? scrollY
            if top >= before, top + Double(lineHeight) <= before + Double(visible) { return }
            target = top - Double(max(0, (visible - lineHeight) / 2))
        case .center: target = top - Double(max(0, (visible - lineHeight) / 2))
        case .top: target = top
        case .bottom: target = top + Double(lineHeight) - Double(visible)
        }
        scrollY = min(max(0, target), maxScrollY(lineHeight: lineHeight))
        ViewInvalidation.markNeedsRedraw()
    }

    /// While a `/` or `:s` prompt is typed, keeps its current match on
    /// screen — without moving the caret, which stays where the command
    /// will act from. The view it started from comes back on Escape.
    private func followVimPreview(_ vim: VimEditing) {
        // The typed prompt only: `:s///c` moves the caret itself, and its
        // jumps are centred by `placeCaretRow`.
        guard !vim.prompt.isEmpty else { vimPromptScroll = nil; return }
        if vimPromptScroll == nil { vimPromptScroll = (scrollY, scrollX) }
        guard let preview = vim.preview, preview.revision == editing.revision,
              let current = preview.current, preview.matches.indices.contains(current) else { return }
        let rows = editing.layout.rows
        guard !rows.isEmpty else { return }
        let offset = min(preview.matches[current].lowerBound, rows.last?.upperBound ?? 0)
        let row = editing.layout.rowIndex(ofOffset: offset)
        let lineHeight = (font ?? FontStore.default)?.lineHeight ?? 18
        let visible = viewportHeight > 0 ? max(lineHeight, viewportHeight - textInset * 2)
            : Float(max(1, maxLines)) * lineHeight
        // Judged from the view the prompt started in: a match visible there
        // goes back to it, rather than staying wherever an earlier, longer
        // pattern's match took the view.
        let top = documentY(ofRow: row, lineHeight: lineHeight) - (vimPromptScroll?.y ?? scrollY)
        let target: Double
        if top >= 0, top + Double(lineHeight) <= Double(visible) {
            target = vimPromptScroll?.y ?? scrollY
        } else {
            let contentHeight = documentY(ofRow: rows.count, lineHeight: lineHeight)
            target = min(max(0, documentY(ofRow: row, lineHeight: lineHeight) - Double(max(0, (visible - lineHeight) / 2))),
                         max(0, contentHeight - Double(visible)))
        }
        if target != scrollY { scrollY = target }
        ViewInvalidation.markNeedsRedraw()
    }

    /// The logical lines wholly in view, for `H`, `M` and `L`.
    func visibleLogicalLines() -> ClosedRange<Int>? {
        let lineHeight = (font ?? FontStore.default)?.lineHeight ?? 18
        let rows = editing.layout.rows
        guard viewportHeight > 0, !rows.isEmpty else { return nil }
        let visible = Double(max(lineHeight, viewportHeight - textInset * 2))
        var top = min(rows.count - 1, row(atDocumentY: scrollY, lineHeight: lineHeight))
        if documentY(ofRow: top, lineHeight: lineHeight) < scrollY - 0.5, top + 1 < rows.count { top += 1 }
        var bottom = min(rows.count - 1, row(atDocumentY: scrollY + visible - 1, lineHeight: lineHeight))
        if documentY(ofRow: bottom, lineHeight: lineHeight) + Double(lineHeight) > scrollY + visible + 0.5, bottom > top {
            bottom -= 1
        }
        return logicalLine(ofRow: top)...logicalLine(ofRow: bottom)
    }

    /// `Ctrl+D`/`Ctrl+U` scroll half a screen and move the cursor as many
    /// rows; `Ctrl+E`/`Ctrl+Y` scroll one row and move the cursor only when
    /// it would leave the view. The column stays, as in Neovim.
    private func scrollVim(_ key: Int32, vim: VimEditing, binding: Binding<String>) {
        let lineHeight = (font ?? FontStore.default)?.lineHeight ?? 18
        let rows = editing.layout.rows
        guard !rows.isEmpty else { return }
        let visibleRows = max(1, viewportHeight > 0 ? Int((viewportHeight - 2 * textInset) / lineHeight) : maxLines)
        let caret = displayCaretPosition()
        let column = caret.offset - rows[caret.row].lowerBound
        let maxTop = maxScrollY(lineHeight: lineHeight)
        let folds = rowFolds
        let totalVisible = max(1, rows.count - folds.totalHidden)
        var targetRow = caret.row
        var newTop = scrollY
        switch key {
        case KeyCode.d, KeyCode.u:
            let half = max(1, visibleRows / 2)
            let down = key == KeyCode.d
            let currentVis = folds.visibleIndex(ofRow: caret.row)
            if down ? currentVis >= totalVisible - 1 : currentVis == 0 { return }
            newTop = min(maxTop, max(0, scrollY + Double(down ? half : -half) * Double(lineHeight)))
            let targetVis = min(totalVisible - 1, max(0, currentVis + (down ? half : -half)))
            targetRow = min(rows.count - 1, folds.row(atVisibleIndex: targetVis))
        default:
            let down = key == KeyCode.e
            newTop = min(maxTop, max(0, scrollY + (down ? 1 : -1) * Double(lineHeight)))
            let top = row(atDocumentY: newTop + 0.5, lineHeight: lineHeight)
            let topVis = folds.visibleIndex(ofRow: top)
            let bottomVis = min(totalVisible - 1, topVis + visibleRows - 1)
            let caretVis = folds.visibleIndex(ofRow: caret.row)
            let clampedVis = min(max(caretVis, topVis), bottomVis)
            targetRow = min(rows.count - 1, folds.row(atVisibleIndex: clampedVis))
        }
        let range = rows[targetRow]
        let offset = range.lowerBound + min(column, max(0, range.count - 1))
        performVimInput(binding: binding, navigation: .move) {
            self.scrollY = newTop
            if targetRow != caret.row { vim.page(to: offset, in: &$0) }
            return nil
        }
        ViewInvalidation.markNeedsRedraw()
    }

    /// The keys Vim's command line edits with.
    private static func promptEdit(for event: KeyEvent) -> VimEditing.PromptEdit? {
        if event.control {
            switch event.key {
            case KeyCode.w: return .deleteWord
            case KeyCode.u: return .deleteToStart
            case KeyCode.b: return .home
            case KeyCode.e: return .end
            case KeyCode.h: return .backspace
            case KeyCode.p: return .older
            case KeyCode.n: return .newer
            default: return nil
            }
        }
        switch event.key {
        case KeyCode.left: return .left
        case KeyCode.right: return .right
        case KeyCode.home: return .home
        case KeyCode.end: return .end
        case KeyCode.backspace: return .backspace
        case KeyCode.delete: return .delete
        case KeyCode.up: return .older
        case KeyCode.down: return .newer
        default: return nil
        }
    }

    private func handleVimKey(_ event: KeyEvent, binding: Binding<String>) -> Bool {
        guard let vim else { return false }
        if event.key == KeyCode.escape {
            // Only a cancelled prompt goes back; Escape in `:s///c` keeps
            // what was replaced, and the caret it leaves is followed.
            let scroll = vim.prompt.isEmpty ? nil : vimPromptScroll
            performVimInput(binding: binding) { vim.escape(in: &$0); return nil }
            // A cancelled search or substitute leaves the view where it was.
            if let scroll {
                scrollY = scroll.y
                scrollX = scroll.x
                ViewInvalidation.markNeedsRedraw()
            }
            return true
        }
        if vim.mode == .insert {
            if event.key == KeyCode.r, event.control, !event.alt, !event.shift, !event.superKey {
                vim.beginInsertRegister()
                return true
            }
            if event.key == KeyCode.o, event.control, !event.alt, !event.shift, !event.superKey {
                performVimInput(binding: binding) { vim.beginInsertCommand(in: &$0); return nil }
                return true
            }
            switch event.key {
            case KeyCode.left, KeyCode.right, KeyCode.up, KeyCode.down, KeyCode.home, KeyCode.end, KeyCode.pageUp, KeyCode.pageDown:
                vim.pointerWillMove(in: &editing)
            default: vim.willInsert(in: editing)
            }
            return false
        }
        if !vim.prompt.isEmpty, !event.alt, !event.superKey, let edit = Self.promptEdit(for: event) {
            vim.editPrompt(edit, in: editing)
            onVimStatus?(vim.label)
            followVimPreview(vim)
            ViewInvalidation.markNeedsRedraw()
            return true
        }
        if event.control && !event.alt && !event.shift && !event.superKey && vim.commandLine.isEmpty {
            switch event.key {
            case KeyCode.r where vim.mode == .normal:
                performVimInput(binding: binding) { vim.redo(in: &$0, readOnly: self.isReadOnly); return nil }
                return true
            case KeyCode.v:
                vimCharacter("\u{16}", vim: vim, binding: binding)
                return true
            case KeyCode.w where vim.mode == .normal:
                // Vim's window commands: `Ctrl+W` then a key.
                vimCharacter("\u{17}", vim: vim, binding: binding)
                return true
            case KeyCode.o where vim.mode == .normal, KeyCode.i where vim.mode == .normal:
                // Vim's jump list is the editor's navigation history.
                performVimInput(binding: binding) {
                    vim.cancel(in: &$0)
                    return .command(event.key == KeyCode.o ? "view.go-back" : "view.go-forward")
                }
                return true
            case KeyCode.a, KeyCode.x:
                vimCharacter(event.key == KeyCode.a ? "\u{01}" : "\u{18}", vim: vim, binding: binding)
                return true
            case KeyCode.d, KeyCode.u, KeyCode.e, KeyCode.y:
                scrollVim(event.key, vim: vim, binding: binding)
                return true
            case KeyCode.f, KeyCode.b:
                let lineHeight = (font ?? FontStore.default)?.lineHeight ?? 18
                let visible = max(1, viewportHeight > 0 ? Int((viewportHeight - 2 * textInset) / lineHeight) : maxLines)
                let forward = event.key == KeyCode.f
                let jump = Double(max(1, visible - 2) * vim.pageCount) * Double(lineHeight)
                if !forward && scrollY <= 0 {
                    vim.page(to: displayCaretPosition().offset, in: &editing)
                    ViewInvalidation.markNeedsRedraw()
                    return true
                }
                let newTop = max(0, min(maxScrollY(lineHeight: lineHeight), scrollY + (forward ? jump : -jump)))
                let targetY = forward ? scrollY + jump : max(0, scrollY - jump + Double(visible - 1) * Double(lineHeight))
                let row = min(editing.layout.count - 1, row(atDocumentY: targetY, lineHeight: lineHeight))
                let offset = editing.layout.rows[row].lowerBound
                performVimInput(binding: binding, navigation: .jump) {
                    self.scrollY = newTop
                    vim.page(to: offset, in: &$0)
                    return nil
                }
                ViewInvalidation.markNeedsRedraw()
                return true
            default: break
            }
        }
        guard !event.alt && !event.control && !event.superKey else { return false }
        if !vim.prompt.isEmpty {
            if event.key == KeyCode.enter {
                performVimInput(binding: binding, navigation: .jump) { vim.submit(in: &$0, readOnly: self.isReadOnly) }
            }
            return event.key >= KeyCode.escape
        }
        let motion: Character?
        switch event.key {
        case KeyCode.left: motion = "h"
        case KeyCode.right: motion = "l"
        case KeyCode.up: motion = "k"
        case KeyCode.down: motion = "j"
        case KeyCode.home: motion = "0"
        case KeyCode.end: motion = "$"
        case KeyCode.delete, KeyCode.enter, KeyCode.tab, KeyCode.backspace: return true
        default: motion = nil
        }
        guard let motion else { return false }
        vimCharacter(motion, vim: vim, binding: binding)
        return true
    }

    /// Clipboard text in the form this control can hold.
    ///
    /// Two separate corrections, and only the second depends on the control:
    ///
    /// **Line endings are normalised to `\n` first, always.** A clipboard
    /// filled by a browser, a Windows tool or a terminal often carries CRLF,
    /// and a stray CR is not a cosmetic problem here: `SoftWrap` treats
    /// `"\r\n"` as one grapheme, so a buffer holding any CR falls off the
    /// ASCII fast path and re-scans the whole thing as `Character`s on every
    /// mount — documented there as ~130ms on a 10 MB log.
    ///
    /// **Newlines survive only in a multiline control.** A single-line field
    /// has nowhere to show a line break, so it becomes a space rather than an
    /// invisible character that moves the caret somewhere the text is not.
    /// A multiline field and `EditorView` take the text as it is: pasting a
    /// stack trace into a log pane and getting one long line was the bug this
    /// replaces.
    func pastable(_ raw: String) -> String {
        var text = raw
        // Guarded because the scan is the whole cost on a large paste, and a
        // clipboard filled on this platform usually has no CR at all.
        // "\r\n" is one Character, and a lone "\r" another.
        if text.utf8.contains(UInt8(ascii: "\r")) {
            text = String(text.map { $0 == "\r\n" || $0 == "\r" ? "\n" : $0 })
        }
        guard !isMultiline else { return text }
        return String(text.map { $0 == "\n" ? " " : $0 })
    }

    /// Moves the caret past any folded row range it just stepped into, so `j`/`k`
    /// and Arrow Up/Down glide cleanly over collapsed sections.
    func skipFoldedCaret(from previousFocus: String.Index) {
        let folds = rowFolds
        guard !folds.isEmpty, !editing.hasSelection else { return }
        let rows = editing.layout.rows
        guard !rows.isEmpty else { return }
        let row = editing.layout.rowIndex(ofOffset: focusOffset())
        guard let fold = folds.fold(containing: row) else { return }
        let targetRow: Int
        if editing.focus > previousFocus {
            targetRow = fold.upperBound < rows.count ? fold.upperBound : max(0, fold.lowerBound - 1)
        } else {
            targetRow = max(0, fold.lowerBound - 1)
        }
        guard targetRow != row else { return }
        editing.setCursor(textIndex(atOffset: rows[targetRow].lowerBound))
    }

    /// Called after any key: an offscreen caret reads as a frozen editor.
    func followCaret() {
        guard let f = font ?? FontStore.default else { return }
        // afterEdit seeds one row per logical line. Scrolling against that
        // temporary table treats a wrapped-row offset as a line offset and
        // jumps far up the document. Reuse the wrap plan at the current width
        // before locating the caret; unchanged navigation keeps its fast path.
        if wraps, lastWrappedText != editing.text {
            refreshVisualRows(availableWidth: lastMeasuredWidth)
        }
        scrollToCaret(lineHeight: f.lineHeight)
        scrollToCaretX(font: f)
    }

    private func afterEdit() {
        text = editing.text.isEmpty ? placeholder : editing.text
        // Force soft-wrap to recompute even though the box width has not
        // changed. Only the *text* mark is cleared: `lastMeasuredWidth` is
        // what tells `refreshVisualRows` whether every line has to be broken
        // again or only the ones that actually changed, and clearing it here
        // threw away the per-line wrap cache on every keystroke — the whole
        // file re-shaped to answer an edit to one line of it.
        lastWrappedText = ""
        lastLogicalRowsText = nil
        // Immediate logical-row table so followCaret / measure do not rescan
        // the buffer on every layout access while wrap is pending.
        seedLogicalRows()
        markMeasureDirty()
        CaretBlink.noteEdit()
        ViewInvalidation.markDirty()
    }

    /// A key that moved the caret or the selection and left the buffer alone.
    ///
    /// Everything `afterEdit` does beyond this rebuilds row tables, and rows
    /// do not move when the text does not. Running it after every key is what
    /// made navigation cost a rescan of the *whole buffer* per press, so the
    /// cost tracked the file's size rather than the distance travelled: on a
    /// 3.9 MB log, 58 ms a Page Down with wrapping off — a full
    /// `VisualLayout.logicalRows` walk — and 4.4 s with it on, because the
    /// cleared width mark also re-shaped and re-broke all 11,631 lines.
    private func afterCaretMove() {
        CaretBlink.noteEdit()
        ViewInvalidation.markDirty()
    }

    private var indentUnit: String { indentationFormat?.unit ?? "    " }

    private func insertNewline() {
        if case .none = indentation {
            editing.insert("\n")
            return
        }
        // Worked out in a function of its own so that nothing it read — the
        // line prefix, the request's copy of the state — is still holding the
        // buffer when the insert below mutates it, which would copy the file.
        let indent = newlineIndent()
        editing.insert("\n" + indent)
    }

    /// The whitespace a new line at the caret starts with.
    ///
    /// The inherited whitespace is kept byte for byte, and only the level
    /// added on top comes from the configured format. Re-encoding it would
    /// turn a Makefile's recipe tab into spaces on the next line.
    private func newlineIndent() -> String {
        let start = editing.selectedRange.lowerBound
        let line = editing.lineRange(at: start)
        let prefix = editing.text[line.lowerBound..<start]
        let inherited = String(prefix.prefix { $0 == " " || $0 == "\t" })
        let unit = indentUnit
        switch indentation {
        case .braces where endsWithOpeningBrace(prefix, at: start):
            return inherited + (inherited.last == "\t" ? "\t" : unit)
        case .provider(let provider):
            return provider(EditorIndentationRequest(editing: editing, caret: start, unit: unit)) ?? inherited
        default:
            return inherited
        }
    }

    private func endsWithOpeningBrace(_ prefix: Substring, at start: String.Index) -> Bool {
        guard prefix.contains("{"), let highlighter, highlighter.isStateful else { return false }
        // Enter can follow an edit in the same input batch, before paint
        // has refreshed the lexer's state for this logical line.
        highlightCache.update(state: editing, with: highlighter)
        let row = logicalLine(containingOffset: editing.offset(of: start))
        var spans = highlightCache.spans(atRow: row)[...]
        var lastCodeCharacter: Character?
        for (column, character) in prefix.enumerated() where !character.isWhitespace {
            while let span = spans.first, span.range.upperBound <= column {
                spans = spans.dropFirst()
            }
            if let span = spans.first, span.range.contains(column) {
                if span.styleIndex == CodeLexer.comment { continue }
                if span.styleIndex == CodeLexer.string {
                    lastCodeCharacter = nil
                    continue
                }
            }
            lastCodeCharacter = character
        }
        return lastCodeCharacter == "{"
    }

    private func handleKey(
        _ event: KeyEvent, binding: Binding<String>, onSubmit: (() -> Void)?
    ) -> Bool {
        if isReadOnly {
            switch event.key {
            case KeyCode.backspace, KeyCode.delete, KeyCode.enter, KeyCode.tab:
                return true
            case let key where event.editShortcut && [KeyCode.x, KeyCode.v, KeyCode.z, KeyCode.y].contains(key):
                return true
            default:
                break
            }
        }
        let shift = event.shift
        // The revision, not the text: it is process-unique and bumped by every
        // mutation, so "did this key edit anything" is an integer compare
        // instead of a comparison of two multi-megabyte buffers.
        let before = editing.revision
        let secureBefore = secureSnapshot()
        // A password goes nowhere but its binding: not onto the clipboard, as
        // dots or otherwise. Undo is refused too — it restores the dots it
        // remembers, which say nothing about which characters they were.
        if secureText != nil, event.editShortcut,
           [KeyCode.c, KeyCode.x, KeyCode.z, KeyCode.y].contains(event.key)
        {
            return true
        }

        var departure: CaretDeparture?
        if onCaretDeparture != nil {
            switch event.key {
            case KeyCode.left, KeyCode.right, KeyCode.up, KeyCode.down,
                 KeyCode.home, KeyCode.end, KeyCode.pageUp, KeyCode.pageDown:
                let now = MonotonicTime.seconds()
                if lastCaretKeyTime.map({ now - $0 > 0.6 }) ?? true {
                    departure = captureCaretDeparture()
                }
                // A key that cannot move the caret must not start a burst.
                if departure == nil { lastCaretKeyTime = now }
            default:
                lastCaretKeyTime = nil
            }
        }

        switch event.key {
        case KeyCode.left:
            event.control ? editing.moveWordLeft(extending: shift)
                          : editing.moveLeft(extending: shift)
        case KeyCode.right:
            event.control ? editing.moveWordRight(extending: shift)
                          : editing.moveRight(extending: shift)
        case KeyCode.up:
            let before = editing.focus
            editing.moveUp(extending: shift)
            if !shift { skipFoldedCaret(from: before) }
        case KeyCode.down:
            let before = editing.focus
            editing.moveDown(extending: shift)
            if !shift { skipFoldedCaret(from: before) }
        case KeyCode.home:
            // Ctrl+Home is buffer start; bare Home is line start, which only
            // differ once there is more than one line.
            event.control ? editing.moveToStart(extending: shift)
                          : editing.moveToLineStart(extending: shift)
        case KeyCode.end:
            event.control ? editing.moveToEnd(extending: shift)
                          : editing.moveToLineEnd(extending: shift)
        case KeyCode.backspace:
            event.control ? editing.deleteWordBackward() : editing.deleteBackward()
        case KeyCode.delete:
            editing.deleteForward()
        case KeyCode.enter:
            if isMultiline, !event.control {
                insertNewline()
            } else {
                onSubmit?()
            }
        case KeyCode.pageUp, KeyCode.pageDown:
            guard isMultiline else { return false }
            // A screenful, minus a row of overlap so the line the eye was on
            // is still there after the jump — the convention every pager and
            // editor follows, and what stops a page down from losing the
            // reader's place.
            let lineHeight = (font ?? FontStore.default)?.lineHeight ?? 18
            let screenful = viewportHeight > 0
                ? Int(viewportHeight / lineHeight)
                : max(1, maxLines)
            let step = max(1, screenful - 1)
            let folds = rowFolds
            let rows = editing.layout.rows
            if !folds.isEmpty, !rows.isEmpty {
                let currentRow = editing.layout.rowIndex(ofOffset: focusOffset(), affinity: editing.affinity)
                let currentVisible = folds.visibleIndex(ofRow: currentRow)
                let totalVisible = max(1, rows.count - folds.totalHidden)
                let targetVisible = event.key == KeyCode.pageUp
                    ? max(0, currentVisible - step)
                    : min(totalVisible - 1, currentVisible + step)
                let targetRow = min(rows.count - 1, folds.row(atVisibleIndex: targetVisible))
                if targetRow == currentRow {
                    if event.key == KeyCode.pageUp {
                        editing.moveToStart(extending: shift)
                    } else if targetRow == rows.count - 1 {
                        editing.moveToEnd(extending: shift)
                    } else {
                        editing.moveToLineEnd(extending: shift)
                    }
                } else {
                    editing.moveToRow(targetRow, extending: shift)
                }
            } else {
                for _ in 0..<step {
                    if event.key == KeyCode.pageUp {
                        editing.moveUp(extending: shift)
                    } else {
                        editing.moveDown(extending: shift)
                    }
                }
            }
        case KeyCode.tab where kind == .editor && !event.shift:
            editing.insert(indentUnit)
        case KeyCode.escape where kind == .editor:
            guard editing.hasSelection else { return true }
            editing.setCursor(editing.selectedRange.upperBound)
        case KeyCode.escape:
            FocusManager.resignFocus(id)
        case KeyCode.a where event.editShortcut:
            editing.selectAll()
        case KeyCode.z where event.editShortcut && event.shift:
            editing.redo()
        case KeyCode.z where event.editShortcut:
            editing.undo()
        // Ctrl+Y is the Windows-style redo; both are common enough to accept.
        case KeyCode.y where event.editShortcut:
            editing.redo()
        case KeyCode.c where event.editShortcut:
            if editing.hasSelection { ClipboardBridge.write(editing.selectedText) }
        case KeyCode.x where event.editShortcut:
            if editing.hasSelection {
                ClipboardBridge.write(editing.selectedText)
                editing.deleteBackward()
            }
        case KeyCode.v where event.editShortcut:
            let pasted = pastable(ClipboardBridge.read())
            if !pasted.isEmpty {
                // One `insert`, not one per line: it is one edit, so it is one
                // undo step and one re-wrap rather than a thousand of each.
                editing.insert(pasted)
            }
        default:
            return false
        }

        if editing.revision != before {
            binding.wrappedValue = committedText(after: secureBefore)
            // Refresh row cache *before* followCaret: deletion leaves
            // visualRows nil (see TextEditingState.replace), and scroll
            // clamping shapes the widest rows from `layout`.
            afterEdit()
        } else {
            afterCaretMove()
        }
        followCaret()
        if let departure, reportCaretDeparture(departure) {
            lastCaretKeyTime = MonotonicTime.seconds()
        }
        return true
    }
}

/// Indirection so `LavaUI` views can reach the clipboard without every view
/// carrying an `Editor` reference. The app installs this once at startup.
public enum ClipboardBridge {
    /// Reads the clipboard's text. Installed by the host app.
    nonisolated(unsafe) public static var reader: (() -> String)?
    /// Replaces the clipboard's text. Installed by the host app.
    nonisolated(unsafe) public static var writer: ((String) -> Void)?
    /// PNG of the seat selection, when it is an image. Nil if the host
    /// cannot read pictures (windowed GLFW) or the selection is text.
    nonisolated(unsafe) public static var imageReader: (() -> [UInt8])?
    /// Offers the PNG at a path as the selection. Nil if the host cannot hold
    /// a picture, which is every windowed build: GLFW's clipboard is text and
    /// nothing else, and a copy that silently did nothing would be discovered
    /// in another application some minutes later.
    ///
    /// A path, like `ScreenCapture`, and for the same reason: a picture does
    /// not fit in a shared-memory message. The host reads the file before it
    /// answers, so the caller may delete it immediately.
    nonisolated(unsafe) public static var imageFileWriter: ((String) -> Void)?

    /// The *primary* selection — what middle-click pastes. A second selection,
    /// filled by the act of selecting rather than by a copy command, which is
    /// why a widget writes it from wherever a drag ends rather than from a
    /// keybinding.
    ///
    /// Separate closures rather than a flag, because the two are separate
    /// protocols under a compositor and the host wires whichever it has: left
    /// nil, primary simply does nothing, and middle-click pastes nothing.
    nonisolated(unsafe) public static var primaryReader: (() -> String)?
    /// Sets the primary selection, as selecting text does.
    nonisolated(unsafe) public static var primaryWriter: ((String) -> Void)?

    /// The clipboard's text, or empty when no reader is installed.
    public static func read() -> String { reader?() ?? "" }
    /// Puts `text` on the clipboard. Does nothing when no writer is installed.
    public static func write(_ text: String) { writer?(text) }
    /// The clipboard's picture as PNG bytes, or `nil` when there is none or it cannot be read here.
    public static func readImage() -> [UInt8]? { imageReader?() }
    /// Whether a picture can be copied at all here — worth asking before
    /// offering the user a Copy button that would do nothing.
    public static var canWriteImage: Bool { imageFileWriter != nil }
    /// Puts the PNG at `path` on the clipboard. Returns `false` when this host
    /// cannot hold a picture. The file may be deleted as soon as this returns.
    @discardableResult
    public static func writeImage(file path: String) -> Bool {
        guard let imageFileWriter else { return false }
        imageFileWriter(path)
        return true
    }
    /// The primary selection's text, or empty when there is none here.
    public static func readPrimary() -> String { primaryReader?() ?? "" }
    /// Sets the primary selection. Does nothing when this host has none.
    public static func writePrimary(_ text: String) { primaryWriter?(text) }
}

/// The primary selection for a process with no display server behind it.
///
/// `LavaApp` points `ClipboardBridge`'s primary closures here, so a windowed
/// app has the middle-click paste its client-mode twin gets from the seat —
/// within itself, which is as far as a lone window can see.
enum LocalPrimarySelection {
    nonisolated(unsafe) static var text: String = ""
}
