// Native checks for GLSLCheck: `./check.sh`. Runs the real glslangValidator
// where it is installed, since what matters is reading what it prints.
import Foundation

var failures = 0
func expect(_ condition: @autoclosure () -> Bool, _ what: String, line: Int = #line) {
    if !condition() {
        failures += 1
        print("FAIL line \(line): \(what)")
    }
}

// MARK: Stages

expect(ShaderStage.of(path: "/a/blur.frag", text: "") == .frag, "extension")
expect(ShaderStage.of(path: "/a/Blur.VERT", text: "") == .vert, "case-insensitive")
expect(ShaderStage.of(path: "/a/blur.comp.glsl", text: "") == .comp, "double extension")
expect(ShaderStage.of(path: "/a/lib.glsl", text: "#pragma shader_stage( fragment )\n") == .frag, "pragma")
expect(ShaderStage.of(path: "/a/common.glsl", text: "float f(float x) { return x; }\n") == nil, "include-only")
expect(ShaderStage.of(path: "/a/notes.txt", text: "") == nil, "not a shader")

// MARK: Vulkan or OpenGL

expect(isVulkan("layout(set = 0, binding = 1) uniform sampler2D t;"), "set =")
expect(isVulkan("layout(push_constant) uniform P { mat4 m; } p;"), "push constant")
expect(isVulkan("void main() { gl_Position = vec4(gl_VertexIndex); }"), "Vulkan built-in")
expect(!isVulkan("#version 330\nuniform float t;\nvoid main() {}"), "OpenGL")
expect(!isVulkan("#version 450\n#include \"common.glsl\"\nvoid main() {}"), "no Vulkan tokens in file alone")
expect(isVulkan("#version 450\n#include \"common.glsl\"\nvoid main() {}",
                included: ["layout(push_constant) uniform PC { vec4 v; } pc;"]),
       "Vulkan tokens from included header")

// MARK: Reading the compiler

let stdinOutput = """
stdin
ERROR: 0:4: 'x' : undeclared identifier
ERROR: 0:4: '' : compilation terminated
ERROR: 2 compilation errors.  No code generated.


"""
let parsed = parseCompilerOutput(stdinOutput)
expect(parsed == [CompilerMessage(severity: .error, file: "0", line: 4, text: "'x' : undeclared identifier")],
       "stdin output: \(parsed)")

let includeOutput = """
ERROR: /work/shaders/common.glsl:1: 'undefinedThing' : undeclared identifier
WARNING: stdin:2: 'foo' : something mild
ERROR: Linking vertex stage: Missing entry point: Each stage requires one entry point
SPIR-V is not generated for failed compile or link
"""
let three = parseCompilerOutput(includeOutput)
expect(three.count == 2, "the link error only follows the compile error, and is dropped: \(three)")
expect(three.first?.file == "/work/shaders/common.glsl" && three.first?.line == 1, "included file: \(three)")
expect(three.dropFirst().first?.severity == .warning, "warning")
let linkOnly = parseCompilerOutput("ERROR: Linking vertex stage: Missing entry point: Each stage requires one entry point\n")
expect(linkOnly.count == 1 && linkOnly[0].line == nil, "a link error on its own is kept: \(linkOnly)")

// MARK: Placing problems on the document

let document = """
#version 450
#include "common.glsl"
void main() {
    c = vec4(x, 1.0);
}
"""
let placed = place(three + linkOnly + parsed, in: document, checkedName: nil)
expect(placed.count == 4, "placed all: \(placed)")
expect(placed[0].line == 1 && placed[0].message == "common.glsl:1: 'undefinedThing' : undeclared identifier",
       "an included file's error goes on its #include: \(placed[0])")
expect(placed[2].line == 0, "a link error goes on the first line: \(placed[2])")
let x = placed[3]
expect(x.line == 3 && x.startColumn == 13 && x.endColumn == 14, "the quoted token is underlined: \(x)")
let wholeLine = place([CompilerMessage(severity: .error, file: "0", line: 3, text: "syntax error")], in: document,
                      checkedName: nil)
expect(wholeLine.first.map { $0.startColumn == 0 && $0.endColumn == 13 } == true, "else the line's text: \(wholeLine)")
let pastTheEnd = place([CompilerMessage(severity: .error, file: "0", line: 99, text: "eof")], in: document,
                       checkedName: nil)
expect(pastTheEnd.first?.line == 4, "a line past the end is the last one: \(pastTheEnd)")

// MARK: Hover

let line = "    color = texture(uSrc, uv) * 4.0;"
let at = identifier(at: 13, in: line)
expect(at?.word == "texture" && at?.start == 12 && at?.end == 19, "the word under the pointer: \(String(describing: at))")
expect(identifier(at: 19, in: line)?.word == "texture", "just after a word is still the word")
expect(identifier(at: 31, in: line) == nil, "a number is not a word")
expect(identifier(at: 0, in: line) == nil, "nor a space")
expect(builtinDoc(for: "texture")?.summary.hasPrefix("Samples the texture") == true, "a function")
expect(builtinDoc(for: "mix")?.signatures.count == 3, "every signature")
expect(builtinDoc(for: "gl_Position")?.signatures == ["out vec4 gl_Position"], "a variable")
expect(builtinDoc(for: "vec2")?.summary == "A vector of 2 floats; components x, y (also r, g and s, t).",
       "a vector type names only its own components: \(String(describing: builtinDoc(for: "vec2")))")
expect(builtinDoc(for: "mat3x4")?.summary == "A matrix of floats with 3 columns and 4 rows.", "a matrix type")
expect(builtinDoc(for: "usampler2DArray")?.summary.contains("2D array texture of unsigned integer texels") == true,
       "a sampler: \(String(describing: builtinDoc(for: "usampler2DArray")))")
expect(builtinDoc(for: "sampler2DShadow")?.summary.contains("depth reference") == true, "a shadow sampler")
expect(builtinDoc(for: "myFunction") == nil, "the shader's own words get no card")

// MARK: Definitions, includes, and semantic tokens

let sampleShader = """
#version 450
#include "common/math.glsl"
#define MAX_STEPS 16

struct Material {
    vec3 albedo;
    float roughness;
};

layout(set = 0, binding = 0) uniform FrameData {
    mat4 viewProj;
} frame;

float shade(Material m, vec3 n);

float shade(Material m, vec3 n) {
    vec3 col = m.albedo.rgb;
    return clamp(dot(col, n), 0.0, float(MAX_STEPS));
}

void main() {
    Material mat;
    float s = shade(mat, vec3(0.0, 1.0, 0.0));
}
"""
let idx = analyzeGLSL(sampleShader)
expect(idx.includes.count == 1 && idx.includes[0].path == "common/math.glsl", "include parsed: \(idx.includes)")
expect(resolveGLSLIncludePath("../shared/util.glsl", relativeTo: "/repo/shaders/2d/quad.frag") == "/repo/shaders/shared/util.glsl",
       "relative include resolution")
expect(idx.userTypes.contains("Material") && idx.userTypes.contains("FrameData"), "user types: \(idx.userTypes)")
expect(idx.macros.contains("MAX_STEPS"), "macros: \(idx.macros)")

// Forward decl vs full definition: prefers the body definition of `shade`.
let shadeDefs = idx.definitions(named: "shade")
expect(shadeDefs.count == 1 && shadeDefs[0].isDefinition, "prefers function definition: \(shadeDefs)")
let shadeSlice = String(decoding: Array(sampleShader.utf8)[shadeDefs[0].nameBytes], as: UTF8.self)
expect(shadeSlice == "shade", "exact name range: \(shadeSlice)")

// Include query on #include line
let includeOffset = sampleShader.utf8.distance(from: sampleShader.utf8.startIndex,
                                               to: sampleShader.range(of: "common/math.glsl")!.lowerBound)
expect(idx.query(at: includeOffset, in: sampleShader) == .include(path: "common/math.glsl"), "include query")

// Semantic tokens: Material (type), shade (function), MAX_STEPS (macro), albedo (property), NOT .rgb swizzle, NOT clamp/vec3 built-ins.
let semTokens = idx.semanticTokens()
let semNames = semTokens.map { (String(decoding: Array(sampleShader.utf8)[$0.bytes], as: UTF8.self), $0.kind) }
expect(semNames.contains { $0.0 == "Material" && $0.1 == .type }, "Material typed: \(semNames)")
expect(semNames.contains { $0.0 == "shade" && $0.1 == .function }, "shade function: \(semNames)")
expect(semNames.contains { $0.0 == "MAX_STEPS" && $0.1 == .macro }, "MAX_STEPS macro: \(semNames)")
expect(semNames.contains { $0.0 == "albedo" && $0.1 == .property }, "albedo property: \(semNames)")
expect(!semNames.contains { $0.0 == "rgb" }, "swizzle not coloured as property: \(semNames)")
expect(!semNames.contains { $0.0 == "clamp" || $0.0 == "vec3" }, "built-ins stay with CodeLexer: \(semNames)")

// MARK: Against the real compiler

func run(_ argv: [String], input: String?, in directory: String) -> String {
    let process = Process()
    process.executableURL = URL(fileURLWithPath: "/usr/bin/env")
    process.arguments = argv
    process.currentDirectoryURL = URL(fileURLWithPath: directory)
    let output = Pipe(), stdin = Pipe()
    process.standardOutput = output
    process.standardError = output
    process.standardInput = stdin
    try! process.run()
    if let input { stdin.fileHandleForWriting.write(Data(input.utf8)) }
    try? stdin.fileHandleForWriting.close()
    let data = output.fileHandleForReading.readDataToEndOfFile()
    process.waitUntilExit()
    return String(decoding: data, as: UTF8.self)
}

let hasCompiler = FileManager.default.isExecutableFile(atPath: "/usr/bin/glslangValidator")
    || ProcessInfo.processInfo.environment["PATH"]?.split(separator: ":")
        .contains { FileManager.default.isExecutableFile(atPath: "\($0)/glslangValidator") } == true
if hasCompiler {
    let scratch = FileManager.default.temporaryDirectory.appendingPathComponent("glsl-check-\(getpid())")
    try! FileManager.default.createDirectory(at: scratch, withIntermediateDirectories: true)
    defer { try? FileManager.default.removeItem(at: scratch) }
    try! "float q = undefinedThing;\n".write(to: scratch.appendingPathComponent("common.glsl"), atomically: true,
                                             encoding: .utf8)
    let shader = """
    #version 450
    #extension GL_GOOGLE_include_directive : require
    #include "common.glsl"
    layout(set = 0, binding = 0) uniform sampler2D t;
    void main() { gl_Position = vec4(k); }
    """
    let argv = checkCommand(stage: .vert, vulkan: isVulkan(shader), includeDirectory: scratch.path, file: nil)
    let output = run(argv, input: shader, in: scratch.path)
    let problems = place(parseCompilerOutput(output), in: shader, checkedName: nil)
    expect(problems.map(\.line) == [2, 4], "real compiler, include and body: \(problems) from \(output)")
    expect(problems.last?.message.contains("'k'") == true, "real compiler, message: \(problems)")
    // An OpenGL shader resolves its includes too.
    let openGL = """
    #version 330
    #extension GL_GOOGLE_include_directive : require
    #include "common.glsl"
    uniform float t;
    out vec4 c;
    void main() { c = vec4(t); }
    """
    expect(!isVulkan(openGL), "an OpenGL shader")
    let glOutput = run(checkCommand(stage: .frag, vulkan: false, includeDirectory: scratch.path, file: nil),
                       input: openGL, in: scratch.path)
    let glProblems = place(parseCompilerOutput(glOutput), in: openGL, checkedName: nil)
    expect(glProblems.count == 1 && glProblems[0].line == 2 && glProblems[0].message.contains("undefinedThing"),
           "OpenGL include resolved: \(glProblems) from \(glOutput)")
    let leftovers = (try? FileManager.default.contentsOfDirectory(atPath: scratch.path)) ?? []
    expect(!leftovers.contains { $0.hasSuffix(".spv") }, "no .spv written: \(leftovers)")

    // A Vulkan compute shader whose descriptors and push constants live only in
    // an included header must still be compiled as Vulkan GLSL.
    let vkHeader = """
    layout(push_constant) uniform PC { uvec4 res; } pc;
    layout(std430, set = 0, binding = 0) buffer Out { float data[]; };
    """
    try! vkHeader.write(to: scratch.appendingPathComponent("vk_common.glsl"), atomically: true, encoding: .utf8)
    let vkComp = """
    #version 450
    #extension GL_GOOGLE_include_directive : require
    layout(local_size_x = 4) in;
    #include "vk_common.glsl"
    void main() { data[gl_GlobalInvocationID.x] = float(pc.res.x); }
    """
    let vkVulkan = isVulkan(vkComp, included: [vkHeader])
    expect(vkVulkan, "compute shader detects Vulkan from included header")
    let vkOutput = run(checkCommand(stage: .comp, vulkan: vkVulkan, includeDirectory: scratch.path, file: nil),
                       input: vkComp, in: scratch.path)
    let vkMessages = parseCompilerOutput(vkOutput)
    expect(vkMessages.isEmpty, "Vulkan compute shader with header-only descriptors compiles cleanly: \(vkMessages)")

    // Every shader in this repository is fine as written, checked as the
    // model checks it: stage, Vulkan or not, and from disk.
    let root = CommandLine.arguments.count > 1
        ? URL(fileURLWithPath: CommandLine.arguments[1]).appendingPathComponent("../..").standardizedFileURL.path
        : FileManager.default.currentDirectoryPath
    let folder = root + "/canvas/src/shaders/2d"
    let names = ((try? FileManager.default.contentsOfDirectory(atPath: folder)) ?? []).sorted()
    var checked = 0
    for name in names {
        let path = folder + "/" + name
        guard let text = try? String(contentsOfFile: path, encoding: .utf8),
              let stage = ShaderStage.of(path: path, text: text) else { continue }
        let output = run(checkCommand(stage: stage, vulkan: isVulkan(text), includeDirectory: folder, file: path),
                         input: nil, in: folder)
        let messages = parseCompilerOutput(output)
        expect(messages.isEmpty, "\(name) is clean as the model checks it: \(messages)")
        checked += 1
    }
    expect(checked >= 10, "found the repository's shaders: \(checked) in \(folder)")
    print("checked \(checked) shaders from the repository")
} else {
    print("glslangValidator not installed: skipped the checks against it")
}

if failures > 0 {
    print("\(failures) checks failed")
    exit(1)
}
print("all checks passed")
