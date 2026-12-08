import GNCore
import LavaLanguageServer
import LavaModelGuest

// The GN extension's model: a language server over GNCore — `$var` and
// `${…}` inside strings and template calls coloured, hover for built-ins,
// build arguments (with the comment above them, as `gn args --list` shows)
// and labels, go-to-definition for imports, labels, templates and
// variables, completion, and unbalanced brackets, unclosed strings and
// missing imports as problems. Files are read through the host, so on a
// remote folder this runs where the source tree is. No Foundation.

@_cdecl("lava_start")
func start() {
    ModelHost.start { () async -> Void in
        await LanguageServer.serveEditor { _ in makeLanguageServer() }
    }
}

/// Files read from disk, kept while their size and time stay the same: a
/// hover reads the build config and everything it imports.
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

/// The document, with what `//` means for it.
func analysis(of document: TextDocument) async -> GNAnalysis {
    let root = ModelHost.workspaceRoot
    let path = document.path ?? root + "/BUILD.gn"
    let sourceRoot = await GNContext.sourceRoot(from: parentDirectory(of: path), limit: root, read: readFile)
    return GNAnalysis(path: path, text: document.text, context: GNContext(sourceRoot: sourceRoot, read: readFile))
}

func location(_ place: GNLocation, from document: TextDocument) async -> LSPLocation {
    let uri = TextDocument.uri(ofPath: place.path)
    if place.path == document.path { return LSPLocation(uri: uri, range: document.range(place.bytes)) }
    let text = await readFile(place.path) ?? ""
    let target = TextDocument(uri: uri, text: text, encoding: document.encoding)
    return LSPLocation(uri: uri, range: target.range(place.bytes))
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
        // Not inside a comment or a string.
        let index = scanGN(document.text)
        if index.tokens.contains(where: { ($0.kind == .comment || $0.kind == .string) && $0.bytes.contains(offset) && $0.bytes.lowerBound != offset }) {
            return []
        }
        var start = min(offset, bytes.count)
        while start > 0, bytes[start - 1] == 95 || (bytes[start - 1] | 0x20 >= 97 && bytes[start - 1] | 0x20 <= 122)
                || (bytes[start - 1] >= 48 && bytes[start - 1] <= 57) { start -= 1 }
        let prefix = String(decoding: bytes[start..<min(offset, bytes.count)], as: UTF8.self)
        return await analysis(of: document).completions()
            .filter { $0.label.hasPrefix(prefix) }
            .map { item in
                let kind: Int
                switch item.kind {
                case .function, .template: kind = 3
                case .variable: kind = 6
                case .argument: kind = 21
                }
                return CompletionItem(label: item.label, kind: kind, detail: item.detail)
            }
    }
    features.semanticTokens = (
        legend: SemanticTokensLegend(tokenTypes: GNSemanticKind.legend),
        tokens: { document in
            semanticTokens(scanGN(document.text)).map { SemanticToken(bytes: $0.bytes, type: $0.kind.rawValue) }
        }
    )
    features.diagnostics = { document in
        await analysis(of: document).problems().map {
            LSPDiagnostic(range: document.range($0.bytes), severity: $0.isWarning ? .warning : .error,
                          source: "gn", message: $0.message)
        }
    }
    return LanguageServer(name: "gn", features: features)
}
