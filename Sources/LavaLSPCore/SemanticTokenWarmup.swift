/// Which files to fill the semantic-token cache for first, while the editor
/// is idle: those most likely to be opened next.
public enum SemanticTokenWarmup {
    /// `files` reordered: the paths of the session's tabs first, in their
    /// order — a tab not yet shown is the likeliest next — then the files
    /// beside them, then the rest by path. Each path once; a tab outside
    /// `files` is kept, since being a tab is reason enough.
    public static func order(files: [String], tabs: [String]) -> [String] {
        var seen = Set<String>()
        var result: [String] = []
        result.reserveCapacity(files.count + tabs.count)
        func add(_ path: String) { if seen.insert(path).inserted { result.append(path) } }
        tabs.forEach(add)
        let folders = Set(tabs.map(folder))
        let sorted = files.sorted()
        for path in sorted where folders.contains(folder(of: path)) { add(path) }
        sorted.forEach(add)
        return result
    }

    private static func folder(of path: String) -> Substring {
        path.lastIndex(of: "/").map { path[..<$0] } ?? ""
    }
}

extension SemanticTokenWarmup {
    /// Folder names whose contents are someone else's code: built, rarely
    /// opened, and often far larger than the project — this repository's
    /// `canvas/third-party` is 7 000 files against the project's 1 500.
    /// Asking a server about each was minutes of CPU per pass, and a TBB
    /// test header kept sourcekit-lsp's clangd at 100% long after the
    /// request timed out.
    public static let vendoredFolders: Set<String> = [
        "third-party", "third_party", "thirdparty", "3rdparty", "3rd-party",
        "vendor", "vendored", "external", "extern", "node_modules", "Pods", "Carthage",
    ]

    /// The submodule paths `.gitmodules` names, relative to its folder.
    public static func submodules(gitmodules: String) -> [String] {
        gitmodules.split(whereSeparator: \.isNewline).compactMap { line in
            let parts = line.split(separator: "=", maxSplits: 1)
            guard parts.count == 2, parts[0].trimmingCharacters(in: .whitespaces) == "path" else { return nil }
            let path = parts[1].trimmingCharacters(in: .whitespaces)
            return path.isEmpty ? nil : path
        }
    }

    /// Whether `path`, under `root`, is vendored: inside a submodule or a
    /// folder named like one. Opening such a file still colours it — this
    /// only keeps it out of the background pass.
    public static func isVendored(_ path: String, root: String, submodules: [String]) -> Bool {
        let base = root.hasSuffix("/") ? root : root + "/"
        guard path.hasPrefix(base) else { return false }
        let relative = path.dropFirst(base.count)
        if submodules.contains(where: { relative.hasPrefix($0 + "/") }) { return true }
        return relative.split(separator: "/").dropLast().contains { vendoredFolders.contains(String($0)) }
    }

    /// Whether the server `select` chose for a file can colour it properly
    /// without a tab asking. A C-family file needs its flags: from a compile
    /// database, or from a SwiftPM target, whose sources sit under
    /// `Sources/`, `Tests/` or `Plugins/` — anywhere else in a package
    /// sourcekit-lsp hands it to clangd with no flags at all. A Swift or
    /// C-family file only a guess would serve is skipped too.
    public static func worthAsking(path: String, language: String, root: String,
                                   reason: LanguageServerConfig.Reason) -> Bool {
        let strict = ["c", "cpp", "objective-c", "objective-cpp", "swift"].contains(language)
        switch reason {
        case .compileDatabase: return true
        case .fallback: return !strict
        case .marker:
            guard language != "swift", strict else { return true }
            let base = root.hasSuffix("/") ? root : root + "/"
            return ["Sources/", "Tests/", "Plugins/"].contains { path.hasPrefix(base + $0) }
        }
    }
}
