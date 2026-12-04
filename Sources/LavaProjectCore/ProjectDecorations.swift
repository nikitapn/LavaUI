import LavaExtensionProtocol

/// What extensions say about the project tree's rows (`fileDecorations`),
/// merged: beside `GitDecorations`, not in it — git's marks come from one
/// place and are replaced whole, these from any number of providers each
/// replaced on its own.
///
/// A file takes every provider's mark: the loudest tone, every badge in
/// provider order, every tooltip. A folder takes what is said of it, and
/// the loudest tone a propagating mark beneath it has — the way a folder
/// with a conflict somewhere below shows it.
public struct ProjectDecorations: Sendable, Equatable {
    /// What a row is drawn with.
    public struct Mark: Sendable, Equatable {
        /// Nil when nothing gave one: the row keeps git's colour.
        public var tone: SectionTone?
        public var badges: [String]
        public var tooltip: String
    }

    private var own: [String: [FileDecoration]] = [:]
    /// The loudest tone propagated into each folder from beneath.
    private var beneath: [String: SectionTone] = [:]

    public init() {}

    /// `providers` in the order their badges are drawn, each a list of marks
    /// whose paths are tree paths — relative to the project root, `""` for
    /// the root itself (see `relativePath`).
    public init(providers: [[FileDecoration]]) {
        for marks in providers {
            for mark in marks {
                own[mark.path, default: []].append(mark)
                guard mark.propagates, mark.tone.loudness > 0 else { continue }
                var parent = mark.path
                while let slash = parent.lastIndex(of: "/") {
                    parent = String(parent[..<slash])
                    Self.raise(&beneath[parent], to: mark.tone)
                }
                if !mark.path.isEmpty { Self.raise(&beneath[""], to: mark.tone) }
            }
        }
    }

    private static func raise(_ slot: inout SectionTone?, to tone: SectionTone) {
        if slot.map({ $0.loudness < tone.loudness }) ?? true { slot = tone }
    }

    public var isEmpty: Bool { own.isEmpty }

    /// The row's mark, nil when no provider said anything about it.
    public func mark(for path: String, isDirectory: Bool) -> Mark? {
        let marks = own[path] ?? []
        var tone: SectionTone?
        // `normal` is no colour at all; `dim` one only when nothing louder is.
        for mark in marks where mark.tone != .normal {
            Self.raise(&tone, to: mark.tone)
        }
        if isDirectory, let below = beneath[path] {
            if tone.map({ $0.loudness < below.loudness }) ?? true { tone = below }
        }
        let badges = marks.map { String($0.badge.prefix(2)) }.filter { !$0.isEmpty }
        let tooltip = marks.map(\.tooltip).filter { !$0.isEmpty }.joined(separator: "\n")
        if tone == nil, badges.isEmpty, tooltip.isEmpty { return nil }
        return Mark(tone: tone, badges: badges, tooltip: tooltip)
    }

    /// `path` as the tree names it: relative to `root`, or nil when it is
    /// outside it. Relative paths are taken as relative to the root already.
    public static func relativePath(_ path: String, root: String) -> String? {
        var root = root
        while root.count > 1, root.hasSuffix("/") { root.removeLast() }
        var path = path
        while path.count > 1, path.hasSuffix("/") { path.removeLast() }
        if !path.hasPrefix("/") {
            if path == "." { return "" }
            if path.hasPrefix("./") { path.removeFirst(2) }
            return path.split(separator: "/").contains("..") ? nil : path
        }
        if path == root { return "" }
        let prefix = root == "/" ? "/" : root + "/"
        guard path.hasPrefix(prefix) else { return nil }
        let rest = String(path.dropFirst(prefix.count))
        return rest.split(separator: "/").contains("..") ? nil : rest
    }
}
