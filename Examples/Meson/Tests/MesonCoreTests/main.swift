// Native checks for MesonCore: `./check.sh`. Builds a small project in a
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
    project('demo', 'c', version : '1.0')
    # The C compiler.
    cc = meson.get_compiler('c')
    srcs = files('a.c',
      'b.c')
    msg = f'built @name@ on @0@'
    long = '''
    two lines'''
    if cc.get_id() == 'gcc'
      foreach s, n : {'a': 1}
        message(s)
      endforeach
    elif true
    else
    endif
    """
    let index = scanMeson(text)
    expect(index.problems.isEmpty, "a well-formed file has no problems: \(index.problems)")
    expect(index.calls.filter(\.isMethod).map(\.function) == ["get_compiler", "get_id"], "methods: \(index.calls.filter(\.isMethod).map(\.function))")
    expect(index.calls.first { $0.function == "get_compiler" }?.receiver == "meson", "receiver")
    expect(index.keywords.map(\.name) == ["version"], "keywords: \(index.keywords.map(\.name))")
    expect(index.keywords.first?.function == "project", "the keyword's function")
    expect(index.calls.first { $0.function == "files" }?.stringArguments.map(\.value) == ["a.c", "b.c"], "files() arguments over lines")
    expect(index.substitutions.map(\.name) == ["name"], "only @identifier@ substitutes: \(index.substitutions.map(\.name))")
    expect(index.definition(of: "cc")?.comment == "The C compiler.", "comment above")
    expect(index.loopVariables.map(\.name) == ["s", "n"], "foreach variables")
    expect(index.strings.contains { $0.value == "\ntwo lines" }, "a triple-quoted string")
}

do {
    let index = scanMeson("if true\n  foreach x : y\n  endif\nexecutable('a', [ 'b' )\nx = 'open\n")
    let messages = index.problems.map(\.message)
    expect(messages.contains { $0.contains("'endif' closes the block opened on line 2") }, "mismatched block: \(messages)")
    expect(messages.contains { $0.contains("closes the '['") }, "mismatched bracket: \(messages)")
    expect(messages.contains { $0.contains("not closed on its line") }, "unterminated string: \(messages)")
    expect(scanMeson("if x\n").problems.map(\.message) == ["This block is never closed with 'endif'."], "unclosed if")
    expect(scanMeson("else\n").problems.map(\.message) == ["'else' is outside an 'if'."], "stray else")
}

do {
    let text = "lib = static_library('x', 'x.c', install : true)\nv = lib.name()\nm = f'@v@'\n"
    let kinds = semanticTokens(scanMeson(text)).map { "\(slice(text, $0.bytes)):\($0.kind)" }
    expect(kinds == ["install:parameter", "name:method", "@v@:substitution"], "tokens: \(kinds)")
}

// MARK: A project

let root = FileManager.default.temporaryDirectory.appendingPathComponent("meson-check-\(getpid())").path
defer { try? FileManager.default.removeItem(atPath: root) }
func write(_ path: String, _ text: String) {
    let url = URL(fileURLWithPath: root + "/" + path)
    try! FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
    try! text.write(to: url, atomically: true, encoding: .utf8)
}
write("meson.build", """
project('demo', 'c')
# Every target's warnings.
warnings = ['-Wall']
subdir('lib')
subdir('app')
warnings = ['-Wextra']
""")
write("meson.options", "option('with_gui', type : 'boolean', value : false,\n  description : 'Build the window')\n")
write("lib/meson.build", "# The library everything links.\nmylib = static_library('my', 'my.c')\n")
write("lib/my.c", "")
write("subprojects/other/meson.build", "project('other', 'c')\n")
let appText = """
exe = executable('app', files('main.c', 'gone.c'),
  link_with : mylib, c_args : warnings)
if get_option('with_gui') and get_option('buildtype') == 'debug'
endif
x = get_option('nope')
subdir('missing')
"""
write("app/meson.build", appText)
write("app/main.c", "")

let read: @Sendable (String) async -> String? = { try? String(contentsOfFile: $0, encoding: .utf8) }
let projectRoot = await MesonContext.projectRoot(from: root + "/app", limit: "/", read: read)
expect(projectRoot == root, "the project root: \(projectRoot)")
let subRoot = await MesonContext.projectRoot(from: root + "/subprojects/other", limit: "/", read: read)
expect(subRoot == root + "/subprojects/other", "a subproject is its own root: \(subRoot)")

let app = MesonAnalysis(path: root + "/app/meson.build", text: appText, context: MesonContext(projectRoot: projectRoot, read: read))

let toLib = await app.definition(at: offset(of: "mylib", in: appText, plus: 1))
expect(toLib.first?.path == root + "/lib/meson.build", "a sibling folder's variable: \(toLib)")
let toWarnings = await app.definition(at: offset(of: "warnings)", in: appText, plus: 1))
expect(toWarnings.first?.path == root + "/meson.build" && toWarnings.first?.bytes.lowerBound == offset(of: "warnings = ['-Wall']", in: "project('demo', 'c')\n# Every target's warnings.\nwarnings = ['-Wall']"),
       "the parent's value before the subdir call, not after: \(toWarnings)")
let toOption = await app.definition(at: offset(of: "with_gui", in: appText, plus: 1))
expect(toOption.first?.path == root + "/meson.options", "an option: \(toOption)")
let toMain = await app.definition(at: offset(of: "main.c", in: appText, plus: 1))
expect(toMain.first?.path == root + "/app/main.c", "a source file: \(toMain)")

let libHover = await app.hover(at: offset(of: "mylib", in: appText))
expect(libHover?.markdown.contains("The library everything links.") == true && libHover?.markdown.contains("lib/meson.build") == true,
       "variable hover: \(libHover?.markdown ?? "nil")")
let warningsHover = await app.hover(at: offset(of: "warnings)", in: appText))
expect(warningsHover?.markdown.contains("-Wall") == true, "the value in effect: \(warningsHover?.markdown ?? "nil")")
let optionHover = await app.hover(at: offset(of: "with_gui", in: appText))
expect(optionHover?.markdown.contains("Build the window") == true && optionHover?.markdown.contains("boolean") == true,
       "option hover: \(optionHover?.markdown ?? "nil")")
let functionHover = await app.hover(at: offset(of: "executable", in: appText))
expect(functionHover?.markdown.contains("Builds a program.") == true, "function hover")
let keywordHover = await app.hover(at: offset(of: "link_with", in: appText))
expect(keywordHover?.markdown.contains("keyword argument of") == true, "keyword hover: \(keywordHover?.markdown ?? "nil")")

let options = await app.completions(at: offset(of: "with_gui", in: appText, plus: 2)).map(\.label)
expect(options.first == "with_gui" && options.contains("buildtype"), "option completion: \(options.prefix(3))")
let names = await app.completions(at: offset(of: "x = get", in: appText)).map(\.label)
expect(names.contains("mylib") && names.contains("exe") && names.contains("executable") && names.contains("meson"),
       "variables, functions, objects")
let keywords = await app.completions(at: offset(of: "link_with", in: appText)).map(\.label)
expect(keywords.contains("dependencies"), "keywords inside a call")

let problems = await app.problems().map(\.message)
expect(problems.contains { $0.contains("app/gone.c does not exist") }, "a missing source: \(problems)")
expect(problems.contains { $0.contains("app/missing/meson.build does not exist") }, "a missing subdir")
expect(problems.contains { $0.contains("No option 'nope'") }, "an unknown option")
expect(!problems.contains { $0.contains("buildtype") || $0.contains("main.c") }, "built-in options and present files are fine")

if failures > 0 {
    print("\(failures) check(s) failed")
    exit(1)
}
print("Meson: all checks passed")
