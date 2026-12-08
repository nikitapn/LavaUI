// GN's paths and labels, resolved to absolute file system paths. `//` is
// the source root — the folder holding the `.gn` file — and anything else
// is relative to the file's own folder.

/// `a/./b/../c` → `a/c`, keeping a leading `/`.
public func normalizePath(_ path: String) -> String {
    var parts: [Substring] = []
    for part in path.split(separator: "/", omittingEmptySubsequences: true) {
        if part == "." { continue }
        if part == "..", let last = parts.last, last != ".." {
            parts.removeLast()
            continue
        }
        parts.append(part)
    }
    return (path.hasPrefix("/") ? "/" : "") + parts.joined(separator: "/")
}

/// The folder a file is in.
public func parentDirectory(of path: String) -> String {
    guard let slash = path.lastIndex(of: "/") else { return "." }
    return slash == path.startIndex ? "/" : String(path[..<slash])
}

/// A GN file name (`//build/a.gni`, `../a.gni`, `/abs/a.gni`) as a path.
public func resolveGNPath(_ path: String, sourceRoot: String, currentDirectory: String) -> String {
    if path.hasPrefix("//") { return normalizePath(sourceRoot + "/" + path.dropFirst(2)) }
    if path.hasPrefix("/") { return normalizePath(path) }
    return normalizePath(currentDirectory + "/" + path)
}

public struct GNLabel: Equatable, Sendable {
    /// The folder whose `BUILD.gn` declares it, absolute.
    public var directory: String
    public var name: String
    public var buildFile: String { directory + "/BUILD.gn" }
}

/// `//a/b:c`, `//a/b` (meaning `//a/b:b`), `:c`, `../x:y`, with or without
/// a `(//toolchain)` after it. Nil for what is not a label.
public func parseLabel(_ text: String, sourceRoot: String, currentDirectory: String) -> GNLabel? {
    var label = Substring(text)
    if let paren = label.firstIndex(of: "(") { label = label[..<paren] }
    guard !label.isEmpty, !label.contains(" "), !label.contains("*") else { return nil }
    let dirPart: Substring, name: Substring
    if let colon = label.lastIndex(of: ":") {
        dirPart = label[..<colon]
        name = label[label.index(after: colon)...]
    } else {
        // A bare relative word is a file more often than a label: only `//`
        // makes one without a colon.
        guard label.hasPrefix("//") else { return nil }
        dirPart = label
        name = label.split(separator: "/").last ?? ""
    }
    guard !name.isEmpty else { return nil }
    let dir = dirPart.isEmpty
        ? currentDirectory
        : resolveGNPath(String(dirPart), sourceRoot: sourceRoot, currentDirectory: currentDirectory)
    return GNLabel(directory: dir, name: String(name))
}

/// The `buildconfig = "//…"` line of a `.gn` file.
public func buildConfigPath(inDotGN text: String) -> String? {
    let index = scanGN(text)
    guard let assignment = index.definition(of: "buildconfig") else { return nil }
    let value = assignment.valuePreview
    guard value.hasPrefix("\""), value.count > 2 else { return nil }
    return String(value.dropFirst().prefix { $0 != "\"" })
}
