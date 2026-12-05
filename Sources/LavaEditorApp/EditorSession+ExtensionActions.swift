import Foundation
import LavaModelRuntime
import LavaUI

private final class ActionSessionRef: @unchecked Sendable {
    weak var session: EditorSession?
    init(_ session: EditorSession) { self.session = session }
}

/// What a WASM extension's model asks of the editor (`open_file`,
/// `show_notice`). The model checked the path against its workspace on its
/// own machine — the host, for a remote workspace — so a path here is one
/// this window's files reach.
extension EditorSession {
    /// Handed to each WASM view, which calls it from any thread with its
    /// extension's id.
    var extensionActionHandler: @Sendable (String, ModelEditorAction) -> Void {
        let owner = ActionSessionRef(self)
        return { extensionID, action in
            MainQueue.async { owner.session?.perform(action, from: extensionID) }
        }
    }

    func perform(_ action: ModelEditorAction, from extensionID: String) {
        let origin = extensionID + "/model"
        switch action {
        case .openFile(let path, let line, let column):
            let url = URL(fileURLWithPath: path).standardizedFileURL
            open([url], mode: .normal) {
                guard active.isLoaded, active.url?.standardizedFileURL == url else {
                    extensionLog.sink.failure("Could not open \(path)", from: origin)
                    return
                }
                if line > 0 { moveCaret(toLine: line, column: max(column, 1)) }
                extensionLog.sink.info("Opened \(path)" + (line > 0 ? ":\(line)" + (column > 0 ? ":\(column)" : "") : ""),
                                       from: origin)
            }
        case .notice(let text):
            notice = text
            extensionLog.sink.info("Notice: \(text)", from: origin)
        case .configureServer(let server, let overlay):
            configureServer(server, overlay: overlay, from: extensionID)
        case .setSetting(let key, let value, let user):
            setExtensionSetting(key, value: value, inUserFile: user, from: extensionID)
        case .prompt:
            // Answered by `ExtensionSettingsRelay`, which knows which
            // instance asked; one that reaches here has no way back.
            extensionLog.sink.failure("Asked the user something on a channel the editor cannot answer.", from: origin)
        }
    }
}
