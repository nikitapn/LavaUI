/// `editor.fileAssociations`: which language a file is, by its name, over
/// what its suffix would say — a repository's `*.mustache` templates read as
/// HTML, a `Jenkinsfile` as Groovy.
///
/// A pattern matches the whole file name, case ignored, `*` standing for any
/// run of characters and `?` for one. Where several match, the longest
/// pattern wins: `*.test.js` over `*.js`, `Jenkinsfile` over `*file`.
public struct FileAssociations: Equatable, Sendable {
    private struct Entry: Equatable, Sendable {
        let pattern: [Character]
        let language: String
    }

    private let entries: [Entry]

    public static let none = FileAssociations([:])

    public init(_ patterns: [String: String]) {
        entries = patterns
            .map { Entry(pattern: Array($0.key.lowercased()), language: $0.value) }
            .sorted { $0.pattern.count != $1.pattern.count
                ? $0.pattern.count > $1.pattern.count
                : String($0.pattern) < String($1.pattern) }
    }

    public var isEmpty: Bool { entries.isEmpty }

    /// The language id for a file called `name`, or nil when no pattern
    /// matches it.
    public func language(forFileName name: String) -> String? {
        guard !entries.isEmpty else { return nil }
        let name = Array(name.lowercased())
        return entries.first { Self.matches($0.pattern, name) }?.language
    }

    /// Glob matching with one point to come back to: the last `*` seen takes
    /// one more character each time what follows it fails. Linear in
    /// practice, and never exponential however many stars a pattern has.
    static func matches(_ pattern: [Character], _ name: [Character]) -> Bool {
        var p = 0, n = 0
        var star: Int?, resume = 0
        while n < name.count {
            if p < pattern.count, pattern[p] == "?" || pattern[p] == name[n] {
                p += 1
                n += 1
            } else if p < pattern.count, pattern[p] == "*" {
                star = p
                resume = n
                p += 1
            } else if let star {
                p = star + 1
                resume += 1
                n = resume
            } else {
                return false
            }
        }
        while p < pattern.count, pattern[p] == "*" { p += 1 }
        return p == pattern.count
    }
}
