import LavaLanguageServer
import LavaModelGuest
import CMakeCore

// The CMake extension's model: a language server over CMakeCore — `${…}`,
// generator expressions, user commands, targets and bracket comments
// coloured; hover for commands, keywords, variables (with the value in
// effect, followed through `include` and up the `add_subdirectory` scopes,
// and a cache entry's or option's help), functions and targets; go to
// definition for those and for `add_subdirectory`, `include` and source
// files; completion; and unbalanced brackets and blocks, unclosed strings
// and references, and missing folders, modules and sources as problems.
// Files are read through the host, so on a remote folder this runs where
// the project is. No Foundation.

@_cdecl("lava_start")
func start() {
    ModelHost.start { () async -> Void in
        await LanguageServer.serveEditor { _ in makeLanguageServer() }
    }
}

/// Files read from disk, kept while their size and time stay the same: a
/// hover can read every file of the project.
enum FileCache {
    nonisolated(unsafe) static var entries: [String: (size: UInt64, modified: UInt64, text: String)] = [:]
}

@Sendable func readFile(_ path: String) async -> String? {
    guard let status = try? await HostFiles.stat(path), status.kind == .file else {
        FileCache.entries[path] = nil
        return nil
    }
    if let cached = FileCache.entries[path], cached.size == status.size, cached.modified == status.modified {
        return cached.text
    }
    guard let text = try? await HostFiles.readText(path) else { return nil }
    FileCache.entries[path] = (status.size, status.modified, text)
    return text
}

func analysis(of document: TextDocument) async -> CMakeAnalysis {
    let root = ModelHost.workspaceRoot
    let path = document.path ?? root + "/CMakeLists.txt"
    let projectRoot = await CMakeContext.projectRoot(from: parentDirectory(of: path), limit: root, read: readFile)
    return CMakeAnalysis(path: path, text: document.text, context: CMakeContext(projectRoot: projectRoot, read: readFile))
}

func location(_ place: CMakeLocation, from document: TextDocument) async -> LSPLocation {
    let uri = TextDocument.uri(ofPath: place.path)
    if place.path == document.path { return LSPLocation(uri: uri, range: document.range(place.bytes)) }
    let text = await readFile(place.path) ?? ""
    return LSPLocation(uri: uri, range: TextDocument(uri: uri, text: text, encoding: document.encoding).range(place.bytes))
}

func makeLanguageServer() -> LanguageServer {
    var features = LanguageServer.Features()
    features.hover = { document, offset in
        guard let found = await analysis(of: document).hover(at: offset) else { return nil }
        return Hover(contents: .markdown(found.markdown), range: document.range(found.bytes))
    }
    features.definition = { document, offset in
        var locations: [LSPLocation] = []
        for place in await analysis(of: document).definition(at: offset) {
            locations.append(await location(place, from: document))
        }
        return locations
    }
    features.completion = { document, offset in
        let bytes = Array(document.text.utf8)
        var start = min(offset, bytes.count)
        while start > 0, bytes[start - 1] == 95 || (bytes[start - 1] | 0x20 >= 97 && bytes[start - 1] | 0x20 <= 122)
                || (bytes[start - 1] >= 48 && bytes[start - 1] <= 57) { start -= 1 }
        let prefix = String(decoding: bytes[start..<min(offset, bytes.count)], as: UTF8.self)
        return await analysis(of: document).completions(at: offset)
            .filter { $0.label.lowercased().hasPrefix(prefix.lowercased()) }
            .map { item in
                let kind: Int
                switch item.kind {
                case .command, .function: kind = 3
                case .variable: kind = 6
                case .target: kind = 7
                case .keyword: kind = 14
                }
                return CompletionItem(label: item.label, kind: kind, detail: item.detail)
            }
    }
    features.completionTriggers = ["{"]
    features.semanticTokens = (
        legend: SemanticTokensLegend(tokenTypes: CMakeSemanticKind.legend),
        tokens: { document in
            semanticTokens(scanCMake(document.text), text: document.text).map { SemanticToken(bytes: $0.bytes, type: $0.kind.rawValue) }
        }
    )
    features.diagnostics = { document in
        await analysis(of: document).problems().map {
            LSPDiagnostic(range: document.range($0.bytes), severity: $0.isWarning ? .warning : .error,
                          source: "cmake", message: $0.message)
        }
    }
    return LanguageServer(name: "cmake", features: features)
}
