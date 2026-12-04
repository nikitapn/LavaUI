import Foundation
import LavaExtensionProtocol

/// `"kind": "command"`: a model-served extension command not tied to a
/// selection or preview. It receives the tab in front (`Context`) and returns
/// edits, diagnostics, and a notice (`Outcome`) to apply on the main thread.
enum CommandExtension {
    /// What the command asked for.
    struct Outcome {
        /// The whole document after its edits, with the snapshot it was
        /// computed against.
        var edited: (documentID: Int, revision: Int, text: String)?
        var opens: [(path: String, line: Int)] = []
        var message: String?
        /// Problems by file, as published — the last report for a path wins.
        var diagnostics: [(path: String, diagnostics: [Diagnostic])] = []
    }

    /// The tab in front, as the command will see it.
    struct Context {
        var documentID: Int
        var revision: Int
        var path: String
        var language: String
        var projectRoot: String
        /// Nil for a tab with nothing to act on, or one over the limit.
        var text: String?
        var selection: Range<Int>
        var caret: Int
    }
}
