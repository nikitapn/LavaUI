import Foundation

public struct OrgFile {
    public struct Link {
        public let id: String
        public let range: Range<String.Index>
    }

    public let id: String?
    let title: String?
    struct Line {
        let number: Int
        let text: String
        let targets: Set<String>
    }
    let lines: [Line]

    // A file node's property drawer precedes the first headline. IDs in
    // headline drawers belong to those headlines, never to the enclosing file.
    public init(_ text: String) {
        var id: String?
        var title: String?
        var preamble = true
        var drawer = false
        var blockEnd: String?
        var lines: [Line] = []
        for (offset, raw) in text.split(omittingEmptySubsequences: false, whereSeparator: \.isNewline).enumerated() {
            let line = String(raw)
            let trimmed = line.trimmingCharacters(in: .whitespaces)
            let lower = trimmed.lowercased()
            var literal = blockEnd != nil
            if let end = blockEnd {
                if lower == end { blockEnd = nil }
            } else if lower.hasPrefix("#+begin_"), let kind = lower.split(whereSeparator: \.isWhitespace).first,
                      ["#+begin_src", "#+begin_example", "#+begin_comment", "#+begin_export"].contains(kind) {
                blockEnd = "#+end_" + kind.dropFirst(8)
                literal = true
            }
            if !literal {
                if line.first == "*", line.drop(while: { $0 == "*" }).first == " " { preamble = false }
                if preamble {
                    if lower == ":properties:" { drawer = true }
                    else if lower == ":end:" { drawer = false }
                    else if drawer, lower.hasPrefix(":id:") {
                        id = trimmed.dropFirst(4).split(whereSeparator: \.isWhitespace).first.map(String.init)
                    } else if lower.hasPrefix("#+title:") {
                        title = trimmed.dropFirst(8).trimmingCharacters(in: .whitespaces)
                    }
                }
            }
            if !trimmed.isEmpty {
                let targets = literal || lower.hasPrefix("# ") || lower.hasPrefix(": ") ? [] : Self.links(in: line).map(\.id)
                lines.append(Line(number: offset + 1, text: line, targets: Set(targets)))
            }
        }
        self.id = id
        self.title = title
        self.lines = lines
    }

    public static func links(in text: String) -> [Link] {
        var links: [Link] = []
        var start = text.startIndex
        while let opener = text.range(of: "[[id:", options: .caseInsensitive, range: start..<text.endIndex) {
            start = opener.upperBound
            guard let end = text[start...].firstIndex(of: "]") else { break }
            let id = text[start..<end]
            guard !id.isEmpty, !id.contains(where: { $0.isWhitespace || $0 == "[" }) else { continue }
            let tail = text[end...]
            let finish: String.Index
            if tail.hasPrefix("]]") { finish = text.index(end, offsetBy: 2) }
            else if tail.hasPrefix("]["), let close = tail.range(of: "]]") { finish = close.upperBound }
            else { continue }
            links.append(Link(id: String(id), range: opener.lowerBound..<finish))
            start = finish
        }
        return links
    }

    public static func linkID(in text: String, at offset: Int) -> String? {
        guard offset >= 0, let caret = text.index(text.startIndex, offsetBy: offset, limitedBy: text.endIndex) else { return nil }
        let start = text[..<caret].lastIndex(where: \.isNewline).map { text.index(after: $0) } ?? text.startIndex
        let end = text[caret...].firstIndex(where: \.isNewline) ?? text.endIndex
        let line = String(text[start..<end])
        let point = line.index(line.startIndex, offsetBy: text.distance(from: start, to: caret))
        return links(in: line).first { $0.range.contains(point) }?.id
    }
}
