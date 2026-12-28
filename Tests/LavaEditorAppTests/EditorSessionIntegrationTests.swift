import Foundation
import LavaDiffCore
import LavaGitCore
import LavaText
@testable import LavaProjectCore
@testable import LavaUI
import XCTest
@testable import LavaEditorApp

final class EditorSessionIntegrationTests: XCTestCase {
    private var scratchRoot: URL!
    private var savedXDGConfig: String?
    private var savedXDGData: String?
    private var savedXDGState: String?

    override func setUpWithError() throws {
        try super.setUpWithError()
        scratchRoot = FileManager.default.temporaryDirectory
            .appendingPathComponent("lava-editor-integration-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: scratchRoot, withIntermediateDirectories: true)

        savedXDGConfig = ProcessInfo.processInfo.environment["XDG_CONFIG_HOME"]
        savedXDGData = ProcessInfo.processInfo.environment["XDG_DATA_HOME"]
        let configDir = scratchRoot.appendingPathComponent("config", isDirectory: true)
        let dataDir = scratchRoot.appendingPathComponent("data", isDirectory: true)
        setenv("XDG_CONFIG_HOME", configDir.path, 1)
        setenv("XDG_DATA_HOME", dataDir.path, 1)
        savedXDGState = ProcessInfo.processInfo.environment["XDG_STATE_HOME"]
        setenv("XDG_STATE_HOME", scratchRoot.appendingPathComponent("state", isDirectory: true).path, 1)
        AppSettings.configure(appName: "LavaEditorTest-\(UUID().uuidString)")
        SessionPersistence.shared.adoptImplicit()
    }

    override func tearDownWithError() throws {
        SessionPersistence.shared.adoptImplicit()
        if let savedXDGConfig { setenv("XDG_CONFIG_HOME", savedXDGConfig, 1) } else { unsetenv("XDG_CONFIG_HOME") }
        if let savedXDGData { setenv("XDG_DATA_HOME", savedXDGData, 1) } else { unsetenv("XDG_DATA_HOME") }
        if let savedXDGState { setenv("XDG_STATE_HOME", savedXDGState, 1) } else { unsetenv("XDG_STATE_HOME") }
        try? FileManager.default.removeItem(at: scratchRoot)
        try super.tearDownWithError()
    }

    /// In /tmp: a socket's path has at most 104 characters on macOS, and the
    /// temporary folder there takes most of them.
    private func tmuxSocket() -> String {
        let path = "/tmp/lava-\(UUID().uuidString.prefix(8)).tmux"
        addTeardownBlock { unlink(path) }
        return path
    }

    private func writeFile(_ url: URL, _ content: String) throws {
        try FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
        try Data(content.utf8).write(to: url)
    }

    @discardableResult
    private func runGit(_ args: [String], in dir: URL) throws -> String {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/usr/bin/git")
        process.arguments = args
        process.currentDirectoryURL = dir
        let out = Pipe()
        process.standardOutput = out
        process.standardError = out
        try process.run()
        process.waitUntilExit()
        let text = String(data: out.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
        if process.terminationStatus != 0 {
            XCTFail("git \(args.joined(separator: " ")) failed (\(process.terminationStatus)): \(text)")
        }
        return text
    }

    private func waitUntil(timeout: TimeInterval = 2.0, _ condition: () -> Bool) -> Bool {
        let deadline = Date().addingTimeInterval(timeout)
        while Date() < deadline {
            MainQueue.drain()
            if condition() { return true }
            Thread.sleep(forTimeInterval: 0.01)
        }
        MainQueue.drain()
        return condition()
    }

    func testProjectedOrgHeadingKeepsItsGlyphWhenTheDocumentFontChanges() throws {
        try writeFile(AppSettings.directoryURL.appendingPathComponent("editor.json"),
                      #"{"editor":{"fontFamily":"JetBrainsMono Nerd Font"}}"#)
        let editor = try XCTUnwrap(Editor.openClient(width: 400, height: 250))
        _ = try XCTUnwrap(FontStore.bootstrap(assetsRoot: LavaResources.root, into: editor))
        let session = EditorSession(editor: editor)
        let base = try XCTUnwrap(session.documentBoldFont)
        let primary = try XCTUnwrap(UIFont(path: base.path, pixelSize: base.pixelSize, faceIndex: base.faceIndex))
        let bullet = "✸"
        guard primary.shape(bullet).first?.glyphId == 0 else {
            throw XCTSkip("The configured document face already covers the Org bullet")
        }

        let heading = "*** TODO Choose a fallback"
        let (spans, _) = OrgLexer().highlight(heading, state: .normal)
        let replacements = session.orgProjection.replacements(
            forLine: 0, text: heading, spans: spans, isCaretLine: false
        )
        let projected = RowProjection(source: heading, replacements: replacements)
        XCTAssertTrue(projected.displayText.hasPrefix("  \(bullet) TODO"))

        // Do both before the original document fonts have drawn a symbol.
        let tabSize = UIFont.tabColumns == 2 ? 4 : 2
        let tabFont = try XCTUnwrap(session.documentFont(tabSize: tabSize))
        session.zoom(by: 1)
        let zoomedBold = try XCTUnwrap(session.documentBoldFont)
        XCTAssertGreaterThan(zoomedBold.pixelSize, base.pixelSize)
        for font in [tabFont, zoomedBold] {
            let glyph = try XCTUnwrap(font.shape(projected.displayText).first { $0.cluster == 2 })
            XCTAssertNotEqual(glyph.glyphId, 0, "the projected bullet needs a glyph")
            XCTAssertNotEqual(glyph.fontId, font.engineId, "the glyph comes from a fallback")
            XCTAssertNotEqual(glyph.fontId, 0, "the fallback must be registered for drawing")
        }
    }

    // MARK: - Per-folder session persistence

    func testAgentTabReattachesToLivePaneAfterEditorCloses() throws {
        guard let local = DetachedAgents.local else { throw XCTSkip("tmux is not installed") }
        let socket = tmuxSocket()
        let backend = DetachedAgents(executable: local.executable, socket: ["-S", socket])
        let folder = scratchRoot.appendingPathComponent("project #1", isDirectory: true)
        let first = folder.appendingPathComponent("first.txt")
        let last = folder.appendingPathComponent("last.txt")
        let output = folder.appendingPathComponent("agent-output")
        try writeFile(first, "first")
        try writeFile(last, "last")
        let script = """
            printf 'ready\n'
            n=0
            while IFS= read -r line; do
                n=$((n+1))
                printf '%s:%s\n' "$n" "$line" >> agent-output
            done
            """
        var editor: EditorSession? = EditorSession(detachedAgents: backend)
        editor?.openFolder(folder)
        editor?.open([first])
        editor?.launchAgentTerminal(kind: .codex, name: "Test agent", directory: folder,
                                    command: "/bin/sh -c " + EditorSession.shellQuoted(script))
        let initial = try XCTUnwrap(backend.sessions().first, editor?.notice ?? "pane did not start")
        defer { try? backend.stop(initial.agent) }
        editor?.open([last])
        let agentIndex = try XCTUnwrap(editor?.documents.firstIndex { $0.preview != nil })
        editor?.activate(agentIndex)
        FrameTasks.drain()
        XCTAssertTrue(waitUntil { backend.sessions().first?.isAttached == true })
        editor?.activeAgentTerminal?.session.write("before\r")
        XCTAssertTrue(waitUntil { (try? String(contentsOf: output, encoding: .utf8)) == "1:before\n" })
        editor?.checkpointSession()
        SessionPersistence.shared.flush()
        // End the viewer's PTY the way process exit would. The other editor
        // below runs in this same test process.
        editor?.activeAgentTerminal?.session.stop()
        editor = nil
        XCTAssertTrue(waitUntil { backend.sessions().first?.isAttached == false })

        let reopened = EditorSession(detachedAgents: backend)
        reopened.restoreSession()
        let restored = try XCTUnwrap(reopened.activeAgentTerminal)
        XCTAssertEqual(restored.agent, initial.agent)
        XCTAssertEqual(reopened.documents.map(\.url), [first, nil, last])
        FrameTasks.drain()
        XCTAssertTrue(waitUntil { backend.sessions().first?.isAttached == true })
        XCTAssertEqual(backend.sessions().first?.panePID, initial.panePID)
        restored.session.write("after\r")
        XCTAssertTrue(waitUntil { (try? String(contentsOf: output, encoding: .utf8)) == "1:before\n2:after\n" })

        reopened.close(reopened.activeIndex)
        XCTAssertTrue(waitUntil { backend.sessions().first?.isAttached == false })
        let detached = try XCTUnwrap(backend.sessions().first)
        reopened.openDetachedAgent(detached)
        FrameTasks.drain()
        XCTAssertTrue(waitUntil { backend.sessions().first?.isAttached == true })
        reopened.stopActiveAgent()
        XCTAssertTrue(waitUntil { backend.sessions().isEmpty && reopened.agentTerminals.isEmpty })
    }

    func testAntigravityHistoryReattachesToPaneLaunchedWithoutConversationID() throws {
        guard let local = DetachedAgents.local else { throw XCTSkip("tmux is not installed") }
        let backend = DetachedAgents(executable: local.executable,
                                     socket: ["-S", tmuxSocket()])
        let conversation = AntigravityConversation(id: UUID(), title: "Greeting", modified: "", isActive: true)
        let lock = scratchRoot.appendingPathComponent("antigravity-cli/presence")
            .appendingPathComponent(conversation.id.uuidString.lowercased() + ".lock")
        try writeFile(lock, "")
        let agent = DetachedAgent(id: UUID(), kind: .agy, conversation: nil,
                                  name: "Test agent", directory: scratchRoot)
        // Stand in for agy's TUI with a process that owns the same kind of
        // conversation lock and survives without an editor attached.
        #if os(macOS)
        // No flock command there.
        let holdLock = "/usr/bin/perl -MFcntl=:flock -e 'open(F, \"<\", shift) && flock(F, LOCK_EX) && sleep 60' "
            + EditorSession.shellQuoted(lock.path)
        #else
        let holdLock = "/usr/bin/flock --no-fork \(EditorSession.shellQuoted(lock.path)) /bin/sleep 60"
        #endif
        try backend.launch(agent, command: holdLock)
        defer { try? backend.stop(agent) }
        let pane = try XCTUnwrap(backend.sessions().first)
        XCTAssertTrue(waitUntil { AntigravityCLI.openConversations(in: pane.panePID).contains(conversation.id) })

        let reopened = EditorSession(detachedAgents: backend)
        XCTAssertTrue(reopened.agentTerminals.isEmpty)
        reopened.startAntigravity(in: scratchRoot, resuming: conversation)
        XCTAssertEqual(reopened.activeAgentTerminal?.agent, agent, reopened.agents.notice ?? "")
        FrameTasks.drain()
        XCTAssertTrue(waitUntil { backend.sessions().first?.isAttached == true })
        reopened.startAntigravity(in: scratchRoot, resuming: conversation)
        XCTAssertEqual(reopened.agentTerminals.count, 1)
        XCTAssertEqual(backend.sessions().map(\.panePID), [pane.panePID])
        reopened.close(reopened.activeIndex)
    }

    func testPerFolderSessionPersistsAndRestoresAcrossFolderSwitches() throws {
        let folderA = scratchRoot.appendingPathComponent("projectA", isDirectory: true)
        let folderB = scratchRoot.appendingPathComponent("projectB", isDirectory: true)
        let a1 = folderA.appendingPathComponent("a1.swift")
        let a2 = folderA.appendingPathComponent("a2.swift")
        let aNested = folderA.appendingPathComponent("sub/nested.swift")
        let b1 = folderB.appendingPathComponent("b1.md")

        try writeFile(a1, "let a = 1\n")
        try writeFile(a2, "let a = 2\n")
        try writeFile(aNested, "let nested = true\n")
        try writeFile(b1, "# Project B\n")

        let session = EditorSession()
        session.openFolder(folderA)
        session.open([a1, a2])
        session.toggleTabPin(0) // pin a1
        session.sidebarView = .sourceControl
        session.sidebarFraction = 0.31
        session.project?.reveal(aNested)
        session.activate(1) // a2 active
        session.checkpointSession()

        // Switch to folder B: A's session is flushed, B starts clean.
        session.openFolder(folderB)
        XCTAssertEqual(session.project?.tree.root.standardizedFileURL, folderB.standardizedFileURL)
        XCTAssertEqual(session.documents.compactMap(\.url), [])
        session.open([b1])
        session.checkpointSession()

        // Switch back to folder A: tabs, pin state, active tab, sidebar view & fraction, expanded folders restore.
        session.openFolder(folderA)
        XCTAssertEqual(session.project?.tree.root.standardizedFileURL, folderA.standardizedFileURL)
        XCTAssertEqual(session.documents.compactMap { $0.url?.standardizedFileURL },
                       [a1.standardizedFileURL, a2.standardizedFileURL])
        XCTAssertEqual(session.documents.map(\.tabState), [.pinned, .open])
        XCTAssertEqual(session.active.url?.standardizedFileURL, a2.standardizedFileURL)
        XCTAssertEqual(session.sidebarView, .sourceControl)
        XCTAssertEqual(session.sidebarFraction, 0.31, accuracy: 0.001)
        XCTAssertTrue(session.project?.tree.expanded.contains("sub") == true)

        // Switch back to folder B: b1 restores.
        session.openFolder(folderB)
        XCTAssertEqual(session.documents.compactMap { $0.url?.standardizedFileURL }, [b1.standardizedFileURL])
    }

    func testUnsavedChangesPromptBeforeSwitchingFolders() throws {
        let folderA = scratchRoot.appendingPathComponent("dirtyA", isDirectory: true)
        let folderB = scratchRoot.appendingPathComponent("cleanB", isDirectory: true)
        let a1 = folderA.appendingPathComponent("a1.swift")
        try writeFile(a1, "original\n")
        try FileManager.default.createDirectory(at: folderB, withIntermediateDirectories: true)

        let session = EditorSession()
        session.openFolder(folderA)
        session.open([a1])
        session.documents[session.activeIndex].text = "edited\n"
        session.documents[session.activeIndex].isModified = true

        session.openFolder(folderB)
        XCTAssertNotNil(session.pendingWorkspace)
        XCTAssertEqual(session.project?.tree.root.standardizedFileURL, folderA.standardizedFileURL)

        session.resolveWorkspaceOpening(save: true)
        XCTAssertNil(session.pendingWorkspace)
        XCTAssertEqual(session.project?.tree.root.standardizedFileURL, folderB.standardizedFileURL)
        XCTAssertEqual(try String(contentsOf: a1, encoding: .utf8), "edited\n")
    }

    // MARK: - Stale diff after external agent edit

    func testExternalEditReloadsBeforeDiffCompareChangeAndCompareWithHEAD() throws {
        let repo = scratchRoot.appendingPathComponent("gitrepo", isDirectory: true)
        try FileManager.default.createDirectory(at: repo, withIntermediateDirectories: true)
        let file = repo.appendingPathComponent("Sample.swift")
        try writeFile(file, "import Foundation\nlet value = 1\n")

        try runGit(["init"], in: repo)
        try runGit(["config", "user.email", "test@example.com"], in: repo)
        try runGit(["config", "user.name", "Test"], in: repo)
        try runGit(["add", "."], in: repo)
        try runGit(["commit", "-m", "initial"], in: repo)

        let session = EditorSession()
        session.openFolder(repo)
        XCTAssertTrue(waitUntil { session.project?.repository != nil }, "repository should be adopted")
        session.open([file])
        XCTAssertEqual(session.active.text, "import Foundation\nlet value = 1\n")
        XCTAssertFalse(session.active.isModified)

        // Simulate an external agent modifying the file on disk while it is already open in a tab.
        let agentEdit1 = "import Foundation\nlet value = 42\n"
        try writeFile(file, agentEdit1)

        // compareWithHEAD opens a separate (HEAD) diff tab and reloads the unmodified file from disk.
        let fileTabIndex = session.activeIndex
        session.compareWithHEAD()
        let diff1 = try XCTUnwrap(session.visibleDiff)
        XCTAssertFalse(diff1.diff.isEmpty)
        XCTAssertEqual(diff1.newText, agentEdit1)
        XCTAssertEqual(session.active.name, "Sample.swift (HEAD)")
        XCTAssertEqual(session.active.iconName, "Sample.swift")
        XCTAssertEqual(session.documents[fileTabIndex].text, agentEdit1)

        // Switching back to the normal tab leaves the diff tab open without hijacking the view.
        session.activate(fileTabIndex)
        XCTAssertNil(session.visibleDiff)
        XCTAssertEqual(session.active.name, "Sample.swift")
        session.activate(session.documents.count - 1)
        XCTAssertNotNil(session.visibleDiff)
        session.closeDiff()
        XCTAssertNil(session.visibleDiff)
        XCTAssertEqual(session.active.name, "Sample.swift")

        // Second external edit on disk, opened via Source Control compareChange.
        let agentEdit2 = "import Foundation\nlet value = 99\nlet extra = true\n"
        try writeFile(file, agentEdit2)
        let workingItem = SourceControlList.Item(path: "Sample.swift", group: .changes, change: .modified, isUntracked: false)
        session.compareChange(workingItem)
        let diff2 = try XCTUnwrap(session.visibleDiff)
        XCTAssertFalse(diff2.diff.isEmpty)
        XCTAssertEqual(diff2.newText, agentEdit2)
        XCTAssertEqual(session.active.name, "Sample.swift (Working Tree)")
        XCTAssertEqual(session.active.tabState, .preview)
        XCTAssertTrue(diff2.isEditable)
        XCTAssertEqual(session.documents[fileTabIndex].text, agentEdit2)

        // Staged change opens as a read-only (Index) diff tab.
        let stagedItem = SourceControlList.Item(path: "Sample.swift", group: .staged, change: .modified, isUntracked: false)
        session.compareChange(stagedItem)
        let stagedDiff = try XCTUnwrap(session.visibleDiff)
        XCTAssertEqual(session.active.name, "Sample.swift (Index)")
        XCTAssertFalse(stagedDiff.isEditable)
        session.closeDiff()

        // If the user has unsaved edits in the tab, external disk bytes must NOT overwrite them.
        session.activate(fileTabIndex)
        let unsaved = "import Foundation\nlet value = 12345\n"
        session.documents[session.activeIndex].text = unsaved
        session.documents[session.activeIndex].isModified = true
        try writeFile(file, "import Foundation\nlet value = 0\n")
        session.compareWithHEAD()
        XCTAssertEqual(session.visibleDiff?.newText, unsaved)
        XCTAssertEqual(session.documents[fileTabIndex].text, unsaved)
    }

    // MARK: - Side preview follows active previewable file

    func testSidePreviewFollowsActivePreviewableFile() throws {
        let dir = scratchRoot.appendingPathComponent("preview", isDirectory: true)
        let doc1 = dir.appendingPathComponent("one.md")
        let code = dir.appendingPathComponent("code.swift")
        let doc2 = dir.appendingPathComponent("two.md")
        try writeFile(doc1, "# One\n")
        try writeFile(code, "let x = 1\n")
        try writeFile(doc2, "# Two\n")

        let session = EditorSession()
        session.open([doc1, code, doc2])
        session.activate(0)
        let id1 = session.documents[0].id
        let id2 = session.documents[2].id

        session.openPreviewToSide(of: 0, using: .markdown)
        XCTAssertEqual(session.sidePreview?.sourceID, id1)

        // Navigating to a non-previewable file keeps the current side preview.
        session.activate(1)
        XCTAssertEqual(session.sidePreview?.sourceID, id1)

        // Navigating to another previewable file switches the side preview to it.
        session.activate(2)
        XCTAssertEqual(session.sidePreview?.sourceID, id2)

        // Switching back follows back to doc1.
        session.activate(0)
        XCTAssertEqual(session.sidePreview?.sourceID, id1)
    }

    // MARK: - Pinned tab reordering

    func testPinnedTabReorderingStaysWithinPinnedRegion() throws {
        let dir = scratchRoot.appendingPathComponent("tabs", isDirectory: true)
        let urls = try (1...4).map { i -> URL in
            let url = dir.appendingPathComponent("f\(i).swift")
            try writeFile(url, "// \(i)\n")
            return url
        }

        let session = EditorSession()
        session.open(urls)
        let ids = session.documents.map(\.id)
        session.toggleTabPin(0) // pin f1
        session.toggleTabPin(1) // pin f2
        XCTAssertEqual(session.documents.map(\.id), [ids[0], ids[1], ids[2], ids[3]])
        XCTAssertEqual(session.documents.map(\.tabState), [.pinned, .pinned, .open, .open])

        // Reorder pinned f1 after pinned f2.
        session.reorderTab(id: ids[0], to: 1)
        XCTAssertEqual(session.documents.map(\.id), [ids[1], ids[0], ids[2], ids[3]])

        // Dragging pinned f2 past unpinned tabs clamps to end of pinned group.
        session.reorderTab(id: ids[1], to: 3)
        XCTAssertEqual(session.documents.map(\.id), [ids[0], ids[1], ids[2], ids[3]])

        // Dragging unpinned f4 into pinned region clamps to first unpinned slot.
        session.reorderTab(id: ids[3], to: 0)
        XCTAssertEqual(session.documents.map(\.id), [ids[0], ids[1], ids[3], ids[2]])
    }

    // MARK: - Markdown link navigation

    func testMarkdownLinkOpensRelativeFileInSession() throws {
        let dir = scratchRoot.appendingPathComponent("links", isDirectory: true)
        let md = dir.appendingPathComponent("docs/guide.md")
        let target = dir.appendingPathComponent("src/main.swift")
        try writeFile(md, "See [main](../src/main.swift)\n")
        try writeFile(target, "print(\"hi\")\n")

        let session = EditorSession()
        session.openFolder(dir)
        session.open([md])
        session.openMarkdownLink("../src/main.swift")

        XCTAssertEqual(session.active.url?.standardizedFileURL, target.standardizedFileURL)
        XCTAssertEqual(session.active.text, "print(\"hi\")\n")
    }

    func testChangedLineFillsFollowTheThemeAndKeepTheBarsWhenDisabled() throws {
        let dir = scratchRoot.appendingPathComponent("change-marks", isDirectory: true)
        let file = dir.appendingPathComponent("main.swift")
        let original = "let original = true\n"
        try writeFile(file, original)
        try runGit(["init", "-q"], in: dir)
        try runGit(["add", "main.swift"], in: dir)
        try runGit(["-c", "user.name=Test", "-c", "user.email=test@example.org",
                    "commit", "-qm", "Initial line"], in: dir)
        try writeFile(file, original + "let added = true\n")

        let session = EditorSession()
        session.openFolder(dir)
        session.open([file])
        XCTAssertTrue(waitUntil { session.gitBaselines[session.active.id] != nil })

        let dark = try XCTUnwrap(session.changeMarks(EditorAppearance(theme: .dark)).first)
        let light = EditorAppearance(theme: .light)
        let before = session.changeMarks(light)
        let fill = try XCTUnwrap(before.first?.fill)
        XCTAssertGreaterThan(fill.luminance, 0.80)
        XCTAssertNotEqual(fill, dark.fill)

        session.highlightsChangedLines = false
        let after = session.changeMarks(light)
        XCTAssertEqual(after, before.map { EditorLineMark(lines: $0.lines, bar: $0.bar) })
        XCTAssertNotNil(after.first?.bar)
    }

    // MARK: - Which-key popup

    func testWhichKeyAppearsAfterDelayDrillsDownImmediatelyAndClears() {
        let session = EditorSession()

        // Catalog sanity for key prefixes and count-stripped operators.
        XCTAssertEqual(WhichKeyCatalog.page(for: "C-x", includeNotes: true)?.prefix, "C-x-")
        XCTAssertEqual(WhichKeyCatalog.page(for: "2d", includeNotes: true)?.prefix, "d-")
        XCTAssertEqual(WhichKeyCatalog.page(for: "di", includeNotes: true)?.prefix, "di-")
        XCTAssertNil(WhichKeyCatalog.page(for: " r", includeNotes: false))
        XCTAssertEqual(WhichKeyCatalog.page(for: " ", includeNotes: false)?.entries.last,
                       WhichKeyEntry("t", "+toggle", isPrefix: true))
        XCTAssertTrue(WhichKeyCatalog.page(for: " ", includeNotes: false)?.entries.contains(
            WhichKeyEntry("b", "+buffer", isPrefix: true)
        ) == true)
        let bufferCommands = [
            ("B", "view.switch-buffer"), ("[", "view.previous-buffer"), ("]", "view.next-buffer"),
            ("k", "file.close"), ("K", "file.kill-all-buffers"), ("O", "file.kill-other-buffers"),
            ("r", "file.revert"), ("N", "file.new"), ("s", "file.save"), ("S", "file.save-all"),
        ]
        XCTAssertEqual(WhichKeyCatalog.page(for: " b", includeNotes: false)?.entries.map(\.key), bufferCommands.map { $0.0 })
        let toggles = WhichKeyCatalog.page(for: " t", includeNotes: false)
        XCTAssertEqual(toggles?.prefix, "SPC t-")
        XCTAssertEqual(toggles?.entries.map(\.key), ["b", "d", "e", "l", "t", "T", "w"])
        let commands = WhichKeyCatalog.leaderCommands(includeNotes: false)
        for (key, command) in bufferCommands {
            XCTAssertEqual(commands[" b" + key], command)
        }
        XCTAssertEqual(WhichKeyCatalog.page(for: " h", includeNotes: false)?.entries, [.init("r", "+reload", isPrefix: true)])
        XCTAssertEqual(WhichKeyCatalog.page(for: " hr", includeNotes: false)?.entries, [.init("r", "Reload window")])
        XCTAssertEqual(commands[" hrr"], "app.reload-window")
        XCTAssertEqual(commands[" tt"], "view.sidebar")
        XCTAssertEqual(commands[" tT"], "view.tabs")
        XCTAssertEqual(commands[" tw"], "view.wrap")
        XCTAssertEqual(commands[" tl"], "view.line-numbers")
        XCTAssertEqual(commands[" tb"], "view.inline-blame")
        XCTAssertEqual(commands[" td"], "view.change-fills")
        XCTAssertEqual(commands[" te"], "view.eldoc")
        XCTAssertNil(commands[" rf"])

        // Pressing SPC schedules the popup after the delay (not visible immediately).
        session.updateWhichKey(pending: " ")
        XCTAssertNil(session.whichKey)
        XCTAssertTrue(waitUntil(timeout: 1.5) { session.whichKey?.prefix == "SPC-" })

        // Drilling into a sub-prefix while visible updates immediately without a second delay.
        session.updateWhichKey(pending: " r")
        XCTAssertEqual(session.whichKey?.prefix, "SPC r-")
        XCTAssertTrue(session.whichKey?.entries.contains(where: { $0.key == "f" }) == true)

        // Completing or cancelling clears immediately.
        session.updateWhichKey(pending: "")
        XCTAssertNil(session.whichKey)
    }

    func testBufferPickerAndCyclingWorkWithTabBarHidden() throws {
        let first = scratchRoot.appendingPathComponent("client/README.md")
        let last = scratchRoot.appendingPathComponent("server/README.md")
        try writeFile(first, "client")
        try writeFile(last, "server")
        let session = EditorSession()
        session.open([first, last])
        session.showsTabs = false
        session.activate(0)

        session.cycleBuffers(forward: false)
        XCTAssertEqual(session.active.url, last)
        session.cycleBuffers(forward: true)
        XCTAssertEqual(session.active.url, first)

        session.openBufferPicker()
        let picker = try XCTUnwrap(session.commandPalette)
        XCTAssertEqual(picker.matches.map(\.title), ["README.md", "README.md"])
        picker.query = "server"
        XCTAssertEqual(picker.matches.count, 1)
        session.runCommand(try XCTUnwrap(picker.matches.first))
        XCTAssertNil(session.commandPalette)
        XCTAssertEqual(session.active.url, last)
        XCTAssertEqual(session.documents.compactMap(\.url), [first, last])
        XCTAssertFalse(session.showsTabs)
    }

    func testAltSpaceLeaderRunsMenuCommandsWhileTerminalOwnsFocus() throws {
        let session = EditorSession()
        var commands: [String] = []
        session.commandMenu = {
            MenuBar {
                Menu("View") {
                    MenuItem("Switch Buffer", id: "view.switch-buffer") { commands.append("switch") }
                    MenuItem("Previous Buffer", id: "view.previous-buffer") { commands.append("previous") }
                }
                Menu("File") {
                    MenuItem("Find File", id: "file.find-file") { commands.append("find") }
                }
            }
        }
        let scope = WindowScope(label: "alternate leader")
        WindowScope.withCurrent(scope) {
            let terminal = NodeID.generate()
            FocusManager.focus(terminal, keysBeforeShortcuts: true, onKey: { _ in true }, onChar: { _ in true })
            func key(_ code: Int32, _ modifiers: Int32 = 0, action: Float = 1) -> Bool {
                session.handleAlternateLeader(InputEvent(kind: .key, x: action, y: Float(modifiers), button: code))
            }

            XCTAssertFalse(key(KeyCode.space), "Plain Space belongs to the terminal")
            XCTAssertTrue(key(KeyCode.space, KeyMods.alt))
            XCTAssertFalse(key(KeyCode.leftAlt, action: 0))
            XCTAssertTrue(key(KeyCode.b))
            XCTAssertFalse(key(KeyCode.leftShift, KeyMods.shift))
            XCTAssertTrue(key(KeyCode.b, KeyMods.shift))
            XCTAssertEqual(commands, ["switch"])
            XCTAssertTrue(FocusManager.isFocused(terminal))

            XCTAssertTrue(key(KeyCode.space, KeyMods.alt))
            XCTAssertTrue(key(KeyCode.b))
            XCTAssertTrue(key(KeyCode.leftBracket))
            XCTAssertTrue(key(KeyCode.space, KeyMods.alt))
            XCTAssertTrue(key(KeyCode.f))
            XCTAssertTrue(key(KeyCode.f))
            XCTAssertEqual(commands, ["switch", "previous", "find"])

            XCTAssertTrue(key(KeyCode.space, KeyMods.alt))
            XCTAssertTrue(key(KeyCode.escape))
            XCTAssertFalse(key(KeyCode.b))
            XCTAssertTrue(key(KeyCode.space, KeyMods.alt))
            session.dismissWhichKey()
            XCTAssertFalse(key(KeyCode.b))
            XCTAssertNil(session.whichKey)
        }
    }

    func testClosingTheLastVisibleTabClampsTheStripInTheSameLayout() throws {
        let session = EditorSession()
        for _ in 0..<5 { session.newDocument() }
        let host = LayoutHost()
        let appearance = EditorAppearance(theme: .light)
        func layout() {
            host.setRoot(EditorTabs(session: session, appearance: appearance, showsWindowControls: false))
            _ = host.calculateLayout(width: 600, height: 54)
        }
        func findScroll(_ node: any AnyViewNode) -> ScrollNode? {
            if let scroll = node as? ScrollNode { return scroll }
            return node.childNodes.lazy.compactMap(findScroll).first
        }

        session.tabScroll.scroll(to: .greatestFiniteMagnitude)
        layout()
        let scroll = try XCTUnwrap(host.rootNode.flatMap(findScroll))
        let previousEnd = scroll.maxOffset
        let previousRequest = scroll.revealRequest?.serial

        session.close(session.activeIndex)
        layout()

        XCTAssertGreaterThan(scroll.maxOffset, 0, "the remaining tabs still overflow")
        XCTAssertLessThan(scroll.maxOffset, previousEnd)
        XCTAssertEqual(session.tabScroll.offset, scroll.maxOffset, accuracy: 0.5)
        XCTAssertNotEqual(scroll.revealRequest?.serial, previousRequest)
        XCTAssertEqual(scroll.revealRequest?.immediate, true)
    }

    func testKillBuffersIncludesPinsAndPromptsBeforeClosingModifiedBuffers() throws {
        let pinned = scratchRoot.appendingPathComponent("pinned.txt")
        let kept = scratchRoot.appendingPathComponent("kept.txt")
        try writeFile(pinned, "before")
        try writeFile(kept, "keep")
        let session = EditorSession()
        session.open([pinned, kept])
        let pinnedIndex = try XCTUnwrap(session.documents.firstIndex { $0.url == pinned })
        session.loadIfNeeded(pinnedIndex)
        session.documents[pinnedIndex].text = "after"
        session.documents[pinnedIndex].isModified = true
        session.toggleTabPin(pinnedIndex)

        session.requestCloseTabs(.others, from: session.activeIndex, includingPinned: true)
        XCTAssertEqual(session.closingDocument?.url, pinned)
        XCTAssertEqual(session.documents.compactMap(\.url), [pinned, kept])
        session.resolvePendingClose(save: true)
        XCTAssertEqual(try String(contentsOf: pinned, encoding: .utf8), "after")
        XCTAssertEqual(session.documents.map(\.url), [kept])
        XCTAssertEqual(session.active.url, kept)

        session.toggleTabPin(session.activeIndex)
        session.requestCloseTabs(.all, from: session.activeIndex, includingPinned: true)
        XCTAssertEqual(session.documents.count, 1)
        XCTAssertNil(session.active.url)
        XCTAssertEqual(session.active.text, "")
    }

    // MARK: - Language servers follow the window

    /// A stand-in server: a `sleep` with a duration nothing else uses, so
    /// whether its process still runs can be asked of `pgrep`. It never
    /// answers `initialize`, which the editor does not need to start it,
    /// key it by name and root, and stop it.
    private func writeServerSettings(seconds: String) throws {
        let settings = """
            {"lsp": {"servers": {
              "sourcekit-lsp": {"enabled": false},
              "clangd": {"enabled": false},
              "stand-in": {"command": ["/bin/sleep", "\(seconds)"], "languages": ["swift"],
                           "rootMarkers": ["Package.swift"]}
            }}}
            """
        try writeFile(AppSettings.directoryURL.appendingPathComponent("editor.json"), settings)
    }

    private func standInRuns(_ seconds: String) -> Bool {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/usr/bin/pgrep")
        process.arguments = ["-f", "^/bin/sleep \(seconds)$"]
        process.standardOutput = FileHandle.nullDevice
        try? process.run()
        process.waitUntilExit()
        return process.terminationStatus == 0
    }

    private func uniqueSeconds() -> String { "4\(Int.random(in: 100_000...999_999)).5" }

    func testSwitchingFoldersStopsTheOldFoldersServersAndKeepsNestedPackages() throws {
        let seconds = uniqueSeconds()
        try writeServerSettings(seconds: seconds)
        let first = scratchRoot.appendingPathComponent("first", isDirectory: true)
        let second = scratchRoot.appendingPathComponent("second", isDirectory: true)
        let nested = second.appendingPathComponent("Examples/Nested", isDirectory: true)
        for folder in [first, second, nested] {
            try writeFile(folder.appendingPathComponent("Package.swift"), "// swift-tools-version: 6.0\n")
            try writeFile(folder.appendingPathComponent("main.swift"), "print(1)\n")
        }
        let session = EditorSession()
        defer { session.languageServers.stopAll() }
        session.openFolder(first)
        session.open([first.appendingPathComponent("main.swift")])
        XCTAssertTrue(waitUntil(timeout: 5) {
            session.syncLanguageServers()
            return session.languageServers.running.map(\.root) == [first.path]
        }, "running: \(session.languageServers.running)")

        session.openFolder(second)
        session.open([nested.appendingPathComponent("main.swift")])
        XCTAssertTrue(waitUntil(timeout: 5) {
            session.syncLanguageServers()
            return session.languageServers.running.map(\.root) == [nested.path]
        }, "running: \(session.languageServers.running)")
        XCTAssertFalse(session.documents.contains { $0.url?.path.hasPrefix(first.path) == true })

        // Closing the nested package's last tab keeps its server: it is part
        // of the folder still open.
        session.close(try XCTUnwrap(session.documents.firstIndex { $0.url?.path.hasPrefix(nested.path) == true }))
        session.syncLanguageServers()
        XCTAssertEqual(session.languageServers.running.map(\.root), [nested.path])

        // Both processes were started; only the first folder's is gone.
        XCTAssertTrue(waitUntil(timeout: 6) { self.countStandIns(seconds) == 1 },
                      "stand-ins left: \(countStandIns(seconds))")
    }

    func testChangingAServersSettingsRestartsItWithTheNewCommand() throws {
        let before = uniqueSeconds(), after = uniqueSeconds()
        try writeServerSettings(seconds: before)
        let folder = scratchRoot.appendingPathComponent("package", isDirectory: true)
        try writeFile(folder.appendingPathComponent("Package.swift"), "// swift-tools-version: 6.0\n")
        try writeFile(folder.appendingPathComponent("main.swift"), "print(1)\n")
        let session = EditorSession()
        defer { session.languageServers.stopAll() }
        session.openFolder(folder)
        session.open([folder.appendingPathComponent("main.swift")])
        XCTAssertTrue(waitUntil(timeout: 5) {
            session.syncLanguageServers()
            return self.standInRuns(before)
        })

        try writeServerSettings(seconds: after)
        session.reloadEditorSettings()
        XCTAssertTrue(waitUntil(timeout: 6) {
            session.syncLanguageServers()
            return self.standInRuns(after) && !self.standInRuns(before)
        }, "before runs: \(standInRuns(before)), after runs: \(standInRuns(after))")
        XCTAssertEqual(session.languageServers.running.map(\.root), [folder.path])
    }

    private func countStandIns(_ seconds: String) -> Int {
        let process = Process()
        let out = Pipe()
        process.executableURL = URL(fileURLWithPath: "/usr/bin/pgrep")
        // Counted here: macOS has no `pgrep -c`.
        process.arguments = ["-f", "^/bin/sleep \(seconds)$"]
        process.standardOutput = out
        try? process.run()
        process.waitUntilExit()
        let text = String(decoding: out.fileHandleForReading.readDataToEndOfFile(), as: UTF8.self)
        return text.split(whereSeparator: \.isNewline).count
    }

    // MARK: - Save As starts in the window's folder

    /// A stand-in for the picker: chooses `saved.txt` in whatever folder it
    /// was told to open in — the last argument. Only inside the scratch
    /// folder: a picker started anywhere else (the home folder, before the
    /// fix) answers a path there that no test expects, rather than letting
    /// the test write a file into the real home folder.
    private func installStandInPicker() throws -> URL {
        let script = scratchRoot.appendingPathComponent("picker.sh")
        try writeFile(script, """
            #!/bin/sh
            for arg in "$@"; do
              case "$arg" in --output=*) output="${arg#--output=}" ;; esac
              start="$arg"
            done
            case "$start" in
              \(scratchRoot.path)/*) printf '%s/saved.txt\\n' "$start" > "$output" ;;
              *) printf '%s/outside-scratch/saved.txt\\n' "\(scratchRoot.path)" > "$output" ;;
            esac
            """)
        chmod(script.path, 0o755)
        setenv("LAVA_FILE_CHOOSER", script.path, 1)
        return script
    }

    func testSaveAsOfAnUntitledBufferStartsInTheOpenFolder() throws {
        _ = try installStandInPicker()
        defer { unsetenv("LAVA_FILE_CHOOSER") }
        let folder = scratchRoot.appendingPathComponent("project", isDirectory: true)
        try writeFile(folder.appendingPathComponent("README.md"), "readme")
        let session = EditorSession()
        session.openFolder(folder)
        session.newDocument()
        session.documents[session.activeIndex].text = "new file"
        session.documents[session.activeIndex].isModified = true

        XCTAssertTrue(session.save())
        let saved = folder.appendingPathComponent("saved.txt")
        XCTAssertEqual(session.active.url?.standardizedFileURL, saved.standardizedFileURL)
        XCTAssertEqual(try String(contentsOf: saved, encoding: .utf8), "new file")
    }

    /// A file saved before opens Save As beside itself, wherever the folder is.
    func testSaveAsOfASavedFileStartsBesideIt() throws {
        _ = try installStandInPicker()
        defer { unsetenv("LAVA_FILE_CHOOSER") }
        let folder = scratchRoot.appendingPathComponent("project", isDirectory: true)
        let elsewhere = scratchRoot.appendingPathComponent("elsewhere/deeper", isDirectory: true)
        let file = elsewhere.appendingPathComponent("notes.txt")
        try writeFile(folder.appendingPathComponent("README.md"), "readme")
        try writeFile(file, "notes")
        let session = EditorSession()
        session.openFolder(folder)
        session.open([file])
        XCTAssertTrue(session.saveDocument(session.activeIndex, choosePath: true))
        XCTAssertEqual(session.active.url?.standardizedFileURL,
                       elsewhere.appendingPathComponent("saved.txt").standardizedFileURL)
    }

    // MARK: - Files changed on disk while open

    /// A file opened with no folder open — nothing but the tabs' own watch
    /// can notice it changing. Both ways editors save: a write in place, and
    /// a new file renamed over the old one.
    func testCleanTabOutsideAnyFolderReloadsOnWriteAndOnAtomicSave() throws {
        let folder = scratchRoot.appendingPathComponent("elsewhere", isDirectory: true)
        let file = folder.appendingPathComponent("notes.txt")
        try writeFile(file, "one")
        let session = EditorSession()
        session.open([file])
        XCTAssertNil(session.project)
        XCTAssertEqual(session.active.text, "one")

        try writeFile(file, "two")
        XCTAssertTrue(waitUntil(timeout: 5) { session.active.text == "two" }, "direct write: \(session.active.text)")

        let temporary = folder.appendingPathComponent(".notes.txt.tmp")
        try writeFile(temporary, "three")
        XCTAssertEqual(rename(temporary.path, file.path), 0)
        XCTAssertTrue(waitUntil(timeout: 5) { session.active.text == "three" }, "atomic save: \(session.active.text)")
        XCTAssertFalse(session.active.isModified)
    }

    func testSavingOverAFileChangedOnDiskAsksFirst() throws {
        let file = scratchRoot.appendingPathComponent("elsewhere/shared.txt")
        try writeFile(file, "original")
        let session = EditorSession()
        session.open([file])
        session.documents[session.activeIndex].text = "mine"
        session.documents[session.activeIndex].isModified = true

        try writeFile(file, "theirs")
        XCTAssertTrue(waitUntil(timeout: 5) { session.notice?.contains("changed on disk") == true },
                      "notice: \(session.notice ?? "nil")")
        XCTAssertEqual(session.active.text, "mine", "unsaved edits are never replaced")

        XCTAssertFalse(session.save())
        XCTAssertEqual(session.conflictDocument?.url, file)
        XCTAssertEqual(try String(contentsOf: file, encoding: .utf8), "theirs")

        session.cancelSaveConflict()
        XCTAssertNil(session.conflictDocument)
        XCTAssertFalse(session.save(), "still asks: the file is still theirs")
        session.overwriteChangedFile()
        XCTAssertNil(session.conflictDocument)
        XCTAssertEqual(try String(contentsOf: file, encoding: .utf8), "mine")
        XCTAssertFalse(session.active.isModified)

        // What was just written is what the buffer matches now.
        session.documents[session.activeIndex].text = "mine again"
        session.documents[session.activeIndex].isModified = true
        XCTAssertTrue(session.save())
        XCTAssertEqual(try String(contentsOf: file, encoding: .utf8), "mine again")
    }

    /// A newer date over the same bytes — a `touch`, a checkout writing the
    /// same text — is not somebody else's change.
    func testSameBytesWithANewDateSaveWithoutAsking() throws {
        let file = scratchRoot.appendingPathComponent("touched.txt")
        try writeFile(file, "same")
        let session = EditorSession()
        session.open([file])
        try FileManager.default.setAttributes([.modificationDate: Date().addingTimeInterval(60)],
                                              ofItemAtPath: file.path)
        session.documents[session.activeIndex].text = "edited"
        session.documents[session.activeIndex].isModified = true
        XCTAssertTrue(session.save())
        XCTAssertNil(session.conflictDocument)
        XCTAssertEqual(try String(contentsOf: file, encoding: .utf8), "edited")
    }

    /// Save All stops at the conflict and shows that tab, rather than
    /// writing over it from the background.
    func testSaveAllStopsAtABackgroundFileChangedOnDisk() throws {
        let first = scratchRoot.appendingPathComponent("a.txt")
        let second = scratchRoot.appendingPathComponent("b.txt")
        try writeFile(first, "a")
        try writeFile(second, "b")
        let session = EditorSession()
        session.open([first, second])
        for index in session.documents.indices where session.documents[index].url != nil {
            session.loadIfNeeded(index)
            session.documents[index].text = "edited"
            session.documents[index].isModified = true
        }
        let firstIndex = try XCTUnwrap(session.documents.firstIndex { $0.url == first })
        try writeFile(first, "theirs")
        session.activate(try XCTUnwrap(session.documents.firstIndex { $0.url == second }))

        XCTAssertFalse(session.saveAllBuffers())
        XCTAssertEqual(session.activeIndex, firstIndex)
        XCTAssertEqual(session.conflictDocument?.url, first)
        XCTAssertEqual(try String(contentsOf: first, encoding: .utf8), "theirs")
    }

    func testDeletedFileOnDiskPromptsAndKeepTabTreatsSaveAsNewFile() throws {
        _ = try installStandInPicker()
        defer { unsetenv("LAVA_FILE_CHOOSER") }
        let folder = scratchRoot.appendingPathComponent("elsewhere", isDirectory: true)
        let file = folder.appendingPathComponent("notes.txt")
        try writeFile(file, "important")
        let session = EditorSession()
        session.open([file])
        XCTAssertEqual(session.active.text, "important")

        try FileManager.default.removeItem(at: file)
        XCTAssertTrue(waitUntil(timeout: 5) { session.deletedDocument?.url == file })

        session.keepDeletedDocument()
        XCTAssertNil(session.deletedDocument)
        XCTAssertEqual(session.active.text, "important")
        XCTAssertTrue(session.active.isDeletedOnDisk)
        XCTAssertTrue(session.active.isModified)
        XCTAssertFalse(session.canRevert)

        // Another change in the same folder does not re-open the overlay.
        session.documentFoldersChanged([folder.standardizedFileURL.path])
        XCTAssertNil(session.deletedDocument)

        // Saving treats the kept tab as a new file (Save As).
        XCTAssertTrue(session.save())
        let saved = folder.appendingPathComponent("saved.txt")
        XCTAssertFalse(FileManager.default.fileExists(atPath: file.path))
        XCTAssertEqual(session.active.url?.standardizedFileURL, saved.standardizedFileURL)
        XCTAssertEqual(try String(contentsOf: saved, encoding: .utf8), "important")
        XCTAssertFalse(session.active.isDeletedOnDisk)
        XCTAssertFalse(session.active.isModified)
    }

    func testDeletedFileOnDiskCloseTabClosesWithoutUnsavedPrompt() throws {
        let folder = scratchRoot.appendingPathComponent("elsewhere", isDirectory: true)
        let first = folder.appendingPathComponent("first.txt")
        let second = folder.appendingPathComponent("second.txt")
        try writeFile(first, "one")
        try writeFile(second, "two")
        let session = EditorSession()
        session.open([first, second])
        let secondIndex = try XCTUnwrap(session.documents.firstIndex { $0.url == second })
        session.activate(secondIndex)
        session.documents[secondIndex].text = "edited"
        session.documents[secondIndex].isModified = true

        try FileManager.default.removeItem(at: second)
        XCTAssertTrue(waitUntil(timeout: 5) { session.deletedDocument?.url == second })

        session.closeDeletedDocument()
        XCTAssertNil(session.deletedDocument)
        XCTAssertNil(session.closingDocument)
        XCTAssertFalse(session.documents.contains { $0.url == second })
        XCTAssertTrue(session.documents.contains { $0.url == first })
    }

    func testSavingDeletedFileBeforeWatchFiresTreatsItAsSaveAs() throws {
        _ = try installStandInPicker()
        defer { unsetenv("LAVA_FILE_CHOOSER") }
        let folder = scratchRoot.appendingPathComponent("elsewhere", isDirectory: true)
        let file = folder.appendingPathComponent("ephemeral.txt")
        try writeFile(file, "draft")
        let session = EditorSession()
        session.open([file])
        session.documents[session.activeIndex].text = "revised"
        session.documents[session.activeIndex].isModified = true

        try FileManager.default.removeItem(at: file)
        XCTAssertTrue(session.save())
        let saved = folder.appendingPathComponent("saved.txt")
        XCTAssertFalse(FileManager.default.fileExists(atPath: file.path))
        XCTAssertEqual(session.active.url?.standardizedFileURL, saved.standardizedFileURL)
        XCTAssertEqual(try String(contentsOf: saved, encoding: .utf8), "revised")
        XCTAssertFalse(session.active.isDeletedOnDisk)
        XCTAssertFalse(session.active.isModified)
    }

    func testInlineBlameWorksInPreviewMode() throws {
        let repo = scratchRoot.appendingPathComponent("blame-preview-repo", isDirectory: true)
        try FileManager.default.createDirectory(at: repo, withIntermediateDirectories: true)
        let file = repo.appendingPathComponent("Sample.swift")
        try writeFile(file, "let value = 1\n")

        try runGit(["init"], in: repo)
        try runGit(["config", "user.email", "alice@example.com"], in: repo)
        try runGit(["config", "user.name", "Alice"], in: repo)
        try runGit(["add", "."], in: repo)
        try runGit(["commit", "-m", "Add sample"], in: repo)

        let session = EditorSession()
        session.blame.enabled = true
        session.open([file], mode: .treeClick)
        XCTAssertEqual(session.active.tabState, .preview)

        var hintText: String?
        XCTAssertTrue(waitUntil(timeout: 5) {
            hintText = session.inlineBlameHint()?.text(0)
            return hintText != nil
        }, "inline blame should load in preview mode")
        XCTAssertTrue(hintText?.contains("Add sample") == true, "hint: \(hintText ?? "nil")")
    }

    func testRequestExitPromptsWithModifiedFilesAndSupportsCancelContinueAndSaveAll() throws {
        let first = scratchRoot.appendingPathComponent("a.txt")
        let second = scratchRoot.appendingPathComponent("b.txt")
        let clean = scratchRoot.appendingPathComponent("c.txt")
        try writeFile(first, "a0")
        try writeFile(second, "b0")
        try writeFile(clean, "c0")

        let session = EditorSession()
        var confirmed: [PendingExit] = []
        session.onConfirmExit = { confirmed.append($0) }
        session.open([first, second, clean])

        // Clean session exits immediately without prompting.
        XCTAssertTrue(session.requestExit(.quit))
        XCTAssertNil(session.pendingExit)
        XCTAssertEqual(confirmed, [.quit])
        confirmed.removeAll()

        for file in [first, second] {
            let idx = try XCTUnwrap(session.documents.firstIndex { $0.url == file })
            session.loadIfNeeded(idx)
            session.documents[idx].text = "edited-\(file.lastPathComponent)"
            session.documents[idx].isModified = true
        }

        // Reload with unsaved work opens the modal and lists only modified files.
        XCTAssertFalse(session.requestExit(.reload))
        XCTAssertEqual(session.pendingExit, .reload)
        XCTAssertEqual(confirmed, [])
        XCTAssertEqual(session.modifiedDocuments.map(\.name), ["a.txt", "b.txt"])

        // Cancel closes the modal without exiting.
        session.cancelPendingExit()
        XCTAssertNil(session.pendingExit)
        XCTAssertEqual(confirmed, [])

        // Continue Exit proceeds without saving to disk.
        XCTAssertFalse(session.requestExit(.quit))
        session.resolvePendingExit(save: false)
        XCTAssertNil(session.pendingExit)
        XCTAssertEqual(confirmed, [.quit])
        XCTAssertEqual(try String(contentsOf: first, encoding: .utf8), "a0")
        XCTAssertEqual(try String(contentsOf: second, encoding: .utf8), "b0")
        confirmed.removeAll()

        // Save All writes all modified buffers and proceeds with the reload.
        XCTAssertFalse(session.requestExit(.reload))
        session.resolvePendingExit(save: true)
        XCTAssertNil(session.pendingExit)
        XCTAssertEqual(confirmed, [.reload])
        XCTAssertEqual(try String(contentsOf: first, encoding: .utf8), "edited-a.txt")
        XCTAssertEqual(try String(contentsOf: second, encoding: .utf8), "edited-b.txt")
        XCTAssertFalse(session.hasUnsavedWork)
    }

    func testSaveAllWritesBackgroundBuffersAndSkipsCleanUntitledTab() throws {
        let first = scratchRoot.appendingPathComponent("first.txt")
        let second = scratchRoot.appendingPathComponent("second.txt")
        try writeFile(first, "before")
        try writeFile(second, "before")
        let session = EditorSession()
        session.open([first, second])
        for index in session.documents.indices where session.documents[index].url != nil {
            session.loadIfNeeded(index)
            session.documents[index].text = session.documents[index].name
            session.documents[index].isModified = true
        }
        session.newDocument()
        let activeID = session.active.id

        XCTAssertTrue(session.saveAllBuffers())
        XCTAssertEqual(try String(contentsOf: first, encoding: .utf8), "first.txt")
        XCTAssertEqual(try String(contentsOf: second, encoding: .utf8), "second.txt")
        XCTAssertEqual(session.active.id, activeID)
        XCTAssertFalse(session.hasUnsavedWork)
    }

    func testOrgTabFoldsAndUnfoldsHeadingAtOneBasedCaretLine() throws {
        let orgFile = scratchRoot.appendingPathComponent("notes.org")
        try writeFile(orgFile, """
        :PROPERTIES:
        :ID: 123
        :END:
        #+title: Notes

        * EFI
        ** delete the first record
        efibootmgr -b 0 -B
        ** add record
        efibootmgr --create
        * System
        body
        """)

        let session = EditorSession()
        session.open([orgFile])
        session.loadIfNeeded(session.activeIndex)

        let view = EditorView(text: session.text, controller: session.controller)
        let pane = try XCTUnwrap(view.mountPrimitive() as? LeafNode)

        // Move caret to `* EFI` (0-based line 5, 1-based line 6).
        let efiOffset = try XCTUnwrap(session.active.text.distance(
            from: session.active.text.startIndex,
            to: XCTUnwrap(session.active.text.range(of: "* EFI")?.lowerBound)
        ))
        pane.editing.setCursor(pane.editing.index(atOffset: efiOffset))
        XCTAssertEqual(session.controller.caretLine(), 6)

        // Pressing Tab on `* EFI` folds lines 6..<10, and pressing Tab again unfolds it.
        XCTAssertTrue(session.editorKey(KeyEvent(key: KeyCode.tab, mods: 0)))
        XCTAssertEqual(session.currentFoldedLines, [6..<10])
        XCTAssertTrue(session.editorKey(KeyEvent(key: KeyCode.tab, mods: 0)))
        XCTAssertEqual(session.currentFoldedLines, [])

        // Pressing Tab on `** delete the first record` (0-based line 6, 1-based line 7) folds line 7..<8.
        let subOffset = try XCTUnwrap(session.active.text.distance(
            from: session.active.text.startIndex,
            to: XCTUnwrap(session.active.text.range(of: "** delete")?.lowerBound)
        ))
        pane.editing.setCursor(pane.editing.index(atOffset: subOffset))
        XCTAssertEqual(session.controller.caretLine(), 7)
        XCTAssertTrue(session.editorKey(KeyEvent(key: KeyCode.tab, mods: 0)))
        XCTAssertEqual(session.currentFoldedLines, [7..<8])
        XCTAssertTrue(session.editorKey(KeyEvent(key: KeyCode.tab, mods: 0)))
        XCTAssertEqual(session.currentFoldedLines, [])
    }

    /// Putting back text that was only deleted is an insertion over an empty
    /// range, which the search-replace path skips: Revert File used to say
    /// "the editor is not showing it" after a deletion and nothing else.
    func testRevertFileAfterOnlyDeletingPutsTheTextBack() throws {
        let file = scratchRoot.appendingPathComponent("mock.py")
        let original = "import os\n\nprint(os.getcwd())\n"
        try writeFile(file, original)

        let session = EditorSession()
        session.open([file])
        session.loadIfNeeded(session.activeIndex)
        let view = EditorView(text: session.text, controller: session.controller)
        // Held: the controller reaches the editor weakly.
        let pane = try XCTUnwrap(view.mountPrimitive() as? LeafNode)
        defer { withExtendedLifetime(pane) {} }

        // Delete "import " and nothing else.
        XCTAssertTrue(session.controller.insert("", replacing: 0..<7))
        XCTAssertEqual(session.active.text, "os\n\nprint(os.getcwd())\n")
        XCTAssertTrue(session.active.isModified)

        session.revertFile()
        XCTAssertEqual(session.active.text, original)
        XCTAssertFalse(session.active.isModified)
        XCTAssertEqual(session.notice?.hasPrefix("Reverted"), true, session.notice ?? "no notice")

        // And a deletion inside the file, after typing elsewhere.
        XCTAssertTrue(session.controller.insert("", replacing: 12..<18))
        XCTAssertTrue(session.controller.insert("# x\n", replacing: 0..<0))
        session.revertFile()
        XCTAssertEqual(session.active.text, original)
    }
}
