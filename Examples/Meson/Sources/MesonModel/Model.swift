import LavaLanguageServer
import LavaModelGuest
import MesonCore

// The Meson extension's model: a language server over MesonCore — methods,
// keyword arguments and f-string `@name@` coloured; hover for built-ins,
// keyword arguments, options and variables (with their value in effect
// and the comment above them, followed through `subdir` into the files
// that ran before this one); go to definition for variables, options,
// `subdir` and source files; completion; and unbalanced brackets and
// blocks, unclosed strings, missing folders and files and unknown options
// as problems. Files are read through the host, so on a remote folder this
// runs where the project is. No Foundation.

@_cdecl("lava_start")
func start() {
    ModelHost.start { () async -> Void in
        await LanguageServer.serveEditor { _ in makeLanguageServer() }
    }
}

/// Files read from disk, kept while their size and time stay the same: a
/// hover can read every meson.build that ran before this one.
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

func analysis(of document: TextDocument) async -> MesonAnalysis {
    let root = ModelHost.workspaceRoot
    let path = document.path ?? root + "/meson.build"
    let projectRoot = await MesonContext.projectRoot(from: parentDirectory(of: path), limit: root, read: readFile)
    return MesonAnalysis(path: path, text: document.text, context: MesonContext(projectRoot: projectRoot, read: readFile))
}

func location(_ place: MesonLocation, from document: TextDocument) async -> LSPLocation {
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
            .filter { $0.label.hasPrefix(prefix) }
            .map { item in
                let kind: Int
                switch item.kind {
                case .function: kind = 3
                case .method: kind = 2
                case .object: kind = 9
                case .variable: kind = 6
                case .option: kind = 10
                case .keyword: kind = 5
                }
                return CompletionItem(label: item.label, kind: kind, detail: item.detail)
            }
    }
    features.completionTriggers = ["."]
    features.semanticTokens = (
        legend: SemanticTokensLegend(tokenTypes: MesonSemanticKind.legend),
        tokens: { document in
            semanticTokens(scanMeson(document.text)).map { SemanticToken(bytes: $0.bytes, type: $0.kind.rawValue) }
        }
    )
    features.diagnostics = { document in
        await analysis(of: document).problems().map {
            LSPDiagnostic(range: document.range($0.bytes), severity: $0.isWarning ? .warning : .error,
                          source: "meson", message: $0.message)
        }
    }
    return LanguageServer(name: "meson", features: features)
}
