import GLSLCheck
import LavaLanguageServer
import LavaModelGuest

// The GLSL extension's model: glslangValidator on shaders, as problems in
// the document being edited (`documentActions`, asked each time typing
// pauses, with the unsaved text) and as marks on the Explorer's rows
// (`fileDecorations`, every shader in the folder, from disk), plus a
// language server (`LavaLanguageServer`) answering hover for GLSL built-ins.
// On a remote folder all of it runs on the host, where the shaders and the
// compiler are. No Foundation.

@_cdecl("lava_start")
func start() {
    ModelHost.start { () async -> Void in
        Task {
            await LanguageServer.serveEditor { _ in makeLanguageServer() }
        }
        await EditorCommands.serve { invocation in
            switch invocation {
            case .discoverActions("check", let document):
                return await checkDocument(document)
            case .runAction("check", _, _):
                return InvocationResult()
            case .decorations("marks", _):
                return marks()
            default:
                return InvocationResult(error: "\(invocation.commandID) is not something this model does.")
            }
        }
    }
}

// MARK: - State

/// What the compiler last said about one file.
struct Outcome: Equatable {
    var errors = 0
    var warnings = 0
    /// The first problem, for the tooltip.
    var first = ""
}

/// Results by path relative to the folder. Single-threaded, as every model
/// is: only ever touched from the model's own executor.
enum Results {
    /// From disk, by `scan`; with the digest of the text they are for, so
    /// an unchanged file is not compiled again.
    nonisolated(unsafe) static var disk: [String: (digest: Int, outcome: Outcome)] = [:]
    /// From the editor's buffer, which wins while it has unsaved edits —
    /// until the file on disk changes (it was saved) or matches it.
    nonisolated(unsafe) static var live: [String: (digest: Int, diskDigest: Int?, outcome: Outcome)] = [:]
    nonisolated(unsafe) static var scanning = false
    nonisolated(unsafe) static var scanAgain = false
    nonisolated(unsafe) static var missingCompilerReported = false
    /// The include-only files, as last read: when one changes, every
    /// shader is compiled again, since any of them may include it.
    nonisolated(unsafe) static var includes: [String: Int] = [:]

    static func merged() -> [String: Outcome] {
        var all = disk.mapValues(\.outcome)
        for (path, entry) in live { all[path] = entry.outcome }
        return all
    }
}

func digest(_ text: String) -> Int {
    var hasher = Hasher()
    hasher.combine(text)
    return hasher.finalize()
}

/// `path` relative to the folder, as the marks name files.
func relative(_ path: String) -> String {
    let root = ModelHost.workspaceRoot
    return path.hasPrefix(root + "/") ? String(path.dropFirst(root.count + 1)) : path
}

// MARK: - Compiling

/// Runs the compiler, with `input` on its standard input when given.
func compile(_ argv: [String], input: String?) async -> (status: Int32, output: String)? {
    guard let process = try? HostProcess.start(argv) else { return nil }
    if let input {
        _ = try? await process.write(Array(input.utf8))
    }
    process.closeInput()
    var bytes: [UInt8] = []
    for await chunk in process.output where bytes.count < 1 << 20 { bytes += chunk }
    for await chunk in process.errors where bytes.count < 1 << 20 { bytes += chunk }
    let status = await process.exitStatus
    // `env` says 127 when there is no such program.
    if status == 127 {
        if !Results.missingCompilerReported {
            Results.missingCompilerReported = true
            ModelHost.log("glslangValidator was not found on PATH; shaders are not checked.")
        }
        return nil
    }
    return (status, String(decoding: bytes, as: UTF8.self))
}

func outcome(of messages: [CompilerMessage]) -> Outcome {
    var result = Outcome()
    for message in messages {
        if message.severity == .error { result.errors += 1 } else { result.warnings += 1 }
        if result.first.isEmpty {
            result.first = (message.line.map { "\($0): " } ?? "") + message.text
        }
    }
    return result
}

// MARK: - The document being edited

/// Whether a shader targets Vulkan GLSL, checking `#include`d headers when the
/// shader itself has no Vulkan-specific qualifiers.
func isVulkanShader(_ text: String, path: String) async -> Bool {
    if isVulkan(text) { return true }
    let includes = analyzeGLSL(text).includes
    guard !includes.isEmpty else { return false }
    let included = await collectIncludedDocuments(startingFrom: includes, relativeTo: path)
    return isVulkan(text, included: included.map(\.text))
}

/// The document's problems, from the text in the editor. A `.glsl` other
/// files include is not compiled on its own, and has none.
func checkDocument(_ document: ActionDocument) async -> InvocationResult {
    guard let stage = ShaderStage.of(path: document.path, text: document.text) else {
        return InvocationResult(diagnostics: [FileDiagnostics(path: document.path, diagnostics: [])])
    }
    let folder = document.path.split(separator: "/", omittingEmptySubsequences: false).dropLast()
        .joined(separator: "/")
    let vulkan = await isVulkanShader(document.text, path: document.path)
    let argv = checkCommand(stage: stage, vulkan: vulkan,
                            includeDirectory: folder.isEmpty ? ModelHost.workspaceRoot : folder, file: nil)
    guard let (_, output) = await compile(argv, input: document.text) else {
        return InvocationResult(diagnostics: nil)
    }
    let messages = parseCompilerOutput(output)
    let problems = place(messages, in: document.text, checkedName: nil).map { problem in
        Diagnostic(startLine: problem.line, startColumn: problem.startColumn,
                   endLine: problem.line, endColumn: problem.endColumn,
                   severity: problem.isError ? .error : .warning, message: problem.message)
    }
    // The tree follows the buffer too, until the file is saved.
    if !document.path.isEmpty {
        let path = relative(document.path)
        let result = outcome(of: messages)
        let before = Results.merged()[path]
        Results.live[path] = (digest(document.text), Results.disk[path]?.digest, result)
        if before != result { EditorCommands.decorationsChanged("marks") }
    }
    return InvocationResult(diagnostics: [FileDiagnostics(path: document.path, diagnostics: problems)])
}

// MARK: - Every shader in the folder

/// The marks as they are now; a scan starts behind them and, if it changes
/// anything, tells the editor to ask again. The editor asks when the folder
/// opens and whenever files in it change, so a save or a checkout is a scan.
func marks() -> InvocationResult {
    if Results.scanning {
        Results.scanAgain = true
    } else {
        Results.scanning = true
        Task { await scanUntilQuiet() }
    }
    let marks = Results.merged().sorted { $0.key < $1.key }.compactMap { path, result -> FileDecoration? in
        guard result.errors + result.warnings > 0 else { return nil }
        let count = result.errors > 0 ? result.errors : result.warnings
        let what = result.errors > 0
            ? "\(result.errors) error\(result.errors == 1 ? "" : "s")"
            : "\(result.warnings) warning\(result.warnings == 1 ? "" : "s")"
        return FileDecoration(path: path, tone: result.errors > 0 ? .error : .warning,
                              badge: count > 9 ? "9+" : String(count),
                              tooltip: "GLSL: \(what) — \(result.first)")
    }
    return InvocationResult(fileDecorations: marks)
}

func scanUntilQuiet() async {
    repeat {
        Results.scanAgain = false
        if await scan() { EditorCommands.decorationsChanged("marks") }
    } while Results.scanAgain
    Results.scanning = false
}

/// The folder's shaders, as ripgrep lists them: what git ignores is left
/// out, and it works outside a repository too.
func shaderFiles() async -> [String] {
    var argv = ["rg", "--files"]
    for suffix in shaderExtensions { argv += ["-g", "*.\(suffix)"] }
    guard let process = try? HostProcess.start(argv) else { return [] }
    process.closeInput()
    var bytes: [UInt8] = []
    for await chunk in process.output where bytes.count < 4 << 20 { bytes += chunk }
    for await _ in process.errors {}
    _ = await process.exitStatus
    return String(decoding: bytes, as: UTF8.self).split(separator: "\n").map(String.init).sorted()
}

/// Compiles every shader whose text changed since it was last compiled, a
/// few at a time. True when any mark changed.
func scan() async -> Bool {
    let before = Results.merged()
    let files = Array(await shaderFiles().prefix(2000))
    let present = Set(files)
    for path in Results.disk.keys where !present.contains(path) { Results.disk[path] = nil }
    for path in Results.live.keys where !present.contains(path) { Results.live[path] = nil }

    // A shader's result depends on what it includes as well as on its own
    // text. Includes are not followed per shader; a changed include-only
    // file — usually a `.glsl` — recompiles them all.
    var includes: [String: Int] = [:]
    for path in files where ShaderStage.of(path: path, text: "") == nil {
        if let text = try? await HostFiles.readText(path), ShaderStage.of(path: path, text: text) == nil {
            includes[path] = digest(text)
        }
    }
    if includes != Results.includes {
        if !Results.includes.isEmpty || !includes.isEmpty { Results.disk.removeAll() }
        Results.includes = includes
    }

    // Four compilers at a time: the host's limit is eight processes, and
    // the document's own check must still get one.
    await withTaskGroup(of: Void.self) { group in
        var next = 0
        while next < min(4, files.count) {
            let path = files[next]
            next += 1
            group.addTask { await check(path) }
        }
        while await group.next() != nil {
            guard next < files.count else { continue }
            let path = files[next]
            next += 1
            group.addTask { await check(path) }
        }
    }
    return Results.merged() != before
}

/// One shader from disk.
func check(_ path: String) async {
    guard let text = try? await HostFiles.readText(path) else {
        Results.disk[path] = nil
        return
    }
    let now = digest(text)
    // A buffer result is dropped once the file is what it described, or
    // has been written since.
    if let live = Results.live[path], live.digest == now || (live.diskDigest != nil && live.diskDigest != now) {
        Results.live[path] = nil
    }
    if Results.disk[path]?.digest == now { return }
    guard let stage = ShaderStage.of(path: path, text: text) else {
        Results.disk[path] = (now, Outcome())
        return
    }
    let absolute = ModelHost.workspaceRoot + "/" + path
    let folder = absolute.split(separator: "/", omittingEmptySubsequences: false).dropLast().joined(separator: "/")
    let vulkan = await isVulkanShader(text, path: absolute)
    let argv = checkCommand(stage: stage, vulkan: vulkan, includeDirectory: folder, file: absolute)
    guard let (_, output) = await compile(argv, input: nil) else { return }
    Results.disk[path] = (now, outcome(of: parseCompilerOutput(output)))
}

// MARK: - Language server

/// Serves LSP requests from the editor's language-server client over this
/// model's channel: hover on GLSL built-ins, go-to-definition for the
/// shader's own functions, structs, macros, globals and `#include` targets,
/// and semantic tokens for user types, functions, struct fields and macros.
func makeLanguageServer() -> LanguageServer {
    var features = LanguageServer.Features()
    features.hover = { document, offset in
        guard let (word, start, end) = identifier(at: offset, in: document.text),
              let doc = builtinDoc(for: word) else { return nil }
        let markdown = "```glsl\n\(doc.signatures.joined(separator: "\n"))\n```\n\(doc.summary)"
        return Hover(contents: .markdown(markdown), range: document.range(start..<end))
    }
    features.definition = { document, offset in
        await findDefinitions(in: document, at: offset)
    }
    features.semanticTokens = (
        legend: SemanticTokensLegend(tokenTypes: GLSLSemanticKind.legend),
        tokens: { document in
            await computeSemanticTokens(for: document)
        }
    )
    return LanguageServer(name: "glsl", features: features)
}

private func findDefinitions(in document: TextDocument, at offset: Int) async -> [LSPLocation] {
    let index = analyzeGLSL(document.text)
    guard let query = index.query(at: offset, in: document.text) else { return [] }
    let docPath = document.path ?? ""

    switch query {
    case .include(let includePath):
        guard let resolved = await resolveExistingInclude(includePath, relativeTo: docPath) else { return [] }
        let start = LSPPosition(line: 0, character: 0)
        return [LSPLocation(uri: TextDocument.uri(ofPath: resolved.path),
                            range: LSPRange(start: start, end: start))]

    case .symbol(let name):
        let local = index.definitions(named: name)
        if !local.isEmpty {
            return local.map { LSPLocation(uri: document.uri, range: document.range($0.nameBytes)) }
        }
        // Search #include'd files (depth-first, bounded to 16 files).
        let included = await collectIncludedDocuments(startingFrom: index.includes, relativeTo: docPath)
        for file in included {
            let matches = file.index.definitions(named: name)
            if !matches.isEmpty {
                let includedDoc = TextDocument(uri: TextDocument.uri(ofPath: file.path),
                                               text: file.text, encoding: document.encoding)
                return matches.map { LSPLocation(uri: includedDoc.uri, range: includedDoc.range($0.nameBytes)) }
            }
        }
        return []
    }
}

private func computeSemanticTokens(for document: TextDocument) async -> [SemanticToken] {
    let index = analyzeGLSL(document.text)
    var extraTypes: Set<String> = []
    var extraMacros: Set<String> = []
    if !index.includes.isEmpty, let docPath = document.path {
        let included = await collectIncludedDocuments(startingFrom: index.includes, relativeTo: docPath)
        for file in included {
            extraTypes.formUnion(file.index.userTypes)
            extraMacros.formUnion(file.index.macros)
        }
    }
    return index.semanticTokens(extraTypes: extraTypes, extraMacros: extraMacros).map { token in
        SemanticToken(bytes: token.bytes, type: token.kind.rawValue)
    }
}

private struct IncludedGLSL {
    let path: String
    let text: String
    let index: GLSLDocumentIndex
}

private func resolveExistingInclude(_ includePath: String, relativeTo docPath: String) async -> (path: String, text: String)? {
    let candidates = [
        resolveGLSLIncludePath(includePath, relativeTo: docPath),
        resolveGLSLIncludePath(includePath, relativeTo: ModelHost.workspaceRoot + "/_"),
    ]
    for path in candidates where !path.isEmpty {
        if let text = try? await HostFiles.readText(path) {
            return (path, text)
        }
    }
    return nil
}

private func collectIncludedDocuments(startingFrom includes: [GLSLInclude], relativeTo docPath: String) async -> [IncludedGLSL] {
    var visited: Set<String> = docPath.isEmpty ? [] : [docPath]
    var queue: [(includePath: String, fromPath: String)] = includes.map { ($0.path, docPath) }
    var collected: [IncludedGLSL] = []

    while !queue.isEmpty, collected.count < 16 {
        let next = queue.removeFirst()
        guard let resolved = await resolveExistingInclude(next.includePath, relativeTo: next.fromPath),
              visited.insert(resolved.path).inserted else { continue }
        let idx = analyzeGLSL(resolved.text)
        collected.append(IncludedGLSL(path: resolved.path, text: resolved.text, index: idx))
        for child in idx.includes {
            queue.append((child.path, resolved.path))
        }
    }
    return collected
}
