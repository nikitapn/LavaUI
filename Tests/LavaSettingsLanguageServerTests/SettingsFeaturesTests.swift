import Foundation
import LavaEditorSettings
import XCTest
@testable import LavaSettingsLanguageServer

final class SettingsFeaturesTests: XCTestCase {
    private let userFile = URL(fileURLWithPath: "/home/u/.config/LavaEditor/editor.json")
    private let folderFile = URL(fileURLWithPath: "/work/app/.lava/settings.json")

    private func context(user: String? = nil, folder: String? = nil) -> SettingsServerContext {
        SettingsServerContext(
            userFile: userFile, folderFile: folderFile,
            userDocument: user.flatMap { try? SettingsDocument.parse(Data($0.utf8), at: userFile) },
            folderDocument: folder.flatMap { try? SettingsDocument.parse(Data($0.utf8), at: folderFile) },
            extensions: [.init(id: "acme.build", name: "Build", settings: [
                .init(key: "target", type: "string", title: "Target", description: "What to build.",
                      defaultValue: .string("all")),
                .init(key: "verbose", type: "boolean", scope: "user"),
            ])],
            languageIDs: ["swift", "cpp", "c"], fontFamilies: ["JetBrains Mono", "Noto Sans Mono"])
    }

    private func features(_ kind: SettingsFileKind = .user, user: String? = nil, folder: String? = nil) -> SettingsFeatures {
        SettingsFeatures(context: context(user: user, folder: folder), kind: kind,
                         file: kind == .user ? userFile : folderFile)
    }

    /// The text with `|` taken out, and where it was, in bytes.
    private func caret(_ marked: String) -> (String, Int) {
        let range = marked.range(of: "|")!
        return (marked.replacingCharacters(in: range, with: ""), marked.utf8.distance(
            from: marked.utf8.startIndex, to: range.lowerBound.samePosition(in: marked.utf8)!))
    }

    // MARK: Where the caret is

    func testTheCursorFollowsHalfTypedText() {
        var (text, offset) = caret(#"{"editor": {"fo|"#)
        var cursor = SettingsCursor.at(offset, in: text)
        XCTAssertEqual(cursor.path, ["editor"])
        guard case .key(let partial, let token, false, _) = cursor.place else { return XCTFail("\(cursor.place)") }
        XCTAssertEqual(partial, "fo")
        XCTAssertEqual(token, 12..<15)

        (text, offset) = caret(#"{"editor": {"vimMode": t|"#)
        cursor = SettingsCursor.at(offset, in: text)
        XCTAssertEqual(cursor.path, ["editor", "vimMode"])
        guard case .value(let typed, _, false, nil, _) = cursor.place else { return XCTFail("\(cursor.place)") }
        XCTAssertEqual(typed, "t")

        (text, offset) = caret("{\n  // a comment with \"quotes\" {\n  \"lsp\": {\"servers\": {\"clangd\": {\"languages\": [\"c\", \"|\"]}}}\n}")
        cursor = SettingsCursor.at(offset, in: text)
        XCTAssertEqual(cursor.path, ["lsp", "servers", "clangd", "languages"])
        XCTAssertTrue(cursor.inArray)

        (text, offset) = caret("{\"editor\": {\"tabSize\": 2, |\n  \"wordWrap\": true}}")
        cursor = SettingsCursor.at(offset, in: text)
        XCTAssertEqual(cursor.path, ["editor"])
        XCTAssertEqual(cursor.siblings, ["tabSize", "wordWrap"], "keys before and after")

        (text, offset) = caret("{\n  // no |completion in comments\n}")
        XCTAssertEqual(SettingsCursor.at(offset, in: text).place, .none)
    }

    // MARK: Completion

    func testKeysOfTheEditorObjectLeaveOutWhatIsThere() {
        let (text, offset) = caret("{\"editor\": {\"tabSize\": 2, \"|\"}}")
        let items = features().completions(in: text, at: offset)
        let labels = items.map(\.label)
        XCTAssertTrue(labels.contains("fontSize"))
        XCTAssertTrue(labels.contains("vimMode"))
        XCTAssertFalse(labels.contains("tabSize"), "already set")
        let fontSize = items.first { $0.label == "fontSize" }!
        XCTAssertEqual(fontSize.snippet, #""fontSize": 14$0"#)
        XCTAssertEqual(fontSize.detail, "a number, 1 to 256")
        // The whole quoted token is replaced, both quotes.
        XCTAssertEqual(String(decoding: Array(text.utf8)[fontSize.replace], as: UTF8.self), "\"\"")
        let family = items.first { $0.label == "fontFamily" }!
        XCTAssertEqual(family.snippet, #""fontFamily": "Noto Sans Mono$0""#)
    }

    func testAKeyWithItsColonAlreadyThereIsOnlyRenamed() {
        let (text, offset) = caret("{\"editor\": {\"vim|\": true}}")
        let item = features().completions(in: text, at: offset).first { $0.label == "vimMode" }!
        XCTAssertEqual(item.snippet, #""vimMode""#)
    }

    func testValuesForBooleansFontsAndLanguages() {
        var (text, offset) = caret("{\"editor\": {\"wordWrap\": |}}")
        XCTAssertEqual(features().completions(in: text, at: offset).map(\.label), ["true", "false"])

        (text, offset) = caret("{\"editor\": {\"fontFamily\": \"Jet|\"}}")
        let fonts = features().completions(in: text, at: offset)
        XCTAssertEqual(fonts.map(\.label), ["JetBrains Mono", "Noto Sans Mono"])
        XCTAssertEqual(String(decoding: Array(text.utf8)[fonts[0].replace], as: UTF8.self), "Jet",
                       "the string's inside, so a name with spaces replaces all of what was typed")

        (text, offset) = caret("{\"lsp\": {\"servers\": {\"clangd\": {\"languages\": [\"|\"]}}}}")
        XCTAssertEqual(features().completions(in: text, at: offset).map(\.label), ["c", "cpp", "swift"])
    }

    func testNamesTheUserPicks() {
        var (text, offset) = caret("{\"editor\": {\"languages\": {\"|\"}}}")
        XCTAssertEqual(features().completions(in: text, at: offset).map(\.label), ["c", "cpp", "swift"])

        (text, offset) = caret("{\"lsp\": {\"servers\": {\"|\"}}}")
        let servers = features(user: #"{"lsp": {"servers": {"npidl": {"command": ["npidl"]}}}}"#)
            .completions(in: text, at: offset).map(\.label)
        XCTAssertEqual(servers, ["clangd", "npidl", "pylsp", "sourcekit-lsp"])
    }

    func testAFolderFileIsNotOfferedAServersCommand() {
        let (text, offset) = caret("{\"lsp\": {\"servers\": {\"clangd\": {\"|\"}}}}")
        let user = features(.user).completions(in: text, at: offset).map(\.label)
        let folder = features(.folder).completions(in: text, at: offset).map(\.label)
        XCTAssertTrue(user.contains("command"))
        XCTAssertFalse(folder.contains("command"))
        XCTAssertTrue(folder.contains("enabled"))
    }

    func testExtensionsSettingsFromTheirManifests() {
        var (text, offset) = caret("{\"extensions\": {\"|\"}}")
        XCTAssertEqual(features().completions(in: text, at: offset).map(\.label), ["acme.build"])

        (text, offset) = caret("{\"extensions\": {\"acme.build\": {\"|\"}}}")
        XCTAssertEqual(features(.user).completions(in: text, at: offset).map(\.label), ["target", "verbose"])
        XCTAssertEqual(features(.folder).completions(in: text, at: offset).map(\.label), ["target"],
                       "verbose may be set only in the user's file")
        let target = features().completions(in: text, at: offset).first!
        XCTAssertEqual(target.snippet, #""target": "all$0""#)
    }

    // MARK: Hover

    func testHoverSaysWhatItIsAndWhatIsInEffect() throws {
        let (text, offset) = caret("{\"editor\": {\"font|Size\": 16}}")
        let hover = try XCTUnwrap(features().hover(in: text, at: offset))
        XCTAssertTrue(hover.markdown.hasPrefix("**editor.fontSize** · a number, 1 to 256"), hover.markdown)
        XCTAssertTrue(hover.markdown.contains("font size"))
        XCTAssertTrue(hover.markdown.contains("Default: `14`"))
        XCTAssertTrue(hover.markdown.contains("In effect: `16`, from this file."), hover.markdown)
    }

    func testHoverSaysWhenTheValueWrittenIsRefused() throws {
        let (text, offset) = caret("{\"editor\": {\"font|Size\": 900}}")
        let hover = try XCTUnwrap(features().hover(in: text, at: offset))
        XCTAssertTrue(hover.markdown.contains("In effect: `14`, the default: the value in this file is not one it takes."),
                      hover.markdown)
    }

    func testHoverInTheUserFileSaysAFolderOverridesIt() throws {
        let (text, offset) = caret("{\"editor\": {\"word|Wrap\": false}}")
        let hover = try XCTUnwrap(features(.user, folder: #"{"editor": {"wordWrap": true}}"#)
            .hover(in: text, at: offset))
        XCTAssertTrue(hover.markdown.contains("In effect: `true`, from the folder's .lava/settings.json."),
                      hover.markdown)
    }

    func testHoverOnAnExtensionsSetting() throws {
        let (text, offset) = caret("{\"extensions\": {\"acme.build\": {\"tar|get\": \"x\"}}}")
        let hover = try XCTUnwrap(features().hover(in: text, at: offset))
        XCTAssertTrue(hover.markdown.contains("What to build."))
        XCTAssertTrue(hover.markdown.contains("From the Build extension."))
        XCTAssertTrue(hover.markdown.contains("Default: `\"all\"`"))
    }

    // MARK: Problems

    func testProblemsOfTheUnsavedText() {
        let text = "{\n  \"editor\": {\"fontSize\": 900, \"tabSzie\": 2}\n}"
        let problems = features().problems(in: text)
        XCTAssertEqual(problems.map(\.message).sorted(),
                       ["Unknown setting editor.tabSzie", "editor.fontSize must be a number from 1 to 256"])
        let bytes = Array(text.utf8)
        let size = problems.first { $0.message.hasPrefix("editor.fontSize") }!
        // Where the settings check says it is: the key, as the notice bar says too.
        XCTAssertEqual(String(decoding: bytes[size.bytes], as: UTF8.self), "\"fontSize\"")
        XCTAssertTrue(size.isError)
        let typo = problems.first { $0.message.hasPrefix("Unknown") }!
        XCTAssertFalse(typo.isError)
    }

    func testAParseErrorIsOneProblem() {
        let problems = features().problems(in: "{\"editor\": {\"fontSize\": }")
        XCTAssertEqual(problems.count, 1)
        XCTAssertTrue(problems[0].isError)
    }

    func testAFolderFileNamingACommandIsTold() {
        let problems = features(.folder).problems(in: #"{"lsp": {"servers": {"clangd": {"command": ["x"]}}}}"#)
        XCTAssertEqual(problems.map(\.message), ["Folder setting lsp.servers.clangd.command is ignored"])
    }

    func testEveryEditorSettingIsDescribed() {
        guard case .object(let editor)? = SettingsSchema.defaultValue(at: ["editor"]) else { return XCTFail() }
        for key in editor.keys {
            XCTAssertNotNil(SettingsSchema.entry(at: ["editor", key]), "editor.\(key) has no description")
        }
    }
}
