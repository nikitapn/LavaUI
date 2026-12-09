// What the GLSL extension knows about shaders and about glslangValidator's
// output, apart from running it: which stage a file is, whether it is
// written for Vulkan, which command checks it, and what the compiler said,
// placed on the document's lines. Stdlib only, so it is checked natively
// (`./check.sh`) and compiled into the WASI model unchanged.

/// The file name suffixes the extension answers for.
public let shaderExtensions = [
    "glsl", "vert", "frag", "geom", "comp", "tesc", "tese", "mesh", "task",
    "rgen", "rint", "rahit", "rchit", "rmiss", "rcall",
]

/// A pipeline stage, as glslangValidator's `-S` names it.
public enum ShaderStage: String, CaseIterable, Sendable {
    case vert, frag, geom, comp, tesc, tese, mesh, task, rgen, rint, rahit, rchit, rmiss, rcall

    /// The stage a file is: its extension (`blur.frag`), the extension
    /// before `.glsl` (`blur.frag.glsl`), or a `#pragma shader_stage(…)`
    /// line, as glslc reads it. Nil for a `.glsl` with none of those, which
    /// is a file other shaders include — it is not compiled on its own.
    public static func of(path: String, text: String) -> ShaderStage? {
        let name = path.split(separator: "/").last.map(String.init) ?? path
        let parts = name.lowercased().split(separator: ".").map(String.init)
        guard parts.count >= 2 else { return nil }
        if let stage = ShaderStage(rawValue: parts[parts.count - 1]) { return stage }
        if parts[parts.count - 1] == "glsl", parts.count >= 3, let stage = ShaderStage(rawValue: parts[parts.count - 2]) {
            return stage
        }
        return pragma(in: text)
    }

    /// glslc's names for `#pragma shader_stage(…)`.
    private static let pragmaNames: [String: ShaderStage] = [
        "vertex": .vert, "fragment": .frag, "geometry": .geom, "compute": .comp,
        "tesscontrol": .tesc, "tesseval": .tese, "mesh": .mesh, "task": .task,
        "raygen": .rgen, "intersect": .rint, "anyhit": .rahit, "closesthit": .rchit,
        "miss": .rmiss, "callable": .rcall,
    ]

    private static func pragma(in text: String) -> ShaderStage? {
        for line in text.split(separator: "\n", omittingEmptySubsequences: true).prefix(200) {
            let squeezed = line.filter { $0 != " " && $0 != "\t" }
            guard squeezed.hasPrefix("#pragmashader_stage("), let close = squeezed.firstIndex(of: ")") else { continue }
            let open = squeezed.index(squeezed.startIndex, offsetBy: "#pragmashader_stage(".count)
            return pragmaNames[String(squeezed[open..<close])]
        }
        return nil
    }
}

/// Whether a shader is Vulkan GLSL rather than OpenGL's: it uses something
/// only Vulkan has. Checked as Vulkan, an OpenGL shader fails on every loose
/// `uniform`; checked as OpenGL, a Vulkan one fails on every `set =`.
public func isVulkan(_ text: String) -> Bool {
    let squeezed = text.filter { $0 != " " && $0 != "\t" }
    return ["set=", "push_constant", "gl_VertexIndex", "gl_InstanceIndex", "subpassInput",
            "GL_EXT_ray_", "GL_EXT_mesh_shader", "GL_KHR_vulkan_glsl", "shaderRecordEXT",
            // Descriptor indexing and buffer addresses: Vulkan's extensions.
            "GL_EXT_nonuniform_qualifier", "nonuniformEXT", "GL_EXT_buffer_reference",
            "GL_EXT_scalar_block_layout"]
        .contains { squeezed.contains($0) }
}

/// Same as `isVulkan(_:)`, also consulting `#include`d files: a shader whose
/// descriptors and push constants live in a shared header (like
/// `volume_field.comp` including `volume_common.glsl`) has no Vulkan tokens of
/// its own, yet still compiles as Vulkan GLSL.
public func isVulkan(_ text: String, included: [String]) -> Bool {
    isVulkan(text) || included.contains(where: isVulkan)
}

/// The command that checks a shader. `file` nil reads the text from
/// standard input. Never writes a `.spv`: without `-o`, `-V` puts one in the
/// working directory, which is the user's folder.
public func checkCommand(stage: ShaderStage, vulkan: Bool, includeDirectory: String, file: String?) -> [String] {
    var argv = ["glslangValidator"]
    // OpenGL's is `-l`, which links as well: checked plainly, glslang does
    // not resolve `#include` at all, and `-G` holds OpenGL shaders to
    // SPIR-V's rules (every `in` needs a location).
    argv += vulkan ? ["-V", "--target-env", "vulkan1.2", "-o", "/dev/null"] : ["-l"]
    // `--stdin` before `-S`: the other way round, glslangValidator says
    // `-S` is missing.
    if file == nil { argv.append("--stdin") }
    argv += ["-S", stage.rawValue, "-I" + includeDirectory]
    if let file { argv.append(file) }
    return argv
}

/// One line of glslangValidator's report.
public struct CompilerMessage: Equatable, Sendable {
    public enum Severity: Equatable, Sendable { case error, warning }
    public var severity: Severity
    /// As the compiler named it: `0` or `stdin` for text from standard
    /// input, else the file — an included one for an error inside it.
    public var file: String
    /// One-based; nil for a message about no line, such as a link error.
    public var line: Int?
    public var text: String

    public init(severity: Severity, file: String, line: Int?, text: String) {
        self.severity = severity
        self.file = file
        self.line = line
        self.text = text
    }

    /// Whether it is about the text that was checked, not a file it includes.
    public func isAbout(checked: String?) -> Bool {
        file == "0" || file == "stdin" || file.isEmpty || (checked.map { file == $0 || file.hasSuffix("/" + $0) } ?? false)
    }
}

/// glslangValidator's output as messages: `ERROR: 0:4: 'x' : undeclared
/// identifier`, `WARNING: a.frag:2: …`, `ERROR: Linking vertex stage: …`.
/// Its own bookkeeping — "compilation terminated", the error count, "SPIR-V
/// is not generated", the echoed file name — is dropped.
public func parseCompilerOutput(_ output: String) -> [CompilerMessage] {
    var messages: [CompilerMessage] = []
    for raw in output.split(separator: "\n", omittingEmptySubsequences: true) {
        let line = raw.trimmingSpaces()
        let severity: CompilerMessage.Severity
        let rest: Substring
        if line.hasPrefix("ERROR: ") {
            severity = .error
            rest = line.dropFirst("ERROR: ".count)
        } else if line.hasPrefix("WARNING: ") {
            severity = .warning
            rest = line.dropFirst("WARNING: ".count)
        } else {
            continue
        }
        if rest.hasSuffix("compilation terminated") || rest.contains("compilation errors.") { continue }
        // `<file>:<line>: <text>`, where the file may itself hold colons.
        if let located = locate(rest) {
            messages.append(CompilerMessage(severity: severity, file: located.file, line: located.line,
                                            text: located.text))
        } else {
            messages.append(CompilerMessage(severity: severity, file: "", line: nil, text: String(rest)))
        }
    }
    // A shader that did not compile also fails to link ("Missing entry
    // point"), which says nothing more.
    if messages.contains(where: { $0.severity == .error && $0.line != nil }) {
        messages.removeAll { $0.line == nil && $0.text.hasPrefix("Linking") }
    }
    return messages
}

private func locate(_ rest: Substring) -> (file: String, line: Int, text: String)? {
    // The first `:<digits>: ` — a path does not usually look like that.
    var index = rest.startIndex
    while let colon = rest[index...].firstIndex(of: ":") {
        let afterColon = rest.index(after: colon)
        let digits = rest[afterColon...].prefix { $0.isNumber }
        let end = digits.endIndex
        if !digits.isEmpty, end < rest.endIndex, rest[end] == ":", let number = Int(digits) {
            let text = rest[rest.index(after: end)...].trimmingSpaces()
            return (String(rest[..<colon]), number, String(text))
        }
        index = afterColon
    }
    return nil
}

/// A problem on the checked document: zero-based line, UTF-8 byte columns.
public struct PlacedProblem: Equatable, Sendable {
    public var line: Int
    public var startColumn: Int
    public var endColumn: Int
    public var isError: Bool
    public var message: String
}

/// Puts each message on a line of `text`, the document that was checked.
/// A message about an included file goes on the `#include` line that names
/// it, saying where in that file — the line the user can act on from here.
/// The quoted token (`'x' : undeclared identifier`) is underlined when the
/// line holds it; otherwise the whole line, since glslang gives no columns.
public func place(_ messages: [CompilerMessage], in text: String, checkedName: String?) -> [PlacedProblem] {
    let lines = text.split(separator: "\n", omittingEmptySubsequences: false)
    func span(of line: Int, token: String?) -> (Int, Int) {
        guard lines.indices.contains(line) else { return (0, 0) }
        let bytes = Array(lines[line].utf8)
        var start = 0
        while start < bytes.count, bytes[start] == 0x20 || bytes[start] == 0x09 { start += 1 }
        var end = bytes.count
        while end > start, bytes[end - 1] == 0x20 || bytes[end - 1] == 0x09 || bytes[end - 1] == 0x0D { end -= 1 }
        if let token, !token.isEmpty, let at = find(Array(token.utf8), in: bytes) {
            return (at, at + token.utf8.count)
        }
        return (start, end)
    }
    var placed: [PlacedProblem] = []
    for message in messages {
        let isError = message.severity == .error
        if message.isAbout(checked: checkedName) {
            let line = max(0, min((message.line ?? 1) - 1, max(lines.count - 1, 0)))
            let (start, end) = span(of: line, token: message.line == nil ? nil : quotedToken(message.text))
            placed.append(PlacedProblem(line: line, startColumn: start, endColumn: end, isError: isError,
                                        message: message.text))
        } else {
            let name = message.file.split(separator: "/").last.map(String.init) ?? message.file
            let line = includeLine(naming: name, in: lines) ?? 0
            let (start, end) = span(of: line, token: nil)
            let at = message.line.map { "\(name):\($0)" } ?? name
            placed.append(PlacedProblem(line: line, startColumn: start, endColumn: end, isError: isError,
                                        message: "\(at): \(message.text)"))
        }
    }
    return placed
}

/// `'x' : undeclared identifier` → `x`.
func quotedToken(_ text: String) -> String? {
    guard text.first == "'", let close = text.dropFirst().firstIndex(of: "'") else { return nil }
    let token = String(text[text.index(after: text.startIndex)..<close])
    return token.isEmpty ? nil : token
}

private func includeLine(naming name: String, in lines: [Substring]) -> Int? {
    lines.firstIndex { line in
        let squeezed = line.filter { $0 != " " && $0 != "\t" }
        return squeezed.hasPrefix("#include") && (squeezed.contains("/" + name + "\"") || squeezed.contains("\"" + name + "\"")
            || squeezed.contains("<" + name + ">") || squeezed.contains("/" + name + ">"))
    }
}

private func find(_ needle: [UInt8], in haystack: [UInt8]) -> Int? {
    guard !needle.isEmpty, needle.count <= haystack.count else { return nil }
    for start in 0...(haystack.count - needle.count) where haystack[start..<(start + needle.count)].elementsEqual(needle) {
        return start
    }
    return nil
}

extension Substring {
    func trimmingSpaces() -> Substring {
        var s = self
        while let first = s.first, first == " " || first == "\t" || first == "\r" { s = s.dropFirst() }
        while let last = s.last, last == " " || last == "\t" || last == "\r" { s = s.dropLast() }
        return s
    }
}
