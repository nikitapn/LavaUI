import Foundation
import LavaUI
import LavaTermCore
import Observation

/// Observable terminal state the LavaUI view tree reads.
///
/// `@unchecked Sendable` so the PTY reader thread can hop through
/// `MainQueue.async` (same pattern as TraceLoom's assistant session).
@Observable
public final class TerminalSession: @unchecked Sendable {
    public let screen = TerminalScreen(cols: 80, rows: 24)
    /// Window / tab label from OSC title, or "LavaTerm" until the shell says.
    public private(set) var title = "LavaTerm"
    /// Path shown in the chrome. Prefers OSC 7 cwd, then a title that looks
    /// like a path, then a short idle label.
    public private(set) var pathLabel = "~"
    public private(set) var exited = false
    public private(set) var exitCode: Int32 = 0
    public private(set) var statusLine = "starting…"

    /// Incremented on every PTY batch so observation notices content changes.
    public private(set) var generation: UInt64 = 0

    /// Stable focus target for `FocusManager` (Canvas does not expose its leaf id).
    public let focusID = NodeID.generate()

    /// What the pointer has chosen, and where the grid is on screen.
    ///
    /// `@ObservationIgnored` on purpose, and it is the same lesson `EditorView`
    /// records: a drag-select changes this on every pointer move, and if
    /// observation saw it the whole body would be rebuilt sixty times a second
    /// for something only the paint pass reads. The paint pass reads the
    /// current value because it runs at emit; `markNeedsRedraw` is what asks
    /// for the frame.
    @ObservationIgnored var selection = TerminalSelection()
    /// Written by the paint pass, read by the pointer handlers — the mapping
    /// only the layout knows, and the same variable `LauncherLayout.columns`
    /// is for. Both run on the frame loop, which is the whole of the
    /// synchronisation.
    @ObservationIgnored var geometry: TerminalGeometry?

    /// Where the pointer is while a left-button selection drag is under way,
    /// in window coordinates; nil the rest of the time. Kept because the
    /// pointer can stop moving while the view goes on scrolling under it —
    /// see `autoscroll()`.
    @ObservationIgnored private var dragPointer: (x: Float, y: Float)?
    /// When the next autoscroll step is due, on `ProcessInfo.systemUptime`.
    @ObservationIgnored private var nextAutoscroll: TimeInterval = 0

    private var pty: (any WorkspaceTerminal)?
    @ObservationIgnored private let inbox = PtyInbox()
    private var lastCols = 80
    private var lastRows = 24

    /// Whether this terminal sees keys before the window's menu shortcuts.
    /// See `FocusManager.focus(keysBeforeShortcuts:)`: inside an app with
    /// menus of its own, Ctrl+C and Ctrl+W must reach the shell.
    @ObservationIgnored public var keysBeforeShortcuts = false
    /// Keys the terminal leaves to the app (its menu shortcuts) when it sees
    /// them first. Nil: none.
    @ObservationIgnored public var declinesKey: ((KeyEvent) -> Bool)?
    /// A multiplexer owns the history and accepts SGR wheel events.
    @ObservationIgnored public var reportsWheelAsMouse = false

    /// Where the shell starts, or this process's directory when nil.
    public let workingDirectory: URL?
    /// Where the shell runs: here, or on the host of a remote folder.
    private let terminals: any WorkspaceTerminals

    public init(workingDirectory: URL? = nil, terminals: any WorkspaceTerminals = LocalWorkspaceTerminals()) {
        self.workingDirectory = workingDirectory
        self.terminals = terminals
    }

    public func start(onExit: @escaping @Sendable () -> Void) {
        statusLine = "opening PTY…"
        // Seed the chrome with this process's cwd — the shell usually starts
        // there, and OSC 7 will refine it once the shell reports in.
        pathLabel = Self.displayPath(
            cwd: workingDirectory?.path ?? FileManager.default.currentDirectoryPath, title: "")
        let session = terminals.shell(
            cols: screen.cols, rows: screen.rows, directory: workingDirectory?.path,
            onData: { [weak self] data in
                guard let self else { return }
                if self.inbox.push(data) {
                    MainQueue.async { [self] in self.ingestSlice() }
                }
            },
            onExit: { [weak self] code in
                guard let self else { return }
                MainQueue.async { [self] in
                    self.exited = true
                    self.exitCode = code
                    self.statusLine = "shell exited (\(code))"
                    self.bump()
                    onExit()
                }
            }
        )
        if let session {
            pty = session
            statusLine = "shell · \(screen.cols)×\(screen.rows)"
            bump()
        } else {
            statusLine = "failed to open PTY"
            feedLocal("LavaTerm: failed to open PTY / fork shell.\n")
        }
    }

    /// The shell's process id while it runs — for telling which terminal a
    /// program found by its own pid is running in.
    public var shellPid: pid_t? {
        pty?.shellPid
    }

    public func stop() {
        inbox.close()
        pty?.stop()
        pty = nil
    }

    public func write(_ data: Data) {
        pty?.write(data)
    }

    public func write(_ string: String) {
        pty?.write(Data(string.utf8))
    }

    // MARK: - Selection

    /// Begins a selection under the pointer. `clicks` is 1, 2 or 3 — character,
    /// word, or the whole row.
    public func beginSelection(atX x: Float, y: Float, clicks: Int) {
        guard let position = position(atX: x, y: y) else { return }
        let granularity: TerminalSelection.Granularity =
            clicks >= 3 ? .line : (clicks == 2 ? .word : .character)
        selection.begin(at: position, granularity: granularity, in: screen)
        dragPointer = (x, y)
        // The first step waits a beat: a press that lands in the edge band
        // to select the top row should not have the view leap away from it.
        nextAutoscroll = ProcessInfo.processInfo.systemUptime + Self.autoscrollInterval
        ViewInvalidation.markNeedsRedraw()
    }

    public func extendSelection(toX x: Float, y: Float) {
        guard let position = position(atX: x, y: y) else { return }
        dragPointer = (x, y)
        selection.extend(to: position, in: screen)
        ViewInvalidation.markNeedsRedraw()
        // Into the edge band: the tick takes it from here, and keeps going
        // while the pointer rests there, which sends no events at all.
        if autoscrollLines() != 0 { FrameScheduler.requestRedraw(in: 0) }
    }

    /// The cell under a window point, as a line number — what the selection
    /// counts in, so it stays on its text while the view scrolls.
    private func position(atX x: Float, y: Float) -> CellPosition? {
        guard let geometry else { return nil }
        let cell = geometry.cell(atX: x, y: y)
        return CellPosition(row: screen.line(ofViewportRow: cell.row), col: cell.col)
    }

    // ─── Autoscroll ──────────────────────────────────────────────────────
    //
    // Dragging a selection to the top or bottom edge scrolls the view and
    // carries the selection on, the way every terminal and editor does. The
    // band is half a row inside the grid as well as everything past it,
    // because a maximized window has nothing past its bottom edge to drag
    // into — the pointer stops at the screen.

    /// Time between steps. Speed comes from how many lines a step takes,
    /// not from stepping faster, so the frame rate cannot change it.
    static let autoscrollInterval: TimeInterval = 0.05
    /// Most lines one step may take: 20 per second at the edge, 200 far
    /// past it.
    static let autoscrollMaxLines = 10

    /// Lines the next step should move: positive into history (up), negative
    /// toward the live screen, 0 when the pointer is not in an edge band or
    /// nothing is being dragged.
    func autoscrollLines() -> Int {
        guard let pointer = dragPointer, let geometry,
              !screen.onAlternateScreen  // there, scrolling is arrow keys to a program
        else { return 0 }
        let band = geometry.cellH * 0.5
        let top = geometry.originY + band
        let bottom = geometry.originY + Float(geometry.rows) * geometry.cellH - band
        // One line in the band, and one more for every row's height beyond.
        func lines(_ depth: Float) -> Int {
            min(Self.autoscrollMaxLines, 1 + Int(depth / geometry.cellH))
        }
        if pointer.y < top { return lines(top - pointer.y) }
        if pointer.y > bottom { return -lines(pointer.y - bottom) }
        return 0
    }

    /// One frame's share of autoscroll. Called from paint, which runs every
    /// frame the scheduler is asked for — and the scheduler is asked for the
    /// next one here, because a pointer resting in the band sends nothing.
    func autoscroll() {
        let lines = autoscrollLines()
        guard lines != 0, let pointer = dragPointer else { return }
        let now = ProcessInfo.processInfo.systemUptime
        if now >= nextAutoscroll {
            nextAutoscroll = now + Self.autoscrollInterval
            if screen.scrollView(by: lines),
               let position = position(atX: pointer.x, y: pointer.y)
            {
                // The pointer has not moved, but the line under it has.
                selection.extend(to: position, in: screen)
                ViewInvalidation.markNeedsRedraw()
            }
        }
        FrameScheduler.requestRedraw(in: max(0, nextAutoscroll - now))
    }

    /// Lets go of a selection whose line numbers no longer mean anything —
    /// after a reflow, a cleared scrollback, or a switch of screens.
    func dropStaleSelection() {
        guard !selection.isEmpty || dragPointer != nil,
              !selection.isCurrent(in: screen) else { return }
        selection.clear()
        dragPointer = nil
    }

    /// A press that never moved is a click, and a click puts the selection
    /// away — the same thing clicking in a text editor does.
    public func endSelection() {
        dragPointer = nil
        if !selection.dragged, selection.granularity == .character {
            selection.clear()
        } else {
            publishSelection()
        }
        ViewInvalidation.markNeedsRedraw()
    }

    /// Selecting *is* the copy. Claude Code and most modern terminals put
    /// the highlight on the clipboard on release, so Ctrl+V already has it.
    /// Primary is filled too — middle-click still pastes, and `wl-paste
    /// --primary` still sees the drag.
    private func publishSelection() {
        guard selection.isCurrent(in: screen) else { return }
        let text = selection.text(from: screen)
        guard !text.isEmpty else { return }
        ClipboardBridge.write(text)
        ClipboardBridge.writePrimary(text)
    }

    public func clearSelection() {
        guard !selection.isEmpty else { return }
        selection.clear()
        ViewInvalidation.markNeedsRedraw()
    }

    /// The selection to the clipboard. False when there was nothing selected,
    /// so the caller can let the key through to the shell instead.
    @discardableResult
    public func copySelection() -> Bool {
        let text = selection.text(from: screen)
        guard !text.isEmpty else { return false }
        ClipboardBridge.writer?(text)
        return true
    }

    /// The primary selection to the shell — what middle-click does.
    public func pastePrimary() {
        insert(ClipboardBridge.readPrimary())
    }

    /// Clipboard to the shell, as if it had been typed.
    ///
    /// Text first. A screenshot (Print Screen / Flameshot crop) has no
    /// text MIME — that used to paste nothing. The PNG is written to a
    /// temp file and the path is inserted, which is what a shell can use
    /// and what Grok treats as a file. Grok's own image-chip paste is
    /// Ctrl+V sent through to the app (not this method).
    public func paste() {
        let text = ClipboardBridge.read()
        if !text.isEmpty {
            insert(text)
            return
        }
        if let png = ClipboardBridge.readImage(), !png.isEmpty {
            insert(writePasteImage(png))
        }
    }

    /// Writes `png` under `$TMPDIR` and returns the path, or empty on failure.
    private func writePasteImage(_ png: [UInt8]) -> String {
        let dir = FileManager.default.temporaryDirectory
        let url = dir.appendingPathComponent("lava-clip-\(UUID().uuidString).png")
        do {
            try Data(png).write(to: url, options: .atomic)
            return url.path
        } catch {
            return ""
        }
    }

    private func insert(_ text: String) {
        guard !text.isEmpty else { return }
        // Newlines included: pasting three lines into a shell runs three
        // commands, which is what every other terminal does and what anyone
        // pasting a snippet expects. Bracketed paste is the day this needs to
        // be able to say "this came from a clipboard".
        write(text)
    }

    /// Whether C and V are the clipboard's with the modifiers held.
    static func isClipboardChord(_ event: KeyEvent) -> Bool {
        #if os(macOS)
        if event.superKey, !event.control, !event.alt, !event.shift { return true }
        #endif
        return event.control && event.shift
    }

    /// Key → PTY bytes (CSI where appropriate).
    public func handleKey(_ event: KeyEvent) -> Bool {
        // Before the control-byte mapping below, which would otherwise turn
        // these into ^C and ^V. Shift is what separates them: Ctrl+C has to
        // stay the interrupt, because a terminal where it copied instead
        // would be a terminal that cannot stop a runaway process.
        // On a Mac it is Command that does, as in every terminal there.
        if Self.isClipboardChord(event) {
            switch event.key {
            case KeyCode.c:
                if copySelection() { return true }
            case KeyCode.v:
                paste()
                return true
            default:
                break
            }
        }
        // Shift+Insert is the other terminal-native paste. Leave Ctrl+V
        // for the application — Grok reads the seat clipboard on that
        // chord to attach a screenshot, and intercepting it (as the
        // Edit menu used to) pastes empty text and swallows the key.
        if event.shift, !event.control, event.key == KeyCode.insert {
            paste()
            return true
        }

        // What this key sends, decided before anything is done about it.
        //
        // Worked out first because a key that sends nothing must change
        // nothing: pressing Ctrl is the first half of Ctrl+Shift+C, and a
        // version of this that cleared the selection on the way past — as this
        // one did — makes the shortcut impossible to reach. Modifiers arrive
        // as key events of their own, and they are typed by definition before
        // every chord.
        // Shift+PageUp/Down scrolls *our* history, the way xterm does — plain
        // PageUp/Down go to the application so tmux's Ctrl+b then PageUp can
        // enter copy-mode. Without the plain mapping those keys vanished.
        if event.shift, !event.control {
            switch event.key {
            case KeyCode.pageUp:
                if scrollHistory(by: screen.rows) { return true }
            case KeyCode.pageDown:
                if scrollHistory(by: -screen.rows) { return true }
            default:
                break
            }
        }

        let payload: Data? = {
            // Ctrl+letter is a C0 control byte, not a modified CSI. Must run
            // before the cursor-key path or Ctrl+C would become CSI 1;5 something.
            if event.control, !event.alt, !event.shift,
               let b = controlByte(for: event.key)
            {
                return Data([b])
            }
            switch event.key {
            case KeyCode.enter: return Data("\r".utf8)
            case KeyCode.backspace:
                // Plain Backspace is DEL (0x7F), which most modern shells
                // expect. Alt+Backspace is Meta-DEL (`ESC DEL`): readline and
                // zsh bind that to backward-kill-word — delete the token to
                // the left, not one character. Ctrl+W is the other common
                // spelling of the same idea and already goes out as ^W.
                if event.alt {
                    return Data([0x1B, 0x7F])
                }
                return Data([0x7F])
            case KeyCode.tab: return Data("\t".utf8)
            case KeyCode.escape: return Data([0x1B])
            case KeyCode.up: return cursorKey(final: "A", event: event)
            case KeyCode.down: return cursorKey(final: "B", event: event)
            case KeyCode.right: return cursorKey(final: "C", event: event)
            case KeyCode.left: return cursorKey(final: "D", event: event)
            case KeyCode.home: return cursorKey(final: "H", event: event)
            case KeyCode.end: return cursorKey(final: "F", event: event)
            case KeyCode.insert: return functionKey(code: 2, event: event)
            case KeyCode.delete: return functionKey(code: 3, event: event)
            case KeyCode.pageUp: return functionKey(code: 5, event: event)
            case KeyCode.pageDown: return functionKey(code: 6, event: event)
            default: return nil
            }
        }()

        guard let payload else { return false }

        // Typing puts the selection away: the highlight describes text that is
        // about to be scrolled off or overwritten, and leaving it on screen
        // would point at whatever happened to land there next.
        clearSelection()
        // And jumps the viewport to the live bottom — you are about to type
        // into a prompt you cannot see if still scrolled into history.
        if screen.isScrolledUp {
            screen.scrollToBottom()
            ViewInvalidation.markNeedsRedraw()
        }
        write(payload)
        return true
    }

    /// Wheel / Shift+Page* history navigation. Positive `delta` looks further
    /// into the past. On the alternate screen there is no history; notches
    /// become arrow keys so less/vim/tmux still move.
    @discardableResult
    public func scrollHistory(by delta: Int) -> Bool {
        guard delta != 0 else { return false }
        if reportsWheelAsMouse {
            let button = delta > 0 ? 64 : 65
            write(String(repeating: "\u{1B}[<\(button);1;1M", count: min(64, abs(delta))))
            return true
        }
        if screen.onAlternateScreen {
            // One CSI arrow per notch. Same DECCKM spelling as the real keys.
            let seq = delta > 0
                ? (screen.applicationCursorKeys ? "\u{1B}OA" : "\u{1B}[A")
                : (screen.applicationCursorKeys ? "\u{1B}OB" : "\u{1B}[B")
            let steps = abs(delta)
            var bytes = Data()
            bytes.reserveCapacity(seq.utf8.count * steps)
            for _ in 0..<steps {
                bytes.append(contentsOf: seq.utf8)
            }
            write(bytes)
            return true
        }
        guard screen.scrollView(by: delta) else { return false }
        // The selection is counted in lines, so it stays on its text. A drag
        // under way follows the pointer onto whatever line the wheel brought
        // under it — wheeling while the button is held selects as it goes.
        if let pointer = dragPointer,
           let position = position(atX: pointer.x, y: pointer.y)
        {
            selection.extend(to: position, in: screen)
        }
        ViewInvalidation.markNeedsRedraw()
        return true
    }

    public func handleChar(_ ch: Character) -> Bool {
        // Control characters come via keys; ignore here.
        if ch.asciiValue.map({ $0 < 0x20 || $0 == 0x7F }) == true {
            return false
        }
        clearSelection()
        if screen.isScrolledUp {
            screen.scrollToBottom()
        }
        write(String(ch))
        return true
    }

    /// Resize screen + PTY when the canvas geometry changes.
    public func ensureSize(cols: Int, rows: Int) {
        let c = max(1, cols)
        let r = max(1, rows)
        guard c != lastCols || r != lastRows else { return }
        lastCols = c
        lastRows = r
        screen.resize(cols: c, rows: r)
        pty?.resize(cols: c, rows: r)
        statusLine = exited
            ? "shell exited (\(exitCode)) · \(c)×\(r)"
            : "shell · \(c)×\(r)"
        bump()
    }

    // MARK: - Private

    /// How long one turn of the loop parses before letting a frame out, and
    /// the bytes it takes at a time while it does.
    private static let ingestBudget: Double = 0.004
    private static let ingestStep = 64 << 10

    /// Parses what the reader has delivered, for at most `ingestBudget`, and
    /// leaves the rest for the next turn — posting itself again so the loop
    /// does not park on a backlog. The frame between two slices is what keeps
    /// a terminal under a firehose drawing at the display's rate.
    private func ingestSlice() {
        let start = ProcessInfo.processInfo.systemUptime
        var any = false
        while let data = inbox.take(max: Self.ingestStep) {
            screen.feed(data)
            any = true
            if ProcessInfo.processInfo.systemUptime - start >= Self.ingestBudget { break }
        }
        if any { afterFeed() }
        if inbox.finishSlice() {
            MainQueue.async { [self] in self.ingestSlice() }
        }
    }

    private func afterFeed() {
        if let clip = screen.pendingClipboard {
            screen.pendingClipboard = nil
            ClipboardBridge.write(clip)
        }
        syncChromeFromScreen()
        bump()
    }

    private func feedLocal(_ message: String) {
        screen.feed(message)
        syncChromeFromScreen()
        bump()
    }

    private func bump() {
        generation &+= 1
        ViewInvalidation.markDirty()
    }

    /// Pull title / cwd off the screen after a feed. Only dirty when something
    /// the chrome shows actually changed — OSC traffic is frequent and most
    /// of it is a title rewrite of the same path.
    private func syncChromeFromScreen() {
        if !screen.windowTitle.isEmpty, screen.windowTitle != title {
            title = screen.windowTitle
        }
        let next = Self.displayPath(
            cwd: screen.workingDirectory, title: screen.windowTitle)
        if next != pathLabel {
            pathLabel = next
        }
    }

    /// What the title strip should say. Home is collapsed to `~` so a long
    /// path still fits; OSC 7 wins over the title string when both exist.
    private static func displayPath(cwd: String, title: String) -> String {
        let home = ProcessInfo.processInfo.environment["HOME"] ?? ""
        func shorten(_ path: String) -> String {
            if !home.isEmpty, path == home { return "~" }
            if !home.isEmpty, path.hasPrefix(home + "/") {
                return "~" + path.dropFirst(home.count)
            }
            return path
        }
        if !cwd.isEmpty { return shorten(cwd) }
        if title.hasPrefix("/") || title.hasPrefix("~") {
            return shorten(title)
        }
        // Titles like `user@host: ~/proj` — take the part after the last ": ".
        if let range = title.range(of: ": ", options: .backwards) {
            let tail = String(title[range.upperBound...])
                .trimmingCharacters(in: .whitespaces)
            if tail.hasPrefix("/") || tail.hasPrefix("~") {
                return shorten(tail)
            }
            if !tail.isEmpty { return tail }
        }
        return title.isEmpty ? "~" : title
    }

    private func controlByte(for key: Int32) -> UInt8? {
        // Ctrl+A … Ctrl+Z → 1…26
        if key >= KeyCode.a && key <= KeyCode.z {
            return UInt8(key - KeyCode.a + 1)
        }
        switch key {
        case KeyCode.space: return 0  // Ctrl+Space
        case 92: return 0x1C         // Ctrl+\
        case 93: return 0x1D         // Ctrl+]
        default: return nil
        }
    }

    // MARK: - Cursor / function keys (xterm)

    /// xterm modifier parameter: 1 + shift + 2·alt + 4·ctrl.
    ///
    /// So plain = 1 (omitted), Shift = 2, Alt = 3, Ctrl = 5, Ctrl+Shift = 6.
    /// Ctrl+Left/Right become `CSI 1;5 D/C`, which is what bash/zsh/readline
    /// bind to word-wise motion — the sequence bare CSI D never carried.
    private func xtermModifier(for event: KeyEvent) -> Int {
        var mod = 1
        if event.shift { mod += 1 }
        if event.alt { mod += 2 }
        if event.control { mod += 4 }
        return mod
    }

    /// Arrows / Home / End. Unmodified honour DECCKM (application cursor
    /// keys); any modifier forces the CSI form with the xterm mod parameter,
    /// because `ESC O A` has no place to put one.
    private func cursorKey(final: String, event: KeyEvent) -> Data {
        let mod = xtermModifier(for: event)
        if mod == 1 {
            if screen.applicationCursorKeys {
                return Data("\u{1B}O\(final)".utf8)
            }
            return Data("\u{1B}[\(final)".utf8)
        }
        // CSI 1 ; mod final — the leading 1 is the "default" of CUP-style
        // params that xterm uses for modified cursor keys.
        return Data("\u{1B}[1;\(mod)\(final)".utf8)
    }

    /// Insert / Delete / PageUp / PageDown: `CSI n ~` or `CSI n ; mod ~`.
    private func functionKey(code: Int, event: KeyEvent) -> Data {
        let mod = xtermModifier(for: event)
        if mod == 1 {
            return Data("\u{1B}[\(code)~".utf8)
        }
        return Data("\u{1B}[\(code);\(mod)~".utf8)
    }
}
