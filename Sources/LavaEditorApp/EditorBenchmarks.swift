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

/// Measures real cold-start restoration of a saved per-folder session (project
/// tree + expanded folders + lazy tab strip + active document load + first frame).
public final class EditorStartupBenchFixture {
    private let session: EditorSession
    private let fontDialog = EditorFontDialog()
    private let appearance: EditorAppearance

    public var loadedTabCount: Int { session.documents.filter(\.isLoaded).count }
    public var totalTabCount: Int { session.documents.count }
    public var visibleTreeRows: Int { session.project?.rows.count ?? 0 }

    /// Prepares a realistic multi-module project directory and a saved
    /// `FolderSessionStore` snapshot on disk (outside the timed region).
    public static func prepareHeavyProject(
        in scratchRoot: URL,
        modules: Int = 20,
        filesPerModule: Int = 20,
        openTabs: Int = 60,
        expandedModules: Int = 10
    ) throws -> (projectRoot: URL, sessionsDir: URL) {
        let projectRoot = scratchRoot.appendingPathComponent("heavy-project", isDirectory: true)
        let sessionsDir = scratchRoot.appendingPathComponent("sessions", isDirectory: true)
        let fm = FileManager.default
        if fm.fileExists(atPath: projectRoot.path) {
            return (projectRoot, sessionsDir)
        }

        let activeBody = (0..<400).map { i in
            "func processRecord\(i)(_ value: Int) -> Int { return (value &* \(i + 3)) ^ \(i) }"
        }.joined(separator: "\n") + "\n"

        var openFiles: [EditorSessionSnapshot.File] = []
        var activePath: String?
        var expanded: [String] = ["Sources"]

        for m in 0..<modules {
            let modRel = "Sources/Module\(String(format: "%02d", m))"
            let modDir = projectRoot.appendingPathComponent(modRel, isDirectory: true)
            try fm.createDirectory(at: modDir, withIntermediateDirectories: true)
            if m < expandedModules { expanded.append(modRel) }
            for f in 0..<filesPerModule {
                let fileURL = modDir.appendingPathComponent("Component\(String(format: "%02d", f)).swift")
                let index = m * filesPerModule + f
                let body = index == 12
                    ? activeBody
                    : "// \(modRel)/Component\(f).swift\nstruct Component\(index) { let id = \(index) }\n"
                try Data(body.utf8).write(to: fileURL)
                if openFiles.count < openTabs {
                    let isActive = openFiles.count == 12
                    let pos = isActive
                        ? EditorSessionSnapshot.Position(scrollX: 0, scrollY: 420, anchor: 2048, focus: 2048)
                        : EditorSessionSnapshot.Position()
                    let state: EditorTabState = openFiles.count < 5 ? .pinned : .open
                    openFiles.append(.init(path: fileURL.path, position: pos, tabState: state))
                    if isActive { activePath = fileURL.path }
                }
            }
        }

        let snapshot = EditorSessionSnapshot(
            files: openFiles,
            activePath: activePath,
            projectRoot: projectRoot.path,
            expandedFolders: expanded,
            showsSidebar: true,
            sidebarFraction: 0.24,
            sidebarView: SidebarView.explorer.rawValue
        )
        try FolderSessionStore.save(snapshot, for: projectRoot, in: sessionsDir)
        return (projectRoot, sessionsDir)
    }

    public init?(editor: Editor, projectRoot: URL, sessionsDir: URL) {
        guard let saved = FolderSessionStore.load(for: projectRoot, in: sessionsDir) else { return nil }
        let session = EditorSession(editor: editor)
        session.skipEmptyImplicitCheckpoint = true
        session.applySession(saved, revealActive: false)
        self.session = session
        self.appearance = EditorAppearance(theme: Theme.current, scale: 1.0)
    }

    deinit {
        session.detachProject()
    }

    public func rootView() -> AnyView {
        AnyView(
            EditorWorkspaceWindow(session: session, appearance: appearance, fontDialog: fontDialog)
                .theme(appearance.theme)
        )
    }
}
