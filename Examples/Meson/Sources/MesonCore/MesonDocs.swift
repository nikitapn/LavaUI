// A line on each of Meson's built-in functions, objects, common methods and
// keyword arguments, for hover and completion. Condensed from the Meson
// reference manual.

public struct MesonDoc: Sendable {
    public enum Kind: Sendable { case function, object, method, keyword }
    public var kind: Kind
    public var signature: String
    public var summary: String
}

public let mesonFunctions: [String: MesonDoc] = {
    var docs: [String: MesonDoc] = [:]
    func f(_ name: String, _ arguments: String, _ summary: String) {
        docs[name] = MesonDoc(kind: .function, signature: "\(name)(\(arguments))", summary: summary)
    }
    f("add_global_arguments", "arg..., language :", "Compiler arguments for every target of the whole build, subprojects included.")
    f("add_global_link_arguments", "arg..., language :", "Linker arguments for every target of the whole build.")
    f("add_languages", "lang..., required :, native :", "Enables more languages for the project.")
    f("add_project_arguments", "arg..., language :, native :", "Compiler arguments for every target of this project.")
    f("add_project_dependencies", "dep..., language :", "Dependencies every target of this project gets.")
    f("add_project_link_arguments", "arg..., language :", "Linker arguments for every target of this project.")
    f("add_test_setup", "name, env :, exe_wrapper :, timeout_multiplier :", "A named way to run the tests: `meson test --setup name`.")
    f("alias_target", "name, dep...", "A target that builds others: `ninja name`.")
    f("assert", "condition, message", "Stops configuration with the message if the condition is false.")
    f("benchmark", "name, executable, args :, …", "A benchmark, run by `meson test --benchmark`.")
    f("both_libraries", "name, sources..., …", "Builds a shared and a static library from the same objects.")
    f("build_target", "name, sources..., target_type :, …", "A target whose type is a keyword argument.")
    f("configuration_data", "dict", "A set of values for `configure_file` to substitute.")
    f("configure_file", "input :, output :, configuration :, command :, …", "Generates a file at configure time, from a template or a command.")
    f("custom_target", "name, input :, output :, command :, …", "Runs a command at build time to produce `output`.")
    f("debug", "message", "Prints a message only in the log.")
    f("declare_dependency", "sources :, include_directories :, link_with :, dependencies :, …", "A dependency made from this project's own parts, for others to use.")
    f("dependency", "name..., required :, version :, method :, fallback :, …", "Finds an external dependency through pkg-config, CMake, a config tool or a subproject.")
    f("disabler", "", "An object that disables every statement it is used in.")
    f("environment", "dict", "Environment variables for tests and commands.")
    f("error", "message...", "Stops configuration with an error.")
    f("executable", "name, sources..., dependencies :, link_with :, install :, …", "Builds a program.")
    f("files", "file...", "Files relative to this folder, usable from any other.")
    f("find_program", "name..., required :, native :, version :, dirs :", "Finds a program, on PATH or in the source tree.")
    f("generator", "exe, output :, arguments :, …", "A rule that turns each input into outputs, for `generator.process()`.")
    f("get_option", "name", "The value of a build option: from `meson.options` / `meson_options.txt`, or a built-in like `buildtype`.")
    f("get_variable", "name, fallback", "The value of a variable named by a string.")
    f("import", "module, required :", "Loads a module: `gnome`, `pkgconfig`, `python`, `fs`, `i18n`, …")
    f("include_directories", "dir..., is_system :", "Header folders, relative to this one, in source and build trees.")
    f("install_data", "file..., install_dir :, rename :", "Installs files as they are.")
    f("install_emptydir", "dir...", "Installs an empty folder.")
    f("install_headers", "file..., subdir :, preserve_path :", "Installs headers under `includedir`.")
    f("install_man", "file...", "Installs manual pages by their section.")
    f("install_subdir", "dir, install_dir :, …", "Installs a folder of the source tree.")
    f("install_symlink", "name, pointing_to :, install_dir :", "Installs a symbolic link.")
    f("is_disabler", "object", "Whether an object is a disabler.")
    f("is_variable", "name", "Whether a variable of that name exists.")
    f("jar", "name, sources..., …", "Builds a Java archive.")
    f("join_paths", "part...", "Joins path parts, as `/` does.")
    f("library", "name, sources..., …", "Builds a shared or static library, as `default_library` says.")
    f("message", "text...", "Prints a message during configuration.")
    f("option", "name, type :, value :, choices :, description :, …", "Declares a build option. Only in `meson.options` / `meson_options.txt`.")
    f("project", "name, language..., version :, license :, default_options :, meson_version :", "Names the project and its languages. The first call of the top meson.build.")
    f("range", "start, stop, step", "Numbers for a `foreach`.")
    f("run_command", "command..., check :, env :", "Runs a command at configure time and returns its result.")
    f("run_target", "name, command :, depends :", "A target that runs a command: `ninja name`.")
    f("set_variable", "name, value", "Sets a variable named by a string.")
    f("shared_library", "name, sources..., version :, soversion :, …", "Builds a shared library.")
    f("shared_module", "name, sources..., …", "Builds a shared library meant to be loaded, not linked.")
    f("static_library", "name, sources..., …", "Builds a static library.")
    f("structured_sources", "root, additional", "Sources laid out in folders, for languages that need it (Rust).")
    f("subdir", "dir, if_found :", "Runs `dir/meson.build` here, sharing every variable.")
    f("subdir_done", "", "Stops reading this meson.build.")
    f("subproject", "name, default_options :, required :, version :", "Configures a project in `subprojects/` as part of this one.")
    f("summary", "key, value, section :, bool_yn :", "A line in the summary printed at the end of configuration.")
    f("test", "name, executable, args :, env :, suite :, timeout :, …", "A test, run by `meson test`.")
    f("unset_variable", "name", "Removes a variable.")
    f("vcs_tag", "command :, input :, output :, replace_string :", "Writes the version control revision into a file at build time.")
    f("warning", "text...", "Prints a warning during configuration.")
    return docs
}()

public let mesonObjects: [String: MesonDoc] = {
    var docs: [String: MesonDoc] = [:]
    func o(_ name: String, _ summary: String) {
        docs[name] = MesonDoc(kind: .object, signature: name, summary: summary)
    }
    o("meson", "The build itself: versions, folders, the compilers, the project's name.")
    o("build_machine", "The machine the build runs on.")
    o("host_machine", "The machine the built programs will run on.")
    o("target_machine", "The machine a built compiler will generate code for.")
    return docs
}()

/// Methods by name, with what they are called on. Several objects share a
/// name (`get`, `found`); the line says which.
public let mesonMethods: [String: MesonDoc] = {
    var docs: [String: MesonDoc] = [:]
    func m(_ name: String, _ on: String, _ arguments: String, _ summary: String) {
        docs[name] = MesonDoc(kind: .method, signature: "\(on).\(name)(\(arguments))", summary: summary)
    }
    // meson
    m("current_source_dir", "meson", "", "This meson.build's folder in the source tree.")
    m("current_build_dir", "meson", "", "This meson.build's folder in the build tree.")
    m("project_source_root", "meson", "", "The current (sub)project's source folder.")
    m("project_build_root", "meson", "", "The current (sub)project's build folder.")
    m("global_source_root", "meson", "", "The top project's source folder.")
    m("global_build_root", "meson", "", "The build folder.")
    m("project_version", "meson", "", "The version `project()` gave.")
    m("project_name", "meson", "", "The name `project()` gave.")
    m("version", "meson / dep", "", "Meson's version, or a dependency's.")
    m("get_compiler", "meson", "language, native :", "The compiler object for a language.")
    m("is_cross_build", "meson", "", "Whether host and build machines differ.")
    m("is_subproject", "meson", "", "Whether this is being configured as a subproject.")
    m("add_install_script", "meson", "script, args...", "Runs a script after installing.")
    m("add_dist_script", "meson", "script, args...", "Runs a script when making a release tarball.")
    m("override_dependency", "meson", "name, dep", "Answers `dependency(name)` with this one, for the whole build.")
    m("override_find_program", "meson", "name, program", "Answers `find_program(name)` with this one.")
    m("backend", "meson", "", "The backend: `ninja`, `vs`, `xcode`.")
    m("can_run_host_binaries", "meson", "", "Whether built programs can run here.")
    // machines
    m("system", "machine", "", "The operating system: `linux`, `windows`, `darwin`, …")
    m("cpu_family", "machine", "", "The processor family: `x86_64`, `aarch64`, …")
    m("cpu", "machine", "", "The specific processor.")
    m("endian", "machine", "", "`little` or `big`.")
    // compiler
    m("get_id", "compiler", "", "The compiler: `gcc`, `clang`, `msvc`, …")
    m("find_library", "compiler", "name, required :, dirs :", "Finds a library the compiler can link, as a dependency.")
    m("has_header", "compiler", "header, prefix :, dependencies :", "Whether a header can be included.")
    m("has_function", "compiler", "name, prefix :, dependencies :", "Whether a function can be linked.")
    m("has_argument", "compiler", "argument", "Whether the compiler accepts an argument.")
    m("get_supported_arguments", "compiler", "argument...", "The arguments the compiler accepts, of these.")
    m("compiles", "compiler", "code, name :, args :", "Whether a snippet compiles.")
    m("links", "compiler", "code, name :, args :", "Whether a snippet compiles and links.")
    m("sizeof", "compiler", "type, prefix :", "A type's size.")
    // dependency, external program
    m("found", "dep / program", "", "Whether it was found.")
    m("full_path", "program / target", "", "Its absolute path.")
    m("partial_dependency", "dep", "compile_args :, link_args :, includes :", "Only some parts of a dependency.")
    m("get_variable", "dep", "pkgconfig :, cmake :, default_value :", "A variable the dependency's own files define.")
    // configuration_data
    m("set", "configuration_data", "name, value, description :", "Sets a value.")
    m("set10", "configuration_data", "name, bool", "Sets 1 or 0.")
    m("set_quoted", "configuration_data", "name, string", "Sets a string, quoted for C.")
    m("has", "configuration_data", "name", "Whether a value is set.")
    // strings
    m("format", "str", "value...", "Replaces `@0@`, `@1@`, … with the arguments.")
    m("split", "str", "separator", "Splits into an array.")
    m("join", "str", "array", "Joins an array with this string between.")
    m("strip", "str", "characters", "Removes spaces, or the characters, from both ends.")
    m("replace", "str", "old, new", "Replaces every occurrence.")
    m("startswith", "str", "prefix", "Whether it starts with the prefix.")
    m("endswith", "str", "suffix", "Whether it ends with the suffix.")
    m("to_lower", "str", "", "In lower case.")
    m("to_upper", "str", "", "In upper case.")
    m("underscorify", "str", "", "Every non-alphanumeric character as `_`.")
    m("version_compare", "str", "comparison", "Compares versions: `'>=1.2'`.")
    m("to_int", "str", "", "As a number.")
    // arrays and dicts
    m("length", "array", "", "The number of elements.")
    m("contains", "array / str", "item", "Whether it holds the item.")
    m("get", "array / dict / cfg", "index or key, fallback", "An element, or the fallback when there is none.")
    m("has_key", "dict", "key", "Whether the key is there.")
    m("keys", "dict", "", "The keys, sorted.")
    // targets
    m("extract_objects", "target", "source...", "The objects some sources compiled to.")
    m("extract_all_objects", "target", "recursive :", "Every object the target compiled.")
    m("name", "target", "", "The target's name.")
    m("process", "generator", "file..., extra_args :", "Runs the generator on files.")
    m("enabled", "feature", "", "Whether a feature option is enabled.")
    m("disabled", "feature", "", "Whether a feature option is disabled.")
    m("allowed", "feature", "", "Whether a feature option is not disabled.")
    m("auto", "feature", "", "Whether a feature option is auto.")
    m("require", "feature", "condition, error_message :", "Disables an auto feature, or fails an enabled one, when the condition is false.")
    return docs
}()

public let mesonKeywords: [String: String] = [
    "dependencies": "Dependencies to compile and link with.",
    "include_directories": "Header folders, from `include_directories()` or strings.",
    "link_with": "Libraries of this project to link with.",
    "link_whole": "Static libraries to link entirely.",
    "link_args": "Extra linker arguments.",
    "c_args": "Extra C compiler arguments.",
    "cpp_args": "Extra C++ compiler arguments.",
    "install": "Whether to install it.",
    "install_dir": "Where it is installed.",
    "sources": "Source files.",
    "version": "A version, or a version requirement.",
    "soversion": "The shared library's ABI version.",
    "required": "Whether configuration fails without it; a feature option works too.",
    "native": "For the build machine, not the host.",
    "fallback": "A subproject to use when the dependency is not found.",
    "default_options": "Option values used unless the user sets them.",
    "meson_version": "The Meson versions this project needs.",
    "license": "The project's license, as SPDX.",
    "input": "The input files.",
    "output": "The output file names.",
    "command": "The command, with `@INPUT@` and `@OUTPUT@`.",
    "configuration": "A `configuration_data` to substitute.",
    "build_by_default": "Whether `ninja` with no target builds it.",
    "gui_app": "A program without a console (Windows).",
    "win_subsystem": "The Windows subsystem: `console`, `windows`.",
    "pic": "Position-independent code.",
    "override_options": "Options for this target only.",
    "type": "The option's type: `string`, `boolean`, `combo`, `integer`, `array`, `feature`.",
    "value": "The option's default value.",
    "choices": "A combo or array option's allowed values.",
    "description": "What the option is for.",
    "args": "Arguments for the program.",
    "env": "Environment variables.",
    "suite": "The test suites it is in.",
    "timeout": "Seconds before it is stopped.",
    "is_parallel": "Whether it may run alongside other tests.",
    "method": "How to find it: `pkg-config`, `cmake`, `config-tool`, …",
    "modules": "Parts of the dependency to use (CMake, Boost, Qt).",
    "static": "Prefer a static library.",
    "check": "Fail configuration if the command fails.",
    "capture": "Write the command's output to the output file.",
    "depends": "Targets to build first.",
    "depend_files": "Files that rerun it when they change.",
]

/// Markdown for a hover.
public func mesonDocMarkdown(_ doc: MesonDoc) -> String {
    let what: String
    switch doc.kind {
    case .function: what = "function"
    case .object: what = "built-in object"
    case .method: what = "method"
    case .keyword: what = "keyword argument"
    }
    return "```meson\n\(doc.signature)\n```\n*\(what)* — \(doc.summary)"
}
