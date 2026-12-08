// A line on each of CMake's common commands, variables and keyword
// arguments, for hover and completion. Condensed from `cmake --help-command`.

public struct CMakeDoc: Sendable {
    public var signature: String
    public var summary: String
}

public let cmakeCommands: [String: CMakeDoc] = {
    var docs: [String: CMakeDoc] = [:]
    func c(_ name: String, _ arguments: String, _ summary: String) {
        docs[name] = CMakeDoc(signature: "\(name)(\(arguments))", summary: summary)
    }
    c("add_compile_definitions", "<definition>...", "Preprocessor definitions for every target in this folder and below.")
    c("add_compile_options", "<option>...", "Compiler options for every target in this folder and below.")
    c("add_custom_command", "OUTPUT <output>... COMMAND <command>... DEPENDS <file>...", "A rule that produces files, or runs at a target's build step.")
    c("add_custom_target", "<name> [ALL] [COMMAND <command>...]", "A target with no output file that runs commands.")
    c("add_definitions", "-D<definition>...", "Old form of `add_compile_definitions`.")
    c("add_dependencies", "<target> <dependency>...", "Makes a target build after others, without linking them.")
    c("add_executable", "<name> [WIN32] [MACOSX_BUNDLE] <source>...", "Builds a program.")
    c("add_library", "<name> [STATIC|SHARED|MODULE|OBJECT|INTERFACE] <source>...", "Builds a library; with no type, `BUILD_SHARED_LIBS` decides.")
    c("add_link_options", "<option>...", "Linker options for every target in this folder and below.")
    c("add_subdirectory", "<source_dir> [<binary_dir>] [EXCLUDE_FROM_ALL]", "Runs `<source_dir>/CMakeLists.txt` in a scope of its own, which starts with this one's variables.")
    c("add_test", "NAME <name> COMMAND <command> [<arg>...]", "A test, run by `ctest`.")
    c("block", "[SCOPE_FOR [POLICIES] [VARIABLES]] [PROPAGATE <var>...]", "A scope of its own until `endblock()`.")
    c("break", "", "Leaves the innermost loop.")
    c("cmake_minimum_required", "VERSION <min>[...<max>]", "The CMake versions this project needs, and the policies it expects.")
    c("cmake_parse_arguments", "<prefix> <options> <one_value_keywords> <multi_value_keywords> <args>...", "Parses a function's arguments into `<prefix>_<keyword>` variables.")
    c("cmake_path", "<operation> <path-var> ...", "Path manipulation that does not touch the disk.")
    c("cmake_policy", "SET <policy> NEW|OLD | PUSH | POP | VERSION <v>", "Sets a policy's behavior.")
    c("configure_file", "<input> <output> [@ONLY] [COPYONLY]", "Copies a file, replacing `@VAR@` and `${VAR}` with their values.")
    c("continue", "", "Goes to the next iteration of the innermost loop.")
    c("else", "[<condition>]", "The branch when nothing above matched.")
    c("elseif", "<condition>", "Another condition of an `if()`.")
    c("enable_language", "<language>...", "Enables a language after `project()`.")
    c("enable_testing", "", "Enables `add_test` and `ctest` for this folder and below.")
    c("endblock", "", "Ends a `block()`.")
    c("endforeach", "", "Ends a `foreach()`.")
    c("endfunction", "", "Ends a `function()`.")
    c("endif", "", "Ends an `if()`.")
    c("endmacro", "", "Ends a `macro()`.")
    c("endwhile", "", "Ends a `while()`.")
    c("execute_process", "COMMAND <command>... [OUTPUT_VARIABLE <var>] [RESULT_VARIABLE <var>]", "Runs commands at configure time.")
    c("export", "TARGETS <target>... FILE <file>", "Writes a file that imports targets from the build tree.")
    c("file", "<operation> ...", "File operations: `GLOB`, `READ`, `WRITE`, `COPY`, `DOWNLOAD`, …")
    c("find_file", "<var> <name>... [PATHS <path>...]", "Finds a file by name.")
    c("find_library", "<var> <name>... [PATHS <path>...]", "Finds a library by name.")
    c("find_package", "<name> [<version>] [REQUIRED] [COMPONENTS <component>...] [CONFIG|MODULE]", "Finds a package through its `Find<name>.cmake` or `<name>Config.cmake`.")
    c("find_path", "<var> <name>... [PATHS <path>...]", "Finds the folder holding a file.")
    c("find_program", "<var> <name>... [PATHS <path>...]", "Finds a program.")
    c("foreach", "<var> <item>... | IN LISTS <list>... | IN ITEMS <item>... | RANGE <stop>", "Runs the block once per item.")
    c("function", "<name> [<arg>...]", "Defines a command with a scope of its own; arguments beyond the named ones are in `ARGN`.")
    c("get_filename_component", "<var> <file> <mode>", "A part of a path: `DIRECTORY`, `NAME`, `NAME_WE`, `EXT`, `ABSOLUTE`, `REALPATH`.")
    c("get_property", "<var> <scope> PROPERTY <name>", "Reads a property.")
    c("get_target_property", "<var> <target> <property>", "Reads a target's property.")
    c("if", "<condition>", "Runs the block when the condition holds.")
    c("include", "<file|module> [OPTIONAL] [RESULT_VARIABLE <var>]", "Runs a file or module in this scope.")
    c("include_directories", "[AFTER|BEFORE] [SYSTEM] <dir>...", "Header folders for every target in this folder and below.")
    c("install", "TARGETS|FILES|DIRECTORY|PROGRAMS|EXPORT ... DESTINATION <dir>", "What `cmake --install` copies, and where.")
    c("link_directories", "<dir>...", "Library folders for every target in this folder and below.")
    c("link_libraries", "<item>...", "Libraries every target in this folder and below links.")
    c("list", "<operation> <list> ...", "List operations: `APPEND`, `LENGTH`, `GET`, `FIND`, `REMOVE_ITEM`, `SORT`, `TRANSFORM`, …")
    c("macro", "<name> [<arg>...]", "Defines a command that runs in the caller's scope, its arguments substituted as text.")
    c("mark_as_advanced", "[CLEAR|FORCE] <var>...", "Hides cache entries from the plain view of `ccmake` and the GUI.")
    c("math", "EXPR <var> \"<expression>\"", "Integer arithmetic.")
    c("message", "[STATUS|WARNING|AUTHOR_WARNING|SEND_ERROR|FATAL_ERROR|DEBUG] \"<message>\"", "Prints a message; `FATAL_ERROR` stops configuration.")
    c("option", "<variable> \"<help>\" [ON|OFF]", "A boolean cache entry the user can set: `-D<variable>=ON`.")
    c("project", "<name> [VERSION <version>] [DESCRIPTION <text>] [LANGUAGES <language>...]", "Names the project and enables its languages; sets `PROJECT_NAME`, `PROJECT_SOURCE_DIR`, ….")
    c("return", "[PROPAGATE <var>...]", "Leaves the current file or function.")
    c("set", "<variable> <value>... [CACHE <type> <docstring> [FORCE]] [PARENT_SCOPE]", "Sets a variable, or a cache entry.")
    c("set_property", "<scope> PROPERTY <name> <value>...", "Sets a property of a target, folder, source file, test or the global scope.")
    c("set_target_properties", "<target>... PROPERTIES <name> <value>...", "Sets properties of targets.")
    c("string", "<operation> ...", "String operations: `REPLACE`, `REGEX`, `TOLOWER`, `STRIP`, `JOIN`, `APPEND`, …")
    c("target_compile_definitions", "<target> <INTERFACE|PUBLIC|PRIVATE> <definition>...", "Preprocessor definitions for a target.")
    c("target_compile_features", "<target> <INTERFACE|PUBLIC|PRIVATE> <feature>...", "Language features a target needs: `cxx_std_20`.")
    c("target_compile_options", "<target> <INTERFACE|PUBLIC|PRIVATE> <option>...", "Compiler options for a target.")
    c("target_include_directories", "<target> [SYSTEM] <INTERFACE|PUBLIC|PRIVATE> <dir>...", "Header folders for a target.")
    c("target_link_directories", "<target> <INTERFACE|PUBLIC|PRIVATE> <dir>...", "Library folders for a target.")
    c("target_link_libraries", "<target> <PRIVATE|PUBLIC|INTERFACE> <item>...", "What a target links, and what passes on to those that link it.")
    c("target_link_options", "<target> <INTERFACE|PUBLIC|PRIVATE> <option>...", "Linker options for a target.")
    c("target_precompile_headers", "<target> <INTERFACE|PUBLIC|PRIVATE> <header>...", "Headers to precompile.")
    c("target_sources", "<target> <INTERFACE|PUBLIC|PRIVATE> <source>...", "More sources for a target.")
    c("unset", "<variable> [CACHE|PARENT_SCOPE]", "Removes a variable.")
    c("while", "<condition>", "Runs the block while the condition holds.")
    return docs
}()

public let cmakeVariables: [String: String] = [
    "CMAKE_SOURCE_DIR": "The top source folder.",
    "CMAKE_BINARY_DIR": "The top build folder.",
    "CMAKE_CURRENT_SOURCE_DIR": "The source folder of the CMakeLists.txt being run.",
    "CMAKE_CURRENT_BINARY_DIR": "The build folder of the CMakeLists.txt being run.",
    "CMAKE_CURRENT_LIST_DIR": "The folder of the file being run — an included file's own.",
    "CMAKE_CURRENT_LIST_FILE": "The file being run.",
    "PROJECT_NAME": "The name the nearest `project()` gave.",
    "PROJECT_SOURCE_DIR": "The source folder of the nearest `project()`.",
    "PROJECT_BINARY_DIR": "The build folder of the nearest `project()`.",
    "PROJECT_VERSION": "The version the nearest `project()` gave.",
    "CMAKE_PROJECT_NAME": "The top project's name.",
    "CMAKE_BUILD_TYPE": "`Debug`, `Release`, `RelWithDebInfo` or `MinSizeRel`, for single-configuration generators.",
    "CMAKE_INSTALL_PREFIX": "Where `cmake --install` puts things.",
    "CMAKE_MODULE_PATH": "Folders `include()` and `find_package()` search for modules.",
    "CMAKE_PREFIX_PATH": "Folders `find_*` and `find_package` search first.",
    "CMAKE_C_COMPILER": "The C compiler.",
    "CMAKE_CXX_COMPILER": "The C++ compiler.",
    "CMAKE_C_FLAGS": "Flags for every C compile.",
    "CMAKE_CXX_FLAGS": "Flags for every C++ compile.",
    "CMAKE_CXX_STANDARD": "The C++ standard targets are compiled with: 17, 20, 23.",
    "CMAKE_CXX_STANDARD_REQUIRED": "Fail rather than fall back to an older standard.",
    "CMAKE_CXX_EXTENSIONS": "Use the compiler's dialect (`gnu++20`) rather than the plain standard.",
    "CMAKE_C_STANDARD": "The C standard targets are compiled with.",
    "CMAKE_EXPORT_COMPILE_COMMANDS": "Write `compile_commands.json` into the build folder.",
    "CMAKE_POSITION_INDEPENDENT_CODE": "Compile position-independent code.",
    "CMAKE_RUNTIME_OUTPUT_DIRECTORY": "Where programs and DLLs go.",
    "CMAKE_LIBRARY_OUTPUT_DIRECTORY": "Where shared libraries and modules go.",
    "CMAKE_ARCHIVE_OUTPUT_DIRECTORY": "Where static libraries go.",
    "CMAKE_SYSTEM_NAME": "The operating system being built for: `Linux`, `Windows`, `Darwin`.",
    "CMAKE_SYSTEM_PROCESSOR": "The processor being built for.",
    "CMAKE_HOST_SYSTEM_NAME": "The operating system CMake runs on.",
    "CMAKE_VERSION": "CMake's version.",
    "CMAKE_CURRENT_FUNCTION": "The function being run.",
    "BUILD_SHARED_LIBS": "Whether `add_library` with no type builds shared libraries.",
    "BUILD_TESTING": "Whether tests are built (from `include(CTest)`).",
    "WIN32": "True on Windows.",
    "UNIX": "True on Unix-like systems, macOS included.",
    "APPLE": "True on Apple systems.",
    "LINUX": "True on Linux.",
    "MSVC": "True with Microsoft's compiler, or one that acts like it.",
    "ARGN": "A function's arguments past the named ones.",
    "ARGC": "The number of arguments a function was given.",
    "ARGV": "Every argument a function was given.",
]

public let cmakeKeywords: [String: String] = [
    "PUBLIC": "For this target and those that link it.",
    "PRIVATE": "For this target only.",
    "INTERFACE": "For those that link this target, not the target itself.",
    "REQUIRED": "Fail configuration when it is not found.",
    "COMPONENTS": "Parts of the package that must be found.",
    "OPTIONAL_COMPONENTS": "Parts of the package to find if they are there.",
    "CACHE": "A cache entry, kept between runs and set with `-D`.",
    "PARENT_SCOPE": "Set in the calling scope, not this one.",
    "FORCE": "Overwrite the cache entry even if it is set.",
    "STATIC": "A static library.",
    "SHARED": "A shared library.",
    "MODULE": "A library to load at run time, not to link.",
    "OBJECT": "Compiled objects, without an archive.",
    "ALIAS": "Another name for an existing target.",
    "IMPORTED": "A target built elsewhere.",
    "DESTINATION": "Where it is installed.",
    "VERSION": "A version.",
    "LANGUAGES": "The languages the project uses.",
    "EXCLUDE_FROM_ALL": "Not built by default.",
]

public func cmakeDocMarkdown(_ doc: CMakeDoc) -> String {
    "```cmake\n\(doc.signature)\n```\n\(doc.summary)"
}
