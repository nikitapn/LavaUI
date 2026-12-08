// Native checks for GNCore: `./check.sh`. Builds a small source tree in a
// temporary folder and asks it what the language server would.
import Foundation

var failures = 0
func expect(_ condition: @autoclosure () -> Bool, _ what: String, line: Int = #line) {
    if !condition() {
        failures += 1
        print("FAIL line \(line): \(what)")
    }
}

func offset(of needle: String, in text: String, plus extra: Int = 0) -> Int {
    text.utf8.count - text[text.range(of: needle)!.lowerBound...].utf8.count + extra
}

func slice(_ text: String, _ range: Range<Int>) -> String {
    String(decoding: Array(text.utf8)[range], as: UTF8.self)
}

// MARK: Scanning

do {
    let text = """
    # Whether to build the demo.
    # Off on bots.
    enable_demo = true
    sources = [ "a.cc", "$root_gen_dir/b.cc", "${target_gen_dir}/c.cc", "\\$x" ]
    declare_args() {
      # Where the toolkit is.
      toolkit_dir = "//third_party/kit"
    }
    """
    let index = scanGN(text)
    expect(index.problems.isEmpty, "a well-formed file has no problems: \(index.problems)")
    expect(index.expansions.map(\.name) == ["root_gen_dir", "target_gen_dir"], "expansions: \(index.expansions.map(\.name))")
    expect(slice(text, index.expansions[1].bytes) == "${target_gen_dir}", "an expansion spans its braces")
    expect(index.strings.contains { $0.value == "$x" }, "an escaped dollar is not an expansion")
    let demo = index.definition(of: "enable_demo")
    expect(demo?.comment == "Whether to build the demo.\nOff on bots.", "the comment above: \(demo?.comment ?? "nil")")
    expect(demo?.valuePreview == "true", "value preview")
    expect(index.definition(of: "toolkit_dir")?.inDeclareArgs == true, "declare_args")
    expect(index.definition(of: "enable_demo")?.inDeclareArgs == false, "not declare_args")
}

do {
    let index = scanGN("group(\"a\") {\n  deps = [ \":b\" )\n  x = \"open\n}\n")
    let messages = index.problems.map(\.message)
    expect(messages.contains { $0.contains("closes the '['") }, "mismatched bracket: \(messages)")
    expect(messages.contains { $0.contains("not closed on its line") }, "unterminated string: \(messages)")
    expect(scanGN("a = [ 1, 2").problems.map(\.message) == ["'[' is never closed."], "unclosed at end")
}

do {
    let text = "my_template(\"x\") {\n}\nexecutable(\"y\") {\n  sources = [ \"$z\" ]\n}\ntemplate(\"my_template\") {\n}\n"
    let tokens = semanticTokens(scanGN(text))
    let functions = tokens.filter { $0.kind == .function }.map { slice(text, $0.bytes) }
    expect(functions == ["my_template", "my_template"], "templates are functions, executable is not: \(functions)")
    expect(tokens.contains { $0.kind == .parameter && slice(text, $0.bytes) == "$z" }, "expansion token")
}

// MARK: Paths and labels

expect(normalizePath("/a/b/../c/./d") == "/a/c/d", "normalize")
expect(resolveGNPath("//build/x.gni", sourceRoot: "/src", currentDirectory: "/src/a") == "/src/build/x.gni", "//")
expect(resolveGNPath("../x.gni", sourceRoot: "/src", currentDirectory: "/src/a/b") == "/src/a/x.gni", "relative")
expect(parseLabel("//base:base_unittests", sourceRoot: "/s", currentDirectory: "/s/x")
       == GNLabel(directory: "/s/base", name: "base_unittests"), "full label")
expect(parseLabel("//base", sourceRoot: "/s", currentDirectory: "/s/x") == GNLabel(directory: "/s/base", name: "base"), "implicit name")
expect(parseLabel(":lib", sourceRoot: "/s", currentDirectory: "/s/x") == GNLabel(directory: "/s/x", name: "lib"), "local")
expect(parseLabel("//a:b(//build/toolchain:host)", sourceRoot: "/s", currentDirectory: "/s")?.name == "b", "toolchain")
expect(parseLabel("foo.cc", sourceRoot: "/s", currentDirectory: "/s") == nil, "a file is not a label")
expect(buildConfigPath(inDotGN: "buildconfig = \"//build/BUILDCONFIG.gn\"\n") == "//build/BUILDCONFIG.gn", ".gn")

// MARK: A tree

let root = FileManager.default.temporaryDirectory.appendingPathComponent("gn-check-\(getpid())").path
defer { try? FileManager.default.removeItem(atPath: root) }
func write(_ path: String, _ text: String) {
    let url = URL(fileURLWithPath: root + "/" + path)
    try! FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
    try! text.write(to: url, atomically: true, encoding: .utf8)
}
write(".gn", "buildconfig = \"//build/BUILDCONFIG.gn\"\n")
write("build/BUILDCONFIG.gn", "is_debug = true\nimport(\"//build/templates.gni\")\n")
write("build/templates.gni", """
# Builds a unit test binary.
template("unit_test") {
  executable(target_name) {
    forward_variables_from(invoker, "*")
  }
}
declare_args() {
  # Use the system's zlib.
  use_system_zlib = false
}
""")
write("base/BUILD.gn", "static_library(\"base\") {\n  sources = [ \"a.cc\" ]\n}\n")
write("base/a.cc", "")
let appText = """
import("//build/missing.gni")
unit_test("app_tests") {
  sources = [ "a.cc" ]
  deps = [ "//base", ":helper" ]
  if (use_system_zlib && is_debug) { }
}
source_set("helper") { }
"""
write("app/BUILD.gn", appText)

let read: @Sendable (String) async -> String? = { try? String(contentsOfFile: $0, encoding: .utf8) }
let sourceRoot = await GNContext.sourceRoot(from: root + "/app", limit: "/", read: read)
expect(sourceRoot == root, "the source root is where .gn is: \(sourceRoot)")
let app = GNAnalysis(path: root + "/app/BUILD.gn", text: appText, context: GNContext(sourceRoot: sourceRoot, read: read))

let reached = await app.reachableFiles().map { $0.path }
expect(reached == [root + "/build/BUILDCONFIG.gn", root + "/build/templates.gni"], "build config and its imports: \(reached)")

let toTemplate = await app.definition(at: offset(of: "unit_test(", in: appText, plus: 3))
expect(toTemplate.first?.path == root + "/build/templates.gni", "a template call goes to its definition: \(toTemplate)")
let toBase = await app.definition(at: offset(of: "//base", in: appText, plus: 3))
expect(toBase.first?.path == root + "/base/BUILD.gn" && toBase.first?.bytes.lowerBound == 15, "a label goes to its target: \(toBase)")
let toHelper = await app.definition(at: offset(of: ":helper", in: appText, plus: 2))
expect(toHelper.first?.path == root + "/app/BUILD.gn", "a local label: \(toHelper)")
let toArg = await app.definition(at: offset(of: "use_system_zlib", in: appText, plus: 2))
expect(toArg.first?.path == root + "/build/templates.gni", "an argument from the build config's imports: \(toArg)")

let argHover = await app.hover(at: offset(of: "use_system_zlib", in: appText))
expect(argHover?.markdown.contains("build argument") == true && argHover?.markdown.contains("Use the system's zlib.") == true,
       "an argument's hover has its comment: \(argHover?.markdown ?? "nil")")
let templateHover = await app.hover(at: offset(of: "unit_test(", in: appText))
expect(templateHover?.markdown.contains("Builds a unit test binary.") == true, "template hover: \(templateHover?.markdown ?? "nil")")
let builtinHover = await app.hover(at: offset(of: "source_set", in: appText))
expect(builtinHover?.markdown.contains("target type") == true, "built-in hover")
let labelHover = await app.hover(at: offset(of: "//base", in: appText, plus: 2))
expect(labelHover?.markdown.contains("static_library(\"base\")") == true, "label hover: \(labelHover?.markdown ?? "nil")")

let completions = await app.completions().map(\.label)
expect(completions.contains("unit_test") && completions.contains("use_system_zlib") && completions.contains("rebase_path"),
       "completions")

let problems = await app.problems()
expect(problems.count == 1 && problems[0].isWarning && problems[0].message.contains("//build/missing.gni"),
       "a missing import: \(problems)")

if failures > 0 {
    print("\(failures) check(s) failed")
    exit(1)
}
print("GN: all checks passed")
