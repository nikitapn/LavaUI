#if !os(WASI)
import Foundation
#endif

/// A pattern-to-style mapping, applied per line.
///
/// Styles are **indices, not colours**: `LavaText` has no colour type and
/// should not grow one. The view owns a palette and resolves indices against
/// it, which also means a theme swap restyles code without touching rules.
public struct HighlightRule: Equatable, Sendable {
    /// A regular expression (`NSRegularExpression` syntax) matched against each
    /// line. An invalid pattern is dropped, costing only its own highlighting.
    public var pattern: String
    /// Which palette entry colours the matched text.
    public var styleIndex: Int
    /// Higher wins where spans overlap. Keywords should outrank identifiers;
    /// comments and strings should outrank both.
    public var priority: Int

    /// Creates a rule.
    public init(pattern: String, styleIndex: Int, priority: Int = 0) {
        self.pattern = pattern
        self.styleIndex = styleIndex
        self.priority = priority
    }
}

/// A styled character range within one line.
public struct HighlightSpan: Equatable, Sendable {
    /// The styled characters, as character offsets within the line.
    public var range: Range<Int>   // character offsets within the line
    /// Which palette entry colours the range.
    public var styleIndex: Int

    /// Creates a span.
    public init(range: Range<Int>, styleIndex: Int) {
        self.range = range
        self.styleIndex = styleIndex
    }
}

extension Array where Element == HighlightSpan {
    /// The part of a line's spans that falls inside `columns`, re-based so
    /// offset 0 is the start of that slice.
    ///
    /// Soft wrap is what needs this. Spans are produced per *logical line*
    /// (a stateful lexer cannot do otherwise — its state threads line to
    /// line), but a wrapped editor draws one visual row at a time and shapes
    /// each row's own substring, so a span still measured from the start of
    /// the logical line would colour the wrong characters on every row after
    /// the first. A token straddling a wrap boundary is clipped into one span
    /// per row, which is what makes it look continuous across the break.
    public func clipped(to columns: Range<Int>) -> [HighlightSpan] {
        guard columns.lowerBound != 0 || !isEmpty else { return [] }
        var result: [HighlightSpan] = []
        result.reserveCapacity(count)
        for span in self {
            let lower = Swift.max(span.range.lowerBound, columns.lowerBound)
            let upper = Swift.min(span.range.upperBound, columns.upperBound)
            guard lower < upper else { continue }
            result.append(HighlightSpan(
                range: (lower - columns.lowerBound)..<(upper - columns.lowerBound),
                styleIndex: span.styleIndex
            ))
        }
        return result
    }
}

/// A lexer whose highlighting for line N depends on what came before it — the
/// gap a per-line `HighlightRule` list cannot close: a block comment or a
/// string that opens on one line and closes on another.
///
/// `State` is the lexer's own notion of context ("inside a `/* */` comment",
/// "inside a string opened with `"""`, unterminated"); `initialState` is what
/// an empty document — or the very first line — starts with. `highlight`
/// takes the state the *previous* line ended in and returns both this line's
/// spans and the state the *next* line should start with. Chaining that
/// output forward, line after line, is what lets a construct span lines at
/// all; `SyntaxHighlighter`'s cache (see `EditorView`/`DrawList.emitEditor`)
/// is what keeps re-chaining it on every keystroke from costing the whole
/// file instead of just the lines a change actually invalidated.
public protocol StatefulLexer {
    /// The lexer's context carried from one line to the next.
    associatedtype State: Hashable
    /// The state the first line of a document starts in.
    static var initialState: State { get }
    /// Highlights one line, given the state the previous line ended in. Returns
    /// the line's spans and the state the next line starts in.
    func highlight(_ line: String, state: State) -> (spans: [HighlightSpan], nextState: State)
}

/// Placeholder state for the rule-list form of `SyntaxHighlighter`, which
/// has no real state — every value is equal to every other, so a cache
/// comparing states across it always finds them unchanged (correct: nothing
/// about a rule-list line depends on anything above it).
private struct EmptyLexerState: Hashable {}

/// Type-erased wrapper so a lexer's own `State` type doesn't have to leak
/// into `SyntaxHighlighter`, which one `EditorView`/`LeafNode` holds
/// regardless of which kind of highlighting strategy backs it.
private struct AnyStatefulLexer {
    let initialState: AnyHashable
    let highlight: (String, AnyHashable) -> (spans: [HighlightSpan], nextState: AnyHashable)

    init<L: StatefulLexer>(_ lexer: L) {
        self.initialState = AnyHashable(L.initialState)
        self.highlight = { line, state in
            // Always reachable with a same-typed state in practice: callers
            // only ever seed with this same `initialState` or a value this
            // closure itself returned. Falling back to `initialState` rather
            // than trapping means a caller that got this wrong loses its
            // place in the lexer, not the whole editor.
            let typed = (state.base as? L.State) ?? L.initialState
            let (spans, next) = lexer.highlight(line, state: typed)
            return (spans, AnyHashable(next))
        }
    }
}

#if os(WASI)
/// An extension guest links no Foundation, and Swift's own `Regex` would add
/// 1.6 MB to every extension, so a rule list highlights nothing there. A
/// `StatefulLexer` works everywhere.
private typealias RuleRegex = Never
#else
private typealias RuleRegex = NSRegularExpression
#endif

/// Applies rules to a line and resolves overlaps by priority — or, if built
/// from a `StatefulLexer` instead, threads that lexer's state line to line.
///
/// The rule-list form stays exactly what it was: independent of scroll
/// position, correct one line at a time, no notion of state at all. Most
/// syntax highlighting is that simple and should stay that simple —
/// `isStateful` is `false` for it, and every stateful-only entry point
/// degrades to the obvious single-line answer when called on it anyway.
public struct SyntaxHighlighter {
    /// The rules this highlighter applies. Empty for one built from a lexer.
    public var rules: [HighlightRule]
    /// Says whether two highlighters colour the same way. A view keeping
    /// per-line results across frames drops them when this changes — the
    /// same text under a different language is different spans, and a cache
    /// that compares only text would keep the old ones.
    public let identity: String
    private let compiled: [(regex: RuleRegex, rule: HighlightRule)]
    private let lexer: AnyStatefulLexer?

    /// Creates a highlighter that applies `rules` to each line independently.
    public init(rules: [HighlightRule]) {
        self.rules = rules
        self.identity = "rules:" + rules
            .map { "\($0.styleIndex)/\($0.priority)/\($0.pattern)" }
            .joined(separator: "\u{1}")
        // Invalid patterns are dropped rather than thrown: a bad rule should
        // cost its own highlighting, not the whole editor.
        #if os(WASI)
        self.compiled = []
        #else
        self.compiled = rules.compactMap { rule in
            guard let re = try? NSRegularExpression(pattern: rule.pattern) else {
                return nil
            }
            return (re, rule)
        }
        #endif
        self.lexer = nil
    }

    /// Creates a highlighter that runs `lexer`, carrying its state line to line.
    /// `identity` tells two lexers of one type apart — one `CodeLexer` per
    /// language — and defaults to the type's name.
    public init<L: StatefulLexer>(lexer: L, identity: String? = nil) {
        self.rules = []
        self.identity = "lexer:" + (identity ?? String(describing: L.self))
        self.compiled = []
        self.lexer = AnyStatefulLexer(lexer)
    }

    /// Whether this highlighter was built from a `StatefulLexer`.
    public var isStateful: Bool { lexer != nil }

    /// True when this highlighter cannot produce a span for anything.
    ///
    /// A plain-text document still gets a highlighter — `EditorView` always
    /// installs one — and asking it about a line means cutting that line out
    /// of the buffer to hand it over. For a wrapped editor that is a
    /// `String.Index` walk and a copy per visible logical line, every frame,
    /// to be told there is nothing to colour.
    public var isEmpty: Bool { lexer == nil && compiled.isEmpty }

    /// `AnyHashable(())` for the rule-list form — it has no real state, but
    /// giving every highlighter *a* value here means a cache can seed the
    /// first line uniformly without special-casing which kind it holds.
    public var initialState: AnyHashable { lexer?.initialState ?? AnyHashable(EmptyLexerState()) }

    /// Spans for `line` alone, sorted by position, non-overlapping. For a
    /// stateful lexer this uses `initialState` regardless of what actually
    /// precedes `line` — correct only for a line with nothing meaningful
    /// above it. Real multi-line callers want `highlight(_:state:)`, chained
    /// through `SyntaxHighlighter.Cache` — see `EditorView`.
    public func spans(in line: String) -> [HighlightSpan] {
        if let lexer { return lexer.highlight(line, lexer.initialState).spans }
        return ruleSpans(in: line)
    }

    /// `state` is whatever the previous line's `nextState` was. The
    /// rule-list form ignores it and hands it back unchanged, so a caller
    /// that always goes through this entry point does not need to know
    /// which kind of highlighter it has.
    public func highlight(
        _ line: String, state: AnyHashable
    ) -> (spans: [HighlightSpan], nextState: AnyHashable) {
        if let lexer { return lexer.highlight(line, state) }
        return (ruleSpans(in: line), state)
    }

    private func ruleSpans(in line: String) -> [HighlightSpan] {
        #if os(WASI)
        return []
        #else
        guard !line.isEmpty, !compiled.isEmpty else { return [] }

        let ns = line as NSString
        let whole = NSRange(location: 0, length: ns.length)

        // Winning style per UTF-16 offset, so overlap resolution is a simple
        // priority comparison rather than interval surgery.
        var winner = [Int?](repeating: nil, count: ns.length)
        var winningPriority = [Int](repeating: Int.min, count: ns.length)

        for (regex, rule) in compiled {
            regex.enumerateMatches(in: line, range: whole) { match, _, _ in
                guard let r = match?.range, r.length > 0 else { return }
                for i in r.location..<(r.location + r.length) where i < winner.count {
                    if rule.priority >= winningPriority[i] {
                        winner[i] = rule.styleIndex
                        winningPriority[i] = rule.priority
                    }
                }
            }
        }

        // Collapse runs, converting UTF-16 offsets to character offsets.
        var spans: [HighlightSpan] = []
        var runStart: Int?
        var runStyle: Int?

        func closeRun(at end: Int) {
            guard let start = runStart, let style = runStyle else { return }
            if let lo = characterOffset(of: start, in: line, ns: ns),
               let hi = characterOffset(of: end, in: line, ns: ns), lo < hi
            {
                spans.append(HighlightSpan(range: lo..<hi, styleIndex: style))
            }
            runStart = nil
            runStyle = nil
        }

        for i in 0..<ns.length {
            if winner[i] != runStyle {
                closeRun(at: i)
                if winner[i] != nil {
                    runStart = i
                    runStyle = winner[i]
                }
            }
        }
        closeRun(at: ns.length)
        return spans
        #endif
    }

    #if !os(WASI)
    /// UTF-16 offset → Character offset, so spans line up with the rest of the
    /// editor, which counts in Characters throughout.
    private func characterOffset(
        of utf16Offset: Int, in line: String, ns: NSString
    ) -> Int? {
        guard utf16Offset >= 0, utf16Offset <= ns.length else { return nil }
        guard let idx = String.Index(
            String.Index(utf16Offset: utf16Offset, in: line), within: line
        ) else {
            return nil
        }
        return line.distance(from: line.startIndex, to: idx)
    }
    #endif

    /// Per-line spans plus the state each line started in, updated
    /// incrementally as the buffer edits rather than re-lexed whole on every
    /// keystroke — the property a stateful lexer needs and a rule list
    /// already got for free from being stateless.
    ///
    /// Rebuilding is a two-part diff against what is cached:
    ///  - a common *prefix* of unchanged lines needs no work, and fixes the
    ///    state the first changed line starts from (it is whatever was
    ///    already cached there — nothing above it could have changed);
    ///  - re-lexing then stops the moment a line's *recomputed* start state
    ///    and text both match what was cached there before, because from
    ///    that point on every line downstream would recompute to exactly
    ///    what it already has.
    /// When the line count changed, an inserted or deleted line shifts every
    /// index below it, so the comparison is made against the old line the
    /// new one was shifted from — within the common suffix, where that
    /// correspondence holds. Above the suffix nothing is assumed, and a
    /// change that never converges (an unclosed `/*` typed at the top)
    /// re-lexes to the end, which is what it should do.
    public struct Cache {
        private var lines: [Substring] = []
        private var startStates: [AnyHashable] = []
        private var lineSpans: [[HighlightSpan]] = []
        /// The buffer revision `update(state:with:)` last brought this up to.
        private var revision: UInt64?

        /// Creates an empty cache.
        public init() {}

        /// `update(lines:with:)` for `state`, skipped when the cache already
        /// holds its revision. Splitting the buffer into lines and comparing
        /// each with the cache's is a pass over the whole file, and the
        /// editor asked for it on every frame and on every pointer move over
        /// it (hit-testing a projected row), whether anything changed or not.
        /// A different highlighter is a fresh cache (`EditorView` drops it).
        public mutating func update(state: TextEditingState, with highlighter: SyntaxHighlighter) {
            guard !highlighter.isStateful || revision != state.revision else { return }
            update(lines: state.lines, with: highlighter)
            if highlighter.isStateful { revision = state.revision }
        }

        /// Spans for `row`, valid only immediately after `update(lines:with:)`
        /// with the same `row` in range.
        public func spans(atRow row: Int) -> [HighlightSpan] {
            lineSpans.indices.contains(row) ? lineSpans[row] : []
        }

        /// Brings the cache up to date with `newLines`, re-lexing only from the first
        /// changed line until the lexer's state converges with what was cached. A
        /// rule-list highlighter clears the cache instead, since it needs none.
        public mutating func update(lines newLines: [Substring], with highlighter: SyntaxHighlighter) {
            revision = nil
            guard highlighter.isStateful else {
                // The rule-list form doesn't need this cache — spans(in:) is
                // already O(that line) and independent of everything else.
                // Clearing rather than leaving stale data avoids a lexer ->
                // rule-list swap on the same EditorView reading old spans.
                self = Cache()
                return
            }

            let sameCount = newLines.count == lines.count
            var prefix = 0
            while prefix < newLines.count, prefix < lines.count,
                  newLines[prefix] == lines[prefix]
            {
                prefix += 1
            }
            if sameCount, prefix == newLines.count { return }

            var state = prefix < startStates.count ? startStates[prefix] : highlighter.initialState
            var nextStartStates = Array(startStates.prefix(prefix))
            var nextSpans = Array(lineSpans.prefix(prefix))

            // Lines below an inserted or deleted one are the old lines shifted
            // by the difference in count. Within the common suffix, new line
            // `i` is old line `i - delta`, so convergence can be tested there
            // too — without it, pressing Enter near the top of a 3,000-line
            // file re-lexed all of it below (38 ms in a debug build), where
            // now it stops a line or two down.
            let delta = newLines.count - lines.count
            var suffix = 0
            while suffix < newLines.count - prefix, suffix < lines.count - prefix,
                  newLines[newLines.count - 1 - suffix] == lines[lines.count - 1 - suffix]
            {
                suffix += 1
            }
            let suffixStart = newLines.count - suffix

            var i = prefix
            while i < newLines.count {
                if sameCount, i < lines.count, i < startStates.count,
                   lines[i] == newLines[i], startStates[i] == state
                {
                    nextStartStates.append(contentsOf: startStates[i...])
                    nextSpans.append(contentsOf: lineSpans[i...])
                    i = newLines.count
                    break
                }
                let old = i - delta
                if !sameCount, i >= suffixStart, old >= 0, old < startStates.count,
                   startStates[old] == state
                {
                    nextStartStates.append(contentsOf: startStates[old...])
                    nextSpans.append(contentsOf: lineSpans[old...])
                    i = newLines.count
                    break
                }
                nextStartStates.append(state)
                let (spans, next) = highlighter.highlight(String(newLines[i]), state: state)
                nextSpans.append(spans)
                state = next
                i += 1
            }

            lines = newLines
            startStates = nextStartStates
            lineSpans = nextSpans
        }
    }
}
