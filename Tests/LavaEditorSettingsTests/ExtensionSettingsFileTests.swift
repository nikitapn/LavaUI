import Foundation
import XCTest
@testable import LavaEditorSettings

/// `extensions.<id>.<key>` written into a settings file: what else the file
/// says is kept, and what is in the way is refused rather than replaced.
final class ExtensionSettingsFileTests: XCTestCase {
    private var file: URL!

    override func setUpWithError() throws {
        file = FileManager.default.temporaryDirectory
            .appendingPathComponent(UUID().uuidString).appendingPathComponent(".lava/settings.json")
    }

    override func tearDownWithError() throws {
        try? FileManager.default.removeItem(at: file.deletingLastPathComponent().deletingLastPathComponent())
    }

    private func value() throws -> JSONValue? { try SettingsDocument.read(at: file)?.value }

    func testWritesKeepTheRestAndRemovalsPrune() throws {
        try UserSettingsFile.setExtensionSetting("build", "config", to: .string("debug"), at: file)
        XCTAssertEqual(try value(), .object(["extensions": .object(["build": .object(["config": .string("debug")])])]),
                       "the file and its folder made when missing")

        try Data(#"{"editor": {"wordWrap": true}, "extensions": {"other": {"x": 1}, "build": {"config": "debug"}}}"#.utf8)
            .write(to: file)
        try UserSettingsFile.setExtensionSetting("build", "jobs", to: .number("12"), at: file)
        try UserSettingsFile.setExtensionSetting("build", "config", to: nil, at: file)
        XCTAssertEqual(try value(), .object([
            "editor": .object(["wordWrap": .bool(true)]),
            "extensions": .object(["other": .object(["x": .number("1")]), "build": .object(["jobs": .number("12")])]),
        ]))
        try UserSettingsFile.setExtensionSetting("build", "jobs", to: nil, at: file)
        try UserSettingsFile.setExtensionSetting("other", "x", to: nil, at: file)
        XCTAssertEqual(try value(), .object(["editor": .object(["wordWrap": .bool(true)])]), "emptied objects go")
    }

    func testWhatIsInTheWayIsRefused() throws {
        try FileManager.default.createDirectory(at: file.deletingLastPathComponent(), withIntermediateDirectories: true)
        for text in [#"{"extensions": 5}"#, #"{"extensions": {"build": []}}"#] {
            try Data(text.utf8).write(to: file)
            XCTAssertThrowsError(try UserSettingsFile.setExtensionSetting("build", "config", to: .string("x"), at: file)) {
                XCTAssertTrue(($0 as? SettingsDiagnostic)?.message.contains("must be an object") == true, "\($0)")
            }
            XCTAssertEqual(try String(contentsOf: file, encoding: .utf8), text, "left as it was")
        }
    }

    func testExtensionsIsNotAnUnknownSetting() throws {
        let document = try SettingsDocument.parse(Data(#"{"extensions": {"build": {"config": "debug"}}}"#.utf8), at: file)
        XCTAssertEqual(EditorSettings(user: document).diagnostics, [])
    }
}
