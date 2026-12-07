import XCTest
@testable import LavaText

final class HTMLLexerTests: XCTestCase {
    /// Lexes `lines` in order and renders each span as `name:text`, the
    /// name being the span's `HighlightName`.
    private func lex<L: StatefulLexer>(_ lexer: L, _ lines: [String]) -> [[String]] {
        var state = L.initialState
        return lines.map { line in
            let (spans, next) = lexer.highlight(line, state: state)
            state = next
            let chars = Array(line)
            return spans.map { (HighlightName.name(at: $0.styleIndex) ?? "?") + ":" + String(chars[$0.range]) }
        }
    }

    func testTagAttributesAndValues() {
        XCTAssertEqual(lex(HTMLLexer(), [#"<a href="/x" class='y' hidden data-n=3>Hi</a>"#]), [[
            "tag.delimiter:<", "tag:a", "tag.attribute:href", #"string:"/x""#,
            "tag.attribute:class", "string:'y'", "tag.attribute:hidden", "tag.attribute:data-n",
            "string:3", "tag.delimiter:>", "tag.delimiter:</", "tag:a", "tag.delimiter:>",
        ]])
    }

    func testSelfClosingDoctypeAndEntities() {
        XCTAssertEqual(lex(HTMLLexer(), ["<!DOCTYPE html>", "a &amp; b &nope <br/>"]), [
            ["tag.delimiter:<", "keyword:!DOCTYPE", "keyword:html", "tag.delimiter:>"],
            ["escape:&amp;", "tag.delimiter:<", "tag:br", "tag.delimiter:/>"],
        ])
    }

    func testCommentAndTagSpanLines() {
        let lines = ["<!-- one", "two --> <div", #"  id="a"#, #"b">text"#]
        XCTAssertEqual(lex(HTMLLexer(), lines), [
            ["comment:<!-- one"],
            ["comment:two -->", "tag.delimiter:<", "tag:div"],
            ["tag.attribute:id", #"string:"a"#],
            [#"string:b""#, "tag.delimiter:>"],
        ])
    }

    func testScriptBodyIsJavaScriptUntilItsClosingTag() {
        let lines = ["<script>let s = `a", "b`; // x </script> <p>"]
        XCTAssertEqual(lex(HTMLLexer(), lines), [
            ["tag.delimiter:<", "tag:script", "tag.delimiter:>", "keyword:let", "string:`a"],
            ["string:b`", "comment:// x ", "tag.delimiter:</", "tag:script", "tag.delimiter:>",
             "tag.delimiter:<", "tag:p", "tag.delimiter:>"],
        ])
    }

    func testSelfClosedScriptHasNoBody() {
        XCTAssertEqual(lex(HTMLLexer(), [#"<script src="a.js"/>"#, "let"]).last, [])
    }

    func testStyleBodyIsCSS() {
        let lines = ["<style>", "  .a:hover { color: #fff; margin: 0 4px !important }", "</style>"]
        XCTAssertEqual(lex(HTMLLexer(), lines), [
            ["tag.delimiter:<", "tag:style", "tag.delimiter:>"],
            ["attribute:.a", "function::hover", "property:color", "number:#fff",
             "property:margin", "number:0", "number:4px", "keyword:!important"],
            ["tag.delimiter:</", "tag:style", "tag.delimiter:>"],
        ])
    }

    func testCSSNestedRulesCommentsAndFunctions() {
        let lines = ["@media (max-width: 600px) {", "  div > p { background: rgb(1, 2, 3); }", "} /* a", "b */ h1"]
        XCTAssertEqual(lex(CSSLexer(), lines), [
            ["keyword:@media", "number:600px"],
            ["tag:div", "tag:p", "property:background", "function:rgb", "number:1", "number:2", "number:3"],
            ["comment:/* a"],
            ["comment:b */", "tag:h1"],
        ])
    }

    func testTemplateExpressionsInTextAttributesAndValues() {
        let lines = [
            #"<a href="/u/{{user.id}}" {{#if on}}hidden{{/if}}>{{{ raw }}} {{> card size=2 label="x"}}</a>"#,
            "{{! a note }} {{!-- has }} in it --}} {{name",
        ]
        XCTAssertEqual(lex(HTMLLexer(), lines), [
            ["tag.delimiter:<", "tag:a", "tag.attribute:href", #"string:"/u/"#,
             "punctuation.special:{{", "variable.parameter:user.id", "punctuation.special:}}", #"string:""#,
             "punctuation.special:{{#", "variable.parameter:if", "variable.parameter:on", "punctuation.special:}}",
             "tag.attribute:hidden",
             "punctuation.special:{{/", "variable.parameter:if", "punctuation.special:}}", "tag.delimiter:>",
             "punctuation.special:{{{", "variable.parameter:raw", "punctuation.special:}}}",
             "punctuation.special:{{>", "variable.parameter:card", "variable.parameter:size", "number:2",
             "variable.parameter:label", #"string:"x""#, "punctuation.special:}}",
             "tag.delimiter:</", "tag:a", "tag.delimiter:>"],
            ["comment:{{! a note }}", "comment:{{!-- has }} in it --}}", "punctuation.special:{{", "variable.parameter:name"],
        ])
    }
}
