import Foundation
import LavaProjectCore
import LavaUI

/// Headless fixture for `LavaBench` to drive the real `LavaEditor` view tree
/// (`EditorWorkspaceWindow`) without touching user settings or disk sessions.
public final class EditorBenchFixture {
    private let session: EditorSession
    private let fontDialog = EditorFontDialog()
    private let appearance: EditorAppearance

    public init(
        editor: Editor,
        tabCount: Int,
        activeText: String,
        fileExtension: String = "swift",
        sidePreviewMarkdown: Bool = false,
        diffOldText: String? = nil
    ) {
        let session = EditorSession(editor: editor)
        session.skipEmptyImplicitCheckpoint = true
        session.showsSidebar = false

        var docs: [EditorDocument] = []
        let count = max(1, tabCount)
        for i in 0..<count {
            let ext = i == 0 ? fileExtension : "swift"
            let url = URL(fileURLWithPath: "/bench/File\(i).\(ext)")
            let text = i == 0 ? activeText : "// File \(i)\nlet x = \(i)\n"
            docs.append(EditorDocument(id: i + 1, url: url, text: text, tabState: i < 3 ? .pinned : .open, isLoaded: true))
        }
        session.documents = docs
        session.activeIndex = 0

        if sidePreviewMarkdown {
            session.openPreviewToSide(of: 0, using: .markdown)
        }
        if let old = diffOldText {
            let doc = session.active
            session.openDiffTab(
                DiffModel(
                    old: old,
                    new: doc.text,
                    oldTitle: "HEAD · File0.\(fileExtension)",
                    newTitle: "Working tree · File0.\(fileExtension)",
                    tabTitle: "File0.\(fileExtension) (Working Tree)",
                    highlighter: doc.language.highlighter,
                    documentID: doc.id,
                    isEditable: true,
                    url: doc.url
                ),
                mode: .normal
            )
        }

        self.session = session
        self.appearance = EditorAppearance(theme: Theme.current, scale: 1.0)
    }

    public func appendToActive(_ suffix: String) {
        session.documents[session.activeIndex].text += suffix
        session.revision += 1
    }

    public func rootView() -> AnyView {
        AnyView(
            EditorWorkspaceWindow(session: session, appearance: appearance, fontDialog: fontDialog)
                .theme(appearance.theme)
        )
    }
}
