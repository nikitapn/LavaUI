import Foundation
import LavaEditorApp
import LavaUI

/// Full-window `LavaEditor` scenarios exercising the real `EditorWorkspaceWindow`
/// (tab strip, editor, diff view, Markdown side preview) through `Harness`.
enum EditorAppScenarios {
    private static func sampleSwift(lines: Int) -> String {
        (0..<lines).map { i in
            "func computeValue\(i)(_ input: Int) -> Int { return input &* \(i + 1) &+ \(i % 7) }"
        }.joined(separator: "\n") + "\n"
    }

    private static func sampleMarkdown(sections: Int) -> String {
        var out = "# Architecture Decision Record\n\n"
        for i in 1...sections {
            out += "## Section \(i)\n\n"
            out += "Paragraph with **bold**, *italic*, `inlineCode()`, and a [link](docs/adr-00\(i).md).\n\n"
            out += "- First bullet item describing subsystem \(i)\n"
            out += "- Second bullet item with `code` and [another link](https://example.com/\(i))\n\n"
            out += "| Column A | Column B | Column C |\n"
            out += "| :--- | :---: | ---: |\n"
            out += "| `Item\(i)` | Description for row \(i) | \(i * 10) ms |\n\n"
            out += "```swift\nlet section\(i) = \(i)\n```\n\n"
        }
        return out
    }

    static func all() -> [Scenario] {
        [
            Scenario(
                "lavaeditor.startup-heavy-project",
                detail: "cold-start restore + first frame on a 400-file project with 60 saved tabs and 10 expanded folders",
                iterations: 5,
                body: { harness, rec in
                    guard let (projectRoot, sessionsDir) = try? EditorStartupBenchFixture.prepareHeavyProject(
                        in: harness.scratch
                    ) else {
                        rec.require(false, "failed to prepare heavy project fixture")
                        return
                    }
                    let fixture: EditorStartupBenchFixture? = rec.stage("restore") {
                        EditorStartupBenchFixture(
                            editor: harness.editor,
                            projectRoot: projectRoot,
                            sessionsDir: sessionsDir
                        )
                    }
                    guard let fixture else {
                        rec.require(false, "failed to load saved folder session")
                        return
                    }
                    harness.frame(fixture.rootView(), into: rec)
                    rec.counter("totalTabs", fixture.totalTabCount)
                    rec.counter("loadedTabs", fixture.loadedTabCount)
                    rec.counter("treeRows", fixture.visibleTreeRows)
                    rec.counter("drawCommands", harness.drawList.commandCount)
                    rec.require(
                        fixture.loadedTabCount == 1,
                        "expected lazy startup to load 1 tab, loaded \(fixture.loadedTabCount)"
                    )
                }
            ),
            Scenario(
                "lavaeditor.typing-60-tabs",
                detail: "reconcile + layout + emit full LavaEditor window with 60 tabs on a keystroke",
                iterations: 10,
                body: { harness, rec in
                    let fixture = EditorBenchFixture(
                        editor: harness.editor,
                        tabCount: 60,
                        activeText: sampleSwift(lines: 300)
                    )
                    // Warm mount once before measuring steady-state keystroke cost.
                    harness.mount(fixture.rootView())
                    harness.layout()
                    harness.emit()

                    fixture.appendToActive("x")
                    harness.frame(fixture.rootView(), into: rec)
                    rec.counter("drawCommands", harness.drawList.commandCount)
                }
            ),
            Scenario(
                "lavaeditor.markdown-side-preview",
                detail: "mount + layout + emit LavaEditor with rich Markdown side preview (tables, lists, code)",
                iterations: 5,
                body: { harness, rec in
                    let fixture = EditorBenchFixture(
                        editor: harness.editor,
                        tabCount: 8,
                        activeText: sampleMarkdown(sections: 12),
                        fileExtension: "md",
                        sidePreviewMarkdown: true
                    )
                    harness.frame(fixture.rootView(), into: rec)
                    rec.counter("drawCommands", harness.drawList.commandCount)
                }
            ),
            Scenario(
                "lavaeditor.diff-view-1000-lines",
                detail: "mount + layout + emit LavaEditor side-by-side DiffPane over 1000 lines",
                iterations: 5,
                body: { harness, rec in
                    let oldText = sampleSwift(lines: 1000)
                    var lines = oldText.split(separator: "\n", omittingEmptySubsequences: false).map(String.init)
                    for idx in stride(from: 20, to: lines.count, by: 40) {
                        lines[idx] += " // modified"
                    }
                    let newText = lines.joined(separator: "\n")
                    let fixture = EditorBenchFixture(
                        editor: harness.editor,
                        tabCount: 6,
                        activeText: newText,
                        diffOldText: oldText
                    )
                    harness.frame(fixture.rootView(), into: rec)
                    rec.counter("drawCommands", harness.drawList.commandCount)
                }
            ),
        ]
    }
}
