/// Where an HTML line starts: in text, in a comment, inside a tag that has
/// not closed (attributes spread over lines, a quoted value still open), or
/// inside a `<script>` / `<style>` body, which another lexer colours.
public enum HTMLLexerState: Hashable, Sendable {
    case text
    case comment
    /// `name` is the tag's, lowercased, with a `/` in front for a closing tag
    /// — what decides whether its `>` opens a script or a style body.
    /// `quote` is the quote of an attribute value still open.
    case tag(name: String, quote: Character?)
    case script(CodeLexerState)
    case style(CSSLexerState)
}

/// Colours HTML line by line: tags, attributes and their values, comments,
/// entities and the doctype, with `<script>` handed to the JavaScript lexer
/// and `<style>` to `CSSLexer` until their closing tag.
///
/// A lexer, not a parser: nothing checks that tags balance, and the only
/// thing it remembers about a tag is enough to know where its body ends —
/// which is also all a browser looks for inside a script: the first
/// `</script`, even in a string.
///
/// `{{ … }}` is coloured as a template expression wherever markup is — in
/// text, between attributes, inside a quoted value — since Mustache,
/// Handlebars, Jinja and Vue templates are this HTML with those in it. One
/// closes on its own line; a `{{` with no `}}` after it colours the rest of
/// the line and nothing more. Not inside `<script>` or `<style>`.
public struct HTMLLexer: StatefulLexer {
    public static var initialState: HTMLLexerState { .text }

    private let tag = HighlightName.index(of: "tag")
    private let attribute = HighlightName.index(of: "tag.attribute")
    private let delimiter = HighlightName.index(of: "tag.delimiter")
    private let entity = HighlightName.index(of: "escape")
    private let directive = HighlightName.keyword
    private let string = HighlightName.string
    private let comment = HighlightName.comment
    private let templateBrace = HighlightName.index(of: "punctuation.special")
    private let templateName = HighlightName.parameter
    private let number = HighlightName.number

    private let script = CodeLexer(.javascript)
    private let style = CSSLexer()

    public init() {}

    public func highlight(
        _ line: String, state: HTMLLexerState
    ) -> (spans: [HighlightSpan], nextState: HTMLLexerState) {
        let c = Array(line)
        let n = c.count
        var spans: [HighlightSpan] = []
        var state = state
        var i = 0

        func emit(_ from: Int, _ to: Int, _ style: Int) {
            guard to > from else { return }
            if let last = spans.last, last.styleIndex == style, last.range.upperBound == from {
                spans[spans.count - 1].range = last.range.lowerBound..<to
            } else {
                spans.append(HighlightSpan(range: from..<to, styleIndex: style))
            }
        }

        func starts(_ text: String, at at: Int, caseless: Bool = false) -> Bool {
            var k = at
            for ch in text {
                guard k < n else { return false }
                let have = caseless ? Character(c[k].lowercased()) : c[k]
                if have != ch { return false }
                k += 1
            }
            return true
        }

        func find(_ text: String, from: Int, caseless: Bool = false) -> Int? {
            var k = from
            while k < n {
                if starts(text, at: k, caseless: caseless) { return k }
                k += 1
            }
            return nil
        }

        func isNameChar(_ ch: Character) -> Bool {
            ch.isLetter || ch.isNumber || ch == "-" || ch == "_" || ch == ":" || ch == "."
        }

        /// Colours the template expression starting at `at`, which is
        /// `{{`, and returns where it ends.
        func template(_ at: Int) -> Int {
            var open = at + 2
            if open < n && c[open] == "{" { open += 1 }      // `{{{raw}}}`
            // `{{!-- … --}}` may hold `}}` itself; only `--}}` ends it.
            let long = starts("!--", at: open)
            let close = long ? find("--}}", from: open + 3).map { $0 + 2 } ?? n : find("}}", from: open) ?? n
            var end = close
            if end < n { end += 2 }
            if end < n && open - at == 3 && c[end] == "}" { end += 1 }
            // `{{! … }}` and `{{!-- … --}}` are comments, braces and all.
            if open < n && c[open] == "!" {
                emit(at, end, comment)
                return end
            }
            var k = open
            // The tag's sigil belongs with its braces: `{{#each`, `{{/if`.
            if k < close && "#/^>&~-".contains(c[k]) { k += 1 }
            emit(at, k, templateBrace)
            while k < close {
                let ch = c[k]
                if ch == "\"" || ch == "'" {
                    var e = k + 1
                    while e < close && c[e] != ch { e += 1 }
                    e = min(close, e + 1)
                    emit(k, e, string)
                    k = e
                } else if ch.isNumber {
                    var e = k + 1
                    while e < close && (c[e].isNumber || c[e] == ".") { e += 1 }
                    emit(k, e, number)
                    k = e
                } else if ch.isLetter || ch == "_" || ch == "@" {
                    var e = k + 1
                    while e < close && (c[e].isLetter || c[e].isNumber || "_.-@/".contains(c[e])) { e += 1 }
                    emit(k, e, templateName)
                    k = e
                } else {
                    k += 1
                }
            }
            emit(close, end, templateBrace)
            return end
        }

        while i < n {
            switch state {
            case .comment:
                if let end = find("-->", from: i) {
                    emit(i, end + 3, comment)
                    i = end + 3
                    state = .text
                } else {
                    emit(i, n, comment)
                    i = n
                }

            case .script(let codeState):
                let end = find("</script", from: i, caseless: true) ?? n
                let (inner, next) = script.highlight(String(c[i..<end]), state: codeState)
                for span in inner { emit(span.range.lowerBound + i, span.range.upperBound + i, span.styleIndex) }
                state = end < n ? .text : .script(next)
                i = end

            case .style(let cssState):
                let end = find("</style", from: i, caseless: true) ?? n
                let (inner, next) = style.highlight(String(c[i..<end]), state: cssState)
                for span in inner { emit(span.range.lowerBound + i, span.range.upperBound + i, span.styleIndex) }
                state = end < n ? .text : .style(next)
                i = end

            case .tag(let name, let quote):
                if let quote {
                    var k = i
                    while k < n && c[k] != quote && !starts("{{", at: k) { k += 1 }
                    if k < n && c[k] != quote {
                        emit(i, k, string)
                        i = template(k)
                    } else if k < n {
                        emit(i, k + 1, string)
                        state = .tag(name: name, quote: nil)
                        i = k + 1
                    } else {
                        emit(i, n, string)
                        i = n
                    }
                    continue
                }
                let ch = c[i]
                if starts("{{", at: i) {
                    i = template(i)
                } else if ch == " " || ch == "\t" {
                    i += 1
                } else if ch == ">" || (ch == "/" && i + 1 < n && c[i + 1] == ">")
                    || (ch == "?" && i + 1 < n && c[i + 1] == ">")
                {
                    let width = ch == ">" ? 1 : 2
                    emit(i, i + width, delimiter)
                    i += width
                    // `<script/>` has no body; `<script>` does.
                    if width == 1 && name == "script" {
                        state = .script(CodeLexer.initialState)
                    } else if width == 1 && name == "style" {
                        state = .style(CSSLexer.initialState)
                    } else {
                        state = .text
                    }
                } else if ch == "\"" || ch == "'" {
                    state = .tag(name: name, quote: ch)
                    emit(i, i + 1, string)
                    i += 1
                } else if ch == "=" {
                    i += 1
                    // An unquoted value runs to a space or the tag's end.
                    if i < n, c[i] != "\"", c[i] != "'", c[i] != " ", c[i] != ">", !starts("{{", at: i) {
                        var k = i
                        while k < n && c[k] != " " && c[k] != "\t" && c[k] != ">" { k += 1 }
                        emit(i, k, string)
                        i = k
                    }
                } else if ch == "<" {
                    // A tag that never closed: start over at the new one.
                    state = .text
                } else {
                    var k = i
                    while k < n, !" \t=>\"'".contains(c[k]), !(c[k] == "/" && k + 1 < n && c[k + 1] == ">"),
                          !starts("{{", at: k) { k += 1 }
                    if k == i { k += 1 }
                    // A doctype's words are the directive's, not attributes.
                    emit(i, k, name.hasPrefix("!") ? directive : attribute)
                    i = k
                }

            case .text:
                let ch = c[i]
                if ch == "<" {
                    if starts("<!--", at: i) {
                        emit(i, i + 4, comment)
                        i += 4
                        state = .comment
                        continue
                    }
                    let closing = i + 1 < n && c[i + 1] == "/"
                    let nameStart = i + (closing ? 2 : 1)
                    guard nameStart < n,
                          c[nameStart].isLetter || (!closing && (c[nameStart] == "!" || c[nameStart] == "?"))
                    else {
                        i += 1
                        continue
                    }
                    emit(i, nameStart, delimiter)
                    var k = nameStart + 1
                    while k < n && isNameChar(c[k]) { k += 1 }
                    let raw = String(c[nameStart..<k]).lowercased()
                    let isDirective = raw.hasPrefix("!") || raw.hasPrefix("?")
                    emit(nameStart, k, isDirective ? directive : tag)
                    state = .tag(name: isDirective ? "!" : (closing ? "/" + raw : raw), quote: nil)
                    i = k
                } else if starts("{{", at: i) {
                    i = template(i)
                } else if ch == "&" {
                    var k = i + 1
                    while k < n && k - i <= 32 && (c[k].isLetter || c[k].isNumber || c[k] == "#") { k += 1 }
                    if k < n && c[k] == ";" && k > i + 1 {
                        emit(i, k + 1, entity)
                        i = k + 1
                    } else {
                        i += 1
                    }
                } else {
                    i += 1
                }
            }
        }
        return (spans, state)
    }
}

/// Where a CSS line starts: inside a comment or not, and how deep in braces.
public struct CSSLexerState: Hashable, Sendable {
    public var comment = false
    public var depth = 0
    /// After a property's `:`, before its `;`.
    public var inValue = false

    public init(comment: Bool = false, depth: Int = 0, inValue: Bool = false) {
        self.comment = comment
        self.depth = depth
        self.inValue = inValue
    }
}

/// Colours CSS: selectors (element names as tags, classes and ids, pseudo
/// classes), at-rules, property names, and in values numbers with their
/// units, colours, strings, functions and `!important`.
///
/// Inside braces a word is a property unless a `{` follows on the line
/// before any `;` or `}` — a nested rule, as in `@media` or CSS nesting.
public struct CSSLexer: StatefulLexer {
    public static var initialState: CSSLexerState { CSSLexerState() }

    private let tag = HighlightName.index(of: "tag")
    private let selector = HighlightName.index(of: "attribute")
    private let pseudo = HighlightName.function
    private let keyword = HighlightName.keyword
    private let property = HighlightName.property
    private let number = HighlightName.number
    private let string = HighlightName.string
    private let comment = HighlightName.comment
    private let function = HighlightName.function

    public init() {}

    public func highlight(
        _ line: String, state: CSSLexerState
    ) -> (spans: [HighlightSpan], nextState: CSSLexerState) {
        let c = Array(line)
        let n = c.count
        var spans: [HighlightSpan] = []
        var state = state
        var i = 0

        func emit(_ from: Int, _ to: Int, _ style: Int) {
            guard to > from else { return }
            if let last = spans.last, last.styleIndex == style, last.range.upperBound == from {
                spans[spans.count - 1].range = last.range.lowerBound..<to
            } else {
                spans.append(HighlightSpan(range: from..<to, styleIndex: style))
            }
        }

        func isWord(_ ch: Character) -> Bool { ch.isLetter || ch.isNumber || ch == "-" || ch == "_" }

        /// Whether what starts at `at` is a selector: always outside
        /// braces, and inside them when a `{` comes before the
        /// declaration would end.
        func selectorAhead(_ at: Int) -> Bool {
            if state.depth == 0 { return true }
            var k = at
            while k < n {
                if c[k] == "{" { return true }
                if c[k] == ";" || c[k] == "}" { return false }
                k += 1
            }
            return false
        }

        while i < n {
            if state.comment {
                var k = i
                while k + 1 < n && !(c[k] == "*" && c[k + 1] == "/") { k += 1 }
                if k + 1 < n {
                    emit(i, k + 2, comment)
                    i = k + 2
                    state.comment = false
                } else {
                    emit(i, n, comment)
                    i = n
                }
                continue
            }
            let ch = c[i]
            if ch == "/" && i + 1 < n && c[i + 1] == "*" {
                state.comment = true
                emit(i, i + 2, comment)
                i += 2
            } else if ch == "\"" || ch == "'" {
                var k = i + 1
                while k < n && c[k] != ch {
                    if c[k] == "\\" { k += 1 }
                    k += 1
                }
                let end = min(n, k + 1)
                emit(i, end, string)
                i = end
            } else if ch == "{" {
                state.depth += 1
                state.inValue = false
                i += 1
            } else if ch == "}" {
                state.depth = max(0, state.depth - 1)
                state.inValue = false
                i += 1
            } else if ch == ";" {
                state.inValue = false
                i += 1
            } else if ch == "@" {
                var k = i + 1
                while k < n && isWord(c[k]) { k += 1 }
                emit(i, k, keyword)
                i = k
                // An at-rule's prelude reads as a value: `(max-width: 600px)`.
                state.inValue = true
            } else if state.inValue {
                if ch == "!" {
                    var k = i + 1
                    while k < n && c[k].isLetter { k += 1 }
                    emit(i, k, keyword)
                    i = k
                } else if ch == "#" {
                    var k = i + 1
                    while k < n && (c[k].isHexDigit) { k += 1 }
                    emit(i, k, number)
                    i = k
                } else if ch.isNumber || (ch == "." && i + 1 < n && c[i + 1].isNumber)
                    || (ch == "-" && i + 1 < n && (c[i + 1].isNumber || c[i + 1] == "."))
                {
                    var k = i + 1
                    while k < n && (c[k].isNumber || c[k] == ".") { k += 1 }
                    // The unit belongs to the number: `12px`, `1.5em`, `50%`.
                    while k < n && (c[k].isLetter || c[k] == "%") { k += 1 }
                    emit(i, k, number)
                    i = k
                } else if isWord(ch) {
                    var k = i
                    while k < n && isWord(c[k]) { k += 1 }
                    if k < n && c[k] == "(" { emit(i, k, function) }
                    i = k
                } else {
                    i += 1
                }
            } else if selectorAhead(i) {
                if ch == "." || ch == "#" {
                    var k = i + 1
                    while k < n && isWord(c[k]) { k += 1 }
                    emit(i, k, selector)
                    i = k
                } else if ch == ":" {
                    var k = i + 1
                    if k < n && c[k] == ":" { k += 1 }
                    while k < n && isWord(c[k]) { k += 1 }
                    emit(i, k, pseudo)
                    i = k
                } else if ch.isLetter {
                    var k = i
                    while k < n && isWord(c[k]) { k += 1 }
                    emit(i, k, tag)
                    i = k
                } else {
                    i += 1
                }
            } else if isWord(ch) {
                var k = i
                while k < n && isWord(c[k]) { k += 1 }
                emit(i, k, property)
                i = k
            } else {
                if ch == ":" { state.inValue = true }
                i += 1
            }
        }
        return (spans, state)
    }
}
