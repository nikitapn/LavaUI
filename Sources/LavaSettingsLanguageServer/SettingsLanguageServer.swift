import Foundation
import LavaEditorSettings
import LavaLanguageServer

/// A language server for the editor's own settings files — `editor.json` and
/// a folder's `.lava/settings.json` — run in the editor's process and
/// spoken to by its own LSP client like any other: completion of the keys
/// and values that fit where the caret is, hover with what a setting does
/// and what is in effect, and the settings check on the unsaved text.
public enum SettingsLanguageServer {
    public static let name = "lava-settings"
    /// The language id the editor gives the two files.
    public static let languageID = "lava-settings"

    /// A server reading `context` afresh for every request, so it follows
    /// the editor's settings and extensions as they are read again.
    public static func make(context: @escaping @Sendable () -> SettingsServerContext) -> LanguageServer {
        @Sendable func settings(for document: TextDocument) -> SettingsFeatures? {
            guard let path = document.path else { return nil }
            let context = context()
            guard let kind = context.kind(of: URL(fileURLWithPath: path).standardizedFileURL.path) else { return nil }
            return SettingsFeatures(context: context, kind: kind, file: URL(fileURLWithPath: path))
        }

        var features = LanguageServer.Features()
        features.completionTriggers = ["\""]
        features.completion = { document, offset in
            guard let settings = settings(for: document) else { return [] }
            return settings.completions(in: document.text, at: offset).enumerated().map { index, item in
                let kind = switch item.kind { case .property: 10; case .value: 12; case .keyword: 14 }
                var completion = CompletionItem(
                    label: item.label,
                    kind: kind,
                    detail: item.detail,
                    documentation: item.documentation.map(MarkupContent.markdown),
                    textEdit: TextEdit(range: document.range(item.replace), newText: item.snippet),
                    isSnippet: true)
                completion.sortText = String(format: "%04d", index)
                return completion
            }
        }
        features.hover = { document, offset in
            guard let settings = settings(for: document),
                  let hover = settings.hover(in: document.text, at: offset) else { return nil }
            return Hover(contents: .markdown(hover.markdown), range: document.range(hover.bytes))
        }
        features.diagnostics = { document in
            guard let settings = settings(for: document) else { return [] }
            return settings.problems(in: document.text).map {
                LSPDiagnostic(range: document.range($0.bytes), severity: $0.isError ? .error : .warning,
                              source: "settings", message: $0.message)
            }
        }
        return LanguageServer(name: name, features: features)
    }
}

/// A language server in this process, as a byte stream in and out: what
/// the editor wraps as the "process" its client talks to.
public final class InProcessLanguageServer: @unchecked Sendable {
    private let continuation: AsyncStream<[UInt8]>.Continuation
    private let pump: Task<Void, Never>

    /// `output` gets the server's framed messages, on a task of its own.
    public init(_ server: LanguageServer, output: @escaping @Sendable (Data) -> Void) async {
        let (stream, continuation) = AsyncStream.makeStream(of: [UInt8].self)
        self.continuation = continuation
        let connection = await server.connect(send: { output(Data($0)) })
        pump = Task { for await bytes in stream { await connection.receive(bytes) } }
    }

    public func write(_ data: Data) { continuation.yield(Array(data)) }
    public func closeInput() { continuation.finish() }
    public func kill() {
        continuation.finish()
        pump.cancel()
    }
}
