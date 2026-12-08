// One line on each of GN's built-in functions, target types and variables,
// for hover and completion. Condensed from `gn help <name>`.

public struct GNDoc: Sendable {
    public enum Kind: Sendable { case function, target, variable, targetVariable }
    public var kind: Kind
    public var signature: String
    public var summary: String
}

public func gnDoc(for name: String) -> GNDoc? { gnDocs[name] }

public let gnDocs: [String: GNDoc] = {
    var docs: [String: GNDoc] = [:]
    func f(_ name: String, _ signature: String, _ summary: String) {
        docs[name] = GNDoc(kind: .function, signature: signature, summary: summary)
    }
    func t(_ name: String, _ summary: String) {
        docs[name] = GNDoc(kind: .target, signature: "\(name)(target_name) { ... }", summary: summary)
    }
    func v(_ name: String, _ summary: String) {
        docs[name] = GNDoc(kind: .variable, signature: name, summary: summary)
    }
    func tv(_ name: String, _ summary: String) {
        docs[name] = GNDoc(kind: .targetVariable, signature: name, summary: summary)
    }

    f("assert", "assert(<condition> [, <error string>])", "Fails generation with the message if the condition is false.")
    f("config", "config(config_name) { ... }", "Defines a named set of compiler and linker flags that targets apply with `configs`.")
    f("declare_args", "declare_args() { ... }", "Declares build arguments, overridable with `gn args` or `--args`. The comment above each is its documentation.")
    f("defined", "defined(identifier) / defined(scope.member)", "Whether a variable, or a member of a scope, has a value.")
    f("exec_script", "exec_script(filename, arguments = [], input_conversion = \"\", file_dependencies = [])", "Runs a Python script synchronously at generation time and returns its output.")
    f("filter_exclude", "filter_exclude(values, exclude_patterns)", "The values that match none of the patterns.")
    f("filter_include", "filter_include(values, include_patterns)", "The values that match one of the patterns.")
    f("filter_labels_exclude", "filter_labels_exclude(labels, exclude_patterns)", "The labels that match none of the label patterns.")
    f("filter_labels_include", "filter_labels_include(labels, include_patterns)", "The labels that match one of the label patterns.")
    f("foreach", "foreach(<loop_var>, <list>) { ... }", "Runs the block once for each item of the list.")
    f("forward_variables_from", "forward_variables_from(from_scope, variable_list_or_star, variable_to_not_forward_list = [])", "Copies variables from another scope, usually `invoker` in a template.")
    f("get_label_info", "get_label_info(target_label, what)", "A part of a label: \"name\", \"dir\", \"target_gen_dir\", \"root_out_dir\", \"toolchain\", \"label_no_toolchain\", …")
    f("get_path_info", "get_path_info(input, what)", "A part of a path: \"file\", \"name\", \"extension\", \"dir\", \"out_dir\", \"gen_dir\", \"abspath\".")
    f("get_target_outputs", "get_target_outputs(target_label)", "The outputs of a target declared earlier in the same file.")
    f("getenv", "getenv(env_var_name)", "An environment variable's value, or an empty string.")
    f("import", "import(\"//path/to/file.gni\")", "Runs a .gni file and merges what it defines into this scope.")
    f("label_matches", "label_matches(target_label, label_patterns)", "Whether the label matches one of the patterns.")
    f("not_needed", "not_needed(variable_list_or_star, variable_to_ignore_list = [])", "Marks variables as used, silencing the unused-variable error.")
    f("pool", "pool(pool_name) { depth = ... }", "Defines a Ninja pool limiting how many actions run at once.")
    f("print", "print(...)", "Prints its arguments to the console during generation.")
    f("print_stack_trace", "print_stack_trace()", "Prints the current call stack during generation.")
    f("process_file_template", "process_file_template(source_list, template)", "Expands {{source_name_part}}-style placeholders for each source.")
    f("read_file", "read_file(filename, input_conversion)", "Reads a file at generation time.")
    f("rebase_path", "rebase_path(input, new_base = \"\", current_base = \".\")", "Turns paths into ones relative to another folder, or absolute; how paths are passed to scripts.")
    f("set_default_toolchain", "set_default_toolchain(toolchain_label)", "Sets the default toolchain. Only in the build config file.")
    f("set_defaults", "set_defaults(target_type_name) { ... }", "Default values for every target of a type or template.")
    f("split_list", "split_list(input, n)", "Splits a list into n nearly equal sublists.")
    f("string_join", "string_join(separator, strings)", "Joins a list of strings.")
    f("string_replace", "string_replace(str, old, new[, max])", "Replaces occurrences of a substring.")
    f("string_split", "string_split(str[, sep])", "Splits a string into a list.")
    f("template", "template(template_name) { ... }", "Defines a function that declares targets; the caller's variables are in `invoker`, its name in `target_name`.")
    f("tool", "tool(<tool type>) { ... }", "Defines one tool (cc, cxx, link, stamp, …) inside a toolchain.")
    f("toolchain", "toolchain(toolchain_name) { ... }", "Defines a set of tools and the arguments they run with.")
    f("write_file", "write_file(filename, data, output_conversion = \"\")", "Writes a file at generation time, if its contents changed.")

    t("action", "Runs a script once, producing `outputs`.")
    t("action_foreach", "Runs a script once per source, producing `outputs` per source.")
    t("bundle_data", "Declares files to copy into an Apple bundle.")
    t("copy", "Copies `sources` to `outputs`.")
    t("create_bundle", "Builds an Apple bundle.")
    t("executable", "Links a program.")
    t("generated_file", "Writes a file at generation time from `contents` or `data_keys`.")
    t("group", "A name for a set of `deps`; builds nothing itself.")
    t("loadable_module", "Links a shared library meant to be loaded at run time, not linked against.")
    t("rust_library", "Builds a Rust library.")
    t("rust_proc_macro", "Builds a Rust procedural macro.")
    t("shared_library", "Links a shared library (.so, .dylib, .dll).")
    t("source_set", "Compiles sources into objects, linked into whatever depends on it.")
    t("static_library", "Archives sources into a static library (.a).")
    docs["target"] = GNDoc(kind: .target, signature: "target(target_type, target_name) { ... }", summary: "Declares a target whose type is a string — chosen at generation time.")

    v("current_cpu", "The processor architecture of the toolchain being run.")
    v("current_os", "The operating system of the toolchain being run.")
    v("current_toolchain", "The label of the toolchain being run.")
    v("default_toolchain", "The label of the default toolchain.")
    v("gn_version", "GN's version number.")
    v("host_cpu", "The processor architecture GN runs on.")
    v("host_os", "The operating system GN runs on.")
    v("invoker", "In a template: the scope of the call, holding the caller's variables.")
    v("python_path", "The Python interpreter `exec_script` and actions use.")
    v("root_build_dir", "The output folder, where Ninja runs.")
    v("root_gen_dir", "The toolchain's folder for generated files.")
    v("root_out_dir", "The toolchain's output folder.")
    v("target_cpu", "The processor architecture being built for.")
    v("target_gen_dir", "This file's folder under `root_gen_dir`.")
    v("target_name", "The name of the target, or of the template's instance, being declared.")
    v("target_os", "The operating system being built for.")
    v("target_out_dir", "This file's folder under `root_out_dir`.")

    tv("all_dependent_configs", "Configs applied to every target that depends on this one, however indirectly.")
    tv("allow_circular_includes_from", "Targets whose headers may include this one's, despite the dependency's direction.")
    tv("arflags", "Flags for the static library archiver.")
    tv("args", "Arguments for an action's script.")
    tv("asmflags", "Flags for assembler sources.")
    tv("assert_no_deps", "Labels this target must not depend on, however indirectly.")
    tv("cflags", "Flags for C and C++ compiles.")
    tv("cflags_c", "Flags for C compiles only.")
    tv("cflags_cc", "Flags for C++ compiles only.")
    tv("cflags_objc", "Flags for Objective-C compiles only.")
    tv("cflags_objcc", "Flags for Objective-C++ compiles only.")
    tv("check_includes", "Whether `gn check` checks this target's includes.")
    tv("complete_static_lib", "Whether a static library bundles the objects of its dependencies.")
    tv("configs", "Configs applied to this target.")
    tv("contents", "What a generated_file writes.")
    tv("crate_name", "A Rust target's crate name.")
    tv("crate_root", "A Rust target's root source file.")
    tv("crate_type", "A Rust target's crate type.")
    tv("data", "Files needed at run time.")
    tv("data_deps", "Targets needed at run time, not to link.")
    tv("data_keys", "Metadata keys a generated_file collects.")
    tv("defines", "Preprocessor definitions.")
    tv("depfile", "A dependency file an action writes, Makefile style.")
    tv("deps", "Private dependencies: linked, but their headers are not this target's dependents'.")
    tv("externs", "Extra crates for a Rust target.")
    tv("framework_dirs", "Folders searched for Apple frameworks.")
    tv("frameworks", "Apple frameworks to link.")
    tv("friend", "Targets allowed to include this one's private headers.")
    tv("include_dirs", "Folders searched for headers.")
    tv("inputs", "Extra files an action or compile reads, so a change to one reruns it.")
    tv("ldflags", "Flags for the linker.")
    tv("lib_dirs", "Folders searched for libraries.")
    tv("libs", "Libraries to link.")
    tv("metadata", "A scope of lists that generated_file can collect from dependencies.")
    tv("output_dir", "Where the output goes, instead of `root_out_dir`.")
    tv("output_extension", "The output's extension, instead of the tool's default.")
    tv("output_name", "The output's name, instead of `target_name`.")
    tv("output_prefix_override", "Whether to leave out the tool's `output_prefix` (\"lib\").")
    tv("outputs", "Files an action, copy or generated_file produces.")
    tv("pool", "The Ninja pool an action runs in.")
    tv("precompiled_header", "The header to precompile.")
    tv("precompiled_source", "The source that builds the precompiled header.")
    tv("public", "The headers other targets may include; the rest are private.")
    tv("public_configs", "Configs applied to this target and to those that depend on it directly.")
    tv("public_deps", "Dependencies whose headers and public configs pass on to this target's dependents.")
    tv("response_file_contents", "What an action writes into a response file, `{{response_file_name}}` in its args.")
    tv("rustflags", "Flags for Rust compiles.")
    tv("script", "The Python script an action runs.")
    tv("sources", "The target's source files.")
    tv("swiftflags", "Flags for Swift compiles.")
    tv("testonly", "Whether only test targets may depend on this one.")
    tv("visibility", "Which labels may depend on this target.")
    tv("walk_keys", "Metadata keys that pick which dependencies a generated_file walks into.")
    tv("write_runtime_deps", "A file to write the target's run-time dependencies into.")
    return docs
}()

/// Markdown for a hover over a built-in.
public func gnDocMarkdown(_ doc: GNDoc) -> String {
    let what: String
    switch doc.kind {
    case .function: what = "function"
    case .target: what = "target type"
    case .variable: what = "built-in variable"
    case .targetVariable: what = "target variable"
    }
    return "```gn\n\(doc.signature)\n```\n*\(what)* — \(doc.summary)"
}
