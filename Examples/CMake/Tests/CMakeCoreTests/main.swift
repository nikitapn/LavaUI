// Native checks for CMakeCore: `./check.sh`. Builds a small project in a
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
    cmake_minimum_required(VERSION 3.20)
    # Build the demo.
    Project(demo LANGUAGES CXX)
    set(SOURCES main.cpp "util ${PART}.cpp")
    set(DOC_DIR "${CMAKE_SOURCE_DIR}/docs" CACHE PATH "Where the docs go")
    option(WITH_GUI "Build the window" OFF)
    list(APPEND SOURCES extra.cpp)
    set(nested ${prefix_${kind}})
    #[[ a bracket
    comment ]]
    message([=[a [[bracket]] argument]=])
    add_library(core STATIC core.cpp)
    target_compile_definitions(core PRIVATE $<$<CONFIG:Debug>:DEBUG=${LEVEL}>)
    function(add_demo name) # trailing
      foreach(f IN LISTS ARGN)
      endforeach()
    endfunction()
    if(WITH_GUI)
    elseif(UNIX)
    else()
    endif()
    """
    let index = scanCMake(text)
    expect(index.problems.isEmpty, "a well-formed file has no problems: \(index.problems)")
    expect(index.commands.contains { $0.name == "project" }, "command names are lowercased")
    expect(index.references.map(\.name) == ["PART", "CMAKE_SOURCE_DIR", "kind", "LEVEL"], "references: \(index.references.map(\.name))")
    expect(index.variables.map(\.name) == ["SOURCES", "DOC_DIR", "WITH_GUI", "SOURCES", "nested", "name", "f"],
           "variables: \(index.variables.map(\.name))")
    let doc = index.variable("DOC_DIR")
    expect(doc?.cached == true && doc?.documentation == "Where the docs go", "a cache entry's documentation")
    expect(doc?.valuePreview == "\"${CMAKE_SOURCE_DIR}/docs\"", "value preview: \(doc?.valuePreview ?? "")")
    expect(index.variable("WITH_GUI")?.documentation == "Build the window", "an option's help")
    expect(index.variable("SOURCES")?.command == "list", "the last set")
    expect(index.targets.map(\.name) == ["core"] && index.targets.first?.kind == "STATIC", "targets")
    expect(index.functions.first?.name == "add_demo" && index.functions.first?.parameters == ["name"], "functions")
    expect(index.generatorExpressions.count == 1 && slice(text, index.generatorExpressions[0]) == "$<$<CONFIG:Debug>:DEBUG=${LEVEL}>",
           "a nested generator expression: \(index.generatorExpressions.map { slice(text, $0) })")
    expect(index.comments.contains { slice(text, $0).hasPrefix("#[[ a bracket\n") }, "a bracket comment")
    let bracket = index.commands.first { $0.name == "message" }?.arguments.first
    expect(bracket?.kind == .bracket && bracket?.value == "a [[bracket]] argument", "a bracket argument: \(bracket?.value ?? "nil")")
    expect(index.commands.first { $0.name == "project" }.map { cmakeComment(above: $0.nameBytes.lowerBound, in: Array(text.utf8)) } == "Build the demo.",
           "the comment above")
}

do {
    let index = scanCMake("if(A)\n  foreach(x a b)\n  endif()\nadd_executable(app main.cpp\nset(X \"open\n")
    let messages = index.problems.map(\.message)
    expect(messages.contains { $0.contains("'endif()' closes the 'foreach()' on line 2") }, "mismatched block: \(messages)")
    expect(messages.contains { $0.contains("'add_executable(' is never closed") }, "unclosed command: \(messages)")
    expect(scanCMake("else()\n").problems.map(\.message) == ["'else()' is outside an 'if()'."], "stray else")
    expect(scanCMake("set(X ${A)\n").problems.map(\.message).contains("'${' is never closed."), "unclosed reference")
    expect(scanCMake("message hi\n").problems.first?.message == "'message' needs its arguments in brackets.", "no brackets")
}

do {
    let text = "add_library(core a.cpp)\nmy_helper(core ${X})\nfunction(my_helper)\nendfunction()\n#[[ one\ntwo ]]\n"
    let tokens = semanticTokens(scanCMake(text), text: text).map { "\(slice(text, $0.bytes)):\($0.kind)" }
    expect(tokens == ["core:target", "my_helper:function", "core:target", "${X}:variable", "my_helper:function",
                      "#[[ one:comment", "two ]]:comment"], "tokens: \(tokens)")
    let genex = "target_link_libraries(a $<TARGET_FILE:${B}>)\n"
    let kinds = semanticTokens(scanCMake(genex), text: genex).map { "\(slice(genex, $0.bytes)):\($0.kind)" }
    expect(kinds == ["$<TARGET_FILE::generatorExpression", "${B}:variable", ">:generatorExpression"], "a reference inside an expression: \(kinds)")
}

// MARK: A project

let root = FileManager.default.temporaryDirectory.appendingPathComponent("cmake-check-\(getpid())").path
defer { try? FileManager.default.removeItem(atPath: root) }
func write(_ path: String, _ text: String) {
    let url = URL(fileURLWithPath: root + "/" + path)
    try! FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
    try! text.write(to: url, atomically: true, encoding: .utf8)
}
let rootText = """
cmake_minimum_required(VERSION 3.20)
project(demo CXX)
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/tools")
include(Helpers)
# Every target's warnings.
set(WARNINGS -Wall)
option(WITH_GUI "Build the window" OFF)
add_subdirectory(lib)
add_subdirectory(src/app)
set(WARNINGS -Wextra)
"""
write("CMakeLists.txt", rootText)
write("tools/Helpers.cmake", "# Adds a demo program.\nfunction(add_demo name)\nendfunction()\nset(HELPER_LEVEL 3)\n")
write("lib/CMakeLists.txt", "# The library everything links.\nadd_library(mylib STATIC my.cpp)\nset(LIB_ONLY yes)\n")
write("lib/my.cpp", "")
let appText = """
add_executable(app main.cpp gone.cpp)
target_link_libraries(app PRIVATE mylib)
target_compile_options(app PRIVATE ${WARNINGS} ${HELPER_LEVEL} ${LIB_ONLY})
if(WITH_GUI)
endif()
add_demo(app)
add_subdirectory(missing)
include(${CMAKE_CURRENT_SOURCE_DIR}/nothere.cmake)
"""
write("src/app/CMakeLists.txt", appText)
write("src/app/main.cpp", "")

let read: @Sendable (String) async -> String? = { try? String(contentsOfFile: $0, encoding: .utf8) }
let projectRoot = await CMakeContext.projectRoot(from: root + "/src/app", limit: "/", read: read)
// src/ has no CMakeLists.txt; the walk goes past it.
expect(projectRoot == root, "the top project(): \(projectRoot)")
let app = CMakeAnalysis(path: root + "/src/app/CMakeLists.txt", text: appText, context: CMakeContext(projectRoot: root, read: read))

let toTarget = await app.definition(at: offset(of: "mylib", in: appText, plus: 1))
expect(toTarget.first?.path == root + "/lib/CMakeLists.txt", "a target in another folder: \(toTarget)")
let toWarnings = await app.definition(at: offset(of: "${WARNINGS}", in: appText, plus: 3))
expect(toWarnings.first?.path == root + "/CMakeLists.txt" && toWarnings.first?.bytes.lowerBound == offset(of: "WARNINGS -Wall", in: rootText),
       "the parent's value at the add_subdirectory call, not after: \(toWarnings)")
let toHelperVariable = await app.definition(at: offset(of: "${HELPER_LEVEL}", in: appText, plus: 3))
expect(toHelperVariable.first?.path == root + "/tools/Helpers.cmake", "a variable from an included module: \(toHelperVariable)")
let toFunction = await app.definition(at: offset(of: "add_demo", in: appText, plus: 1))
expect(toFunction.first?.path == root + "/tools/Helpers.cmake", "a function: \(toFunction)")
let toOption = await app.definition(at: offset(of: "WITH_GUI", in: appText, plus: 1))
expect(toOption.first?.path == root + "/CMakeLists.txt", "a variable in if(): \(toOption)")
let toSource = await app.definition(at: offset(of: "main.cpp", in: appText, plus: 1))
expect(toSource.first?.path == root + "/src/app/main.cpp", "a source file")

let libOnly = await app.hover(at: offset(of: "${LIB_ONLY}", in: appText, plus: 3))
expect(libOnly?.markdown == "`LIB_ONLY` is not set here.", "a sibling's scope does not leak: \(libOnly?.markdown ?? "nil")")
let warnings = await app.hover(at: offset(of: "${WARNINGS}", in: appText, plus: 3))
expect(warnings?.markdown.contains("-Wall") == true && warnings?.markdown.contains("Every target's warnings.") == true,
       "variable hover: \(warnings?.markdown ?? "nil")")
let option = await app.hover(at: offset(of: "WITH_GUI", in: appText))
expect(option?.markdown.contains("Build the window") == true && option?.markdown.contains("cache entry") == true,
       "option hover: \(option?.markdown ?? "nil")")
let target = await app.hover(at: offset(of: "mylib", in: appText))
expect(target?.markdown.contains("add_library(mylib STATIC)") == true && target?.markdown.contains("The library everything links.") == true,
       "target hover: \(target?.markdown ?? "nil")")
let function = await app.hover(at: offset(of: "add_demo", in: appText))
expect(function?.markdown.contains("function(add_demo name)") == true && function?.markdown.contains("Adds a demo program.") == true,
       "function hover: \(function?.markdown ?? "nil")")
let builtin = await app.hover(at: offset(of: "target_link_libraries", in: appText))
expect(builtin?.markdown.contains("What a target links") == true, "command hover")
let keyword = await app.hover(at: offset(of: "PRIVATE", in: appText))
expect(keyword?.markdown.contains("For this target only.") == true, "keyword hover")

let commands = await app.completions(at: offset(of: "add_demo", in: appText)).map(\.label)
expect(commands.contains("add_demo") && commands.contains("target_sources") && !commands.contains("mylib"), "command completion")
let arguments = await app.completions(at: offset(of: "mylib", in: appText)).map(\.label)
expect(arguments.contains("mylib") && arguments.contains("PUBLIC") && arguments.contains("WITH_GUI"), "argument completion")
let names = await app.completions(at: offset(of: "WARNINGS}", in: appText)).map(\.label)
expect(names.contains("WARNINGS") && names.contains("CMAKE_SOURCE_DIR") && !names.contains("PUBLIC"), "inside ${")

let problems = await app.problems().map(\.message)
expect(problems.contains { $0.contains("src/app/gone.cpp does not exist") }, "a missing source: \(problems)")
expect(problems.contains { $0.contains("src/app/missing/CMakeLists.txt does not exist") }, "a missing subdirectory")
expect(problems.contains { $0.contains("src/app/nothere.cmake does not exist") }, "a missing include")
expect(!problems.contains { $0.contains("main.cpp") }, "a present source is fine")

if failures > 0 {
    print("\(failures) check(s) failed")
    exit(1)
}
print("CMake: all checks passed")
