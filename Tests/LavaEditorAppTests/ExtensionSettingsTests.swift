import Foundation
import LavaBinaryCoding
import LavaEditorSettings
import LavaExtensionProtocol
import LavaLSPCore
import LavaModelRuntime
import LavaUI
import XCTest
@testable import LavaEditorApp

/// An extension's settings: declared in its manifest, resolved from the
/// settings files as the editor's own are, handed to every model of it when
/// it starts and when they change, and written back when a model asks.
final class ExtensionSettingsTests: XCTestCase {
    private var scratch: URL!
    private var saved: [String: String?] = [:]

    override func setUpWithError() throws {
        try super.setUpWithError()
        scratch = FileManager.default.temporaryDirectory
            .appendingPathComponent("lava-ext-settings-\(UUID().uuidString)", isDirectory: true)
        for (name, folder) in [("XDG_CONFIG_HOME", "config"), ("XDG_DATA_HOME", "data"), ("XDG_STATE_HOME", "state")] {
            saved[name] = ProcessInfo.processInfo.environment[name]
            let url = scratch.appendingPathComponent(folder, isDirectory: true)
            try FileManager.default.createDirectory(at: url, withIntermediateDirectories: true)
            setenv(name, url.path, 1)
        }
    }

    override func tearDownWithError() throws {
        for (name, value) in saved {
            if let value { setenv(name, value, 1) } else { unsetenv(name) }
        }
        try? FileManager.default.removeItem(at: scratch)
        try super.tearDownWithError()
    }

    private let declarations: [ExtensionSettingDeclaration] = {
        let json = """
        [{"key": "config", "type": "string", "scope": "folder"},
         {"key": "jobs", "type": "number", "default": 8},
         {"key": "verbose", "type": "boolean", "default": false, "scope": "user"},
         {"key": "includeDirs", "type": "array", "default": []},
         {"key": "defines", "type": "object", "default": {}}]
        """
        return try! JSONDecoder().decode([ExtensionSettingDeclaration].self, from: Data(json.utf8))
    }()

    private func document(_ text: String, _ name: String) throws -> SettingsDocument {
        try SettingsDocument.parse(Data(text.utf8), at: scratch.appendingPathComponent(name))
    }

    // MARK: Resolving

    func testTheFolderWinsDefaultsFillInAndScopesAndTypesAreKept() throws {
        let user = try document("""
            {"extensions": {"build": {"config": "from-user", "jobs": 4, "verbose": true,
                                      "includeDirs": ["/opt/inc"], "defines": "not an object"}}}
            """, "editor.json")
        let folder = try document("""
            {"extensions": {"build": {"config": "debug", "jobs": "many", "verbose": false}}}
            """, "settings.json")
        let resolved = ExtensionSettings.resolve(declarations, extensionID: "build", user: user, folder: folder)
        XCTAssertEqual(resolved.values, [
            "config": .string("debug"),
            "jobs": .integer(4),          // the folder's is not a number; the user's is
            "verbose": .bool(true),       // a user setting: the folder's is ignored
            "includeDirs": .array([.string("/opt/inc")]),
            "defines": .object([:]),      // the user's is not an object; the default
        ])
        let problems = resolved.problems.joined(separator: "\n")
        XCTAssertTrue(problems.contains("settings.json:1:"), problems)
        XCTAssertTrue(problems.contains("extensions.build.jobs must be a number"), problems)
        XCTAssertTrue(problems.contains("extensions.build.verbose is a user setting"), problems)
        XCTAssertTrue(problems.contains("extensions.build.config is a folder setting"), problems)
        XCTAssertTrue(problems.contains("extensions.build.defines must be an object"), problems)

        let none = ExtensionSettings.resolve(declarations, extensionID: "build", user: nil, folder: nil)
        XCTAssertEqual(none.values["config"], .null, "no default and no value")
        XCTAssertEqual(none.values["jobs"], .integer(8))
        XCTAssertEqual(none.problems, [])
        XCTAssertEqual(String(decoding: ExtensionSettings.encoded(["b": .integer(1), "a": .string("/x")]), as: UTF8.self),
                       #"{"a":"/x","b":1}"#)
    }

    // MARK: Declaring

    private func install(_ id: String, manifest: String) throws {
        let bundle = ExtensionCatalog.directory.appendingPathComponent(id, isDirectory: true)
        try FileManager.default.createDirectory(at: bundle, withIntermediateDirectories: true)
        try Data(manifest.utf8).write(to: bundle.appendingPathComponent("extension.json"))
        try Data([0x00, 0x61, 0x73, 0x6D]).write(to: bundle.appendingPathComponent("model.wasm"))
    }

    func testAManifestsSettingsAreCheckedAsItIsRead() throws {
        let command = #""commands": [{"id": "go", "title": "Go", "kind": "command"}]"#
        try install("good", manifest: """
            {"schemaVersion": 1, "id": "good", "model": "model.wasm", \(command),
             "settings": [{"key": "config", "type": "string", "title": "Build configuration"}]}
            """)
        try install("bad-default", manifest: """
            {"schemaVersion": 1, "id": "bad-default", "model": "model.wasm", \(command),
             "settings": [{"key": "jobs", "type": "number", "default": "eight"}]}
            """)
        try install("bad-key", manifest: """
            {"schemaVersion": 1, "id": "bad-key", "model": "model.wasm", \(command),
             "settings": [{"key": "a.b", "type": "string"}]}
            """)
        try install("twice", manifest: """
            {"schemaVersion": 1, "id": "twice", "model": "model.wasm", \(command),
             "settings": [{"key": "a", "type": "string"}, {"key": "a", "type": "number"}]}
            """)
        let catalog = ExtensionCatalog.discover()
        XCTAssertEqual(catalog.settings.keys.sorted(), ["good"])
        XCTAssertEqual(catalog.settings["good"]?.first?.title, "Build configuration")
        let errors = catalog.errors.joined(separator: "\n")
        XCTAssertTrue(errors.contains("jobs's default must be a number"), errors)
        XCTAssertTrue(errors.contains(#"invalid key "a.b""#), errors)
        XCTAssertTrue(errors.contains("each key once"), errors)
    }

    // MARK: Delivering

    /// Opens channels that record what they were asked, and resets on cue.
    private final class FakeExtensions: WorkspaceExtensions, @unchecked Sendable {
        final class Channel: ExtensionModelChannel, @unchecked Sendable {
            let lock = NSLock()
            var invoked: [(Int32, [UInt8])] = []
            var busy = false
            var closed = false
            let onReset: @Sendable () -> Void
            let onReply: @Sendable (Int32, [UInt8]) -> Void
            let onEditorAction: @Sendable (ModelEditorAction) -> Void
            init(onReset: @escaping @Sendable () -> Void, onReply: @escaping @Sendable (Int32, [UInt8]) -> Void,
                 onEditorAction: @escaping @Sendable (ModelEditorAction) -> Void) {
                self.onReset = onReset
                self.onReply = onReply
                self.onEditorAction = onEditorAction
            }
            func send(_ bytes: [UInt8]) -> Int32 { 0 }
            func reset() {}
            func invoke(_ id: Int32, _ bytes: [UInt8]) -> Int32 {
                lock.withLock {
                    if busy { busy = false; return 1 }
                    invoked.append((id, bytes))
                    return 0
                }
            }
            func abandon(_ id: Int32) {}
            func close() { lock.withLock { closed = true } }

            /// The answers to questions sent, decoded.
            var answers: [(Int32, String?)] {
                lock.withLock { invoked }.compactMap { _, bytes in
                    guard case .promptAnswer(let id, let value)? = try? BinaryDecoder().decode(EditorInvocation.self,
                                                                                                from: bytes) else { return nil }
                    return (id, value)
                }
            }

            /// The settings sent, decoded.
            var settings: [[String: LavaBinaryCoding.JSONValue]] {
                lock.withLock { invoked }.compactMap { _, bytes in
                    guard case .settings(let values)? = try? BinaryDecoder().decode(EditorInvocation.self, from: bytes),
                          case .object(let fields)? = LavaBinaryCoding.JSONValue.parse(values) else { return nil }
                    return fields
                }
            }
        }

        let lock = NSLock()
        var opened: [Channel] = []
        var resetDuringOpen = false

        func openModel(extensionID: String, instanceKey: String, modelURL: URL, workspaceRoot: String,
                       onMessage: @escaping @Sendable ([UInt8]) -> Void, onReset: @escaping @Sendable () -> Void,
                       onError: @escaping @Sendable (String) -> Void, onLog: @escaping @Sendable (GuestLogLine) -> Void,
                       onEditorAction: @escaping @Sendable (ModelEditorAction) -> Void,
                       onReply: @escaping @Sendable (Int32, [UInt8]) -> Void) -> any ExtensionModelChannel {
            let channel = Channel(onReset: onReset, onReply: onReply, onEditorAction: onEditorAction)
            lock.withLock { opened.append(channel) }
            // A local model can reset before openModel has returned.
            if resetDuringOpen { onReset() }
            return channel
        }
    }

    private func waitUntil(_ condition: () -> Bool, timeout: Double = 3) {
        let deadline = Date().addingTimeInterval(timeout)
        while !condition(), Date() < deadline { usleep(5_000) }
    }

    func testEveryModelGetsItsSettingsOnResetAndWhenTheyChange() throws {
        let fake = FakeExtensions()
        let relay = ExtensionSettingsRelay()
        let extensions = SettingsDeliveringExtensions(base: fake, relay: relay)
        relay.update(["build": Array(#"{"config":"debug"}"#.utf8)])
        let replies = NSLock()
        nonisolated(unsafe) var forwarded: [Int32] = []
        func open(_ id: String) -> any ExtensionModelChannel {
            extensions.openModel(extensionID: id, instanceKey: "k", modelURL: scratch, workspaceRoot: "/",
                                 onMessage: { _ in }, onReset: {}, onError: { _ in }, onLog: { _ in },
                                 onEditorAction: { _ in }, onReply: { id, _ in replies.withLock { forwarded.append(id) } })
        }

        fake.resetDuringOpen = true
        let early = open("build")
        fake.resetDuringOpen = false
        let commands = open("build")
        let other = open("other")
        let (earlyFake, commandsFake, otherFake) = (fake.opened[0], fake.opened[1], fake.opened[2])
        waitUntil { earlyFake.settings.count == 1 }
        XCTAssertEqual(earlyFake.settings, [["config": .string("debug")]], "a reset before openModel returned")
        commandsFake.onReset()
        otherFake.onReset()
        waitUntil { commandsFake.settings.count == 1 }
        XCTAssertEqual(commandsFake.settings, [["config": .string("debug")]])
        XCTAssertEqual(otherFake.settings, [], "an extension that declares none is sent none")

        commandsFake.busy = true
        relay.update(["build": Array(#"{"config":"release"}"#.utf8)])
        waitUntil { earlyFake.settings.count == 2 && commandsFake.settings.count == 2 }
        XCTAssertEqual(earlyFake.settings.last, ["config": .string("release")])
        XCTAssertEqual(commandsFake.settings.last, ["config": .string("release")], "sent again when it was busy")

        relay.update(["build": Array(#"{"config":"release"}"#.utf8)])
        usleep(100_000)
        XCTAssertEqual(earlyFake.settings.count, 2, "nothing sent when nothing changed")

        early.close()
        relay.update(["build": Array(#"{"config":"profile"}"#.utf8)])
        waitUntil { commandsFake.settings.count == 3 }
        XCTAssertEqual(earlyFake.settings.count, 2, "a closed channel is not sent to")

        let id = commandsFake.lock.withLock { commandsFake.invoked[0].0 }
        XCTAssertLessThan(id, 0)
        commandsFake.onReply(id, [])
        commandsFake.onReply(7, [])
        XCTAssertEqual(replies.withLock { forwarded }, [7], "the answers to settings stay with the relay")
        _ = (commands, other)
    }

    // MARK: Writing

    func testAModelWritesADeclaredSettingToTheFileItsScopeAllows() throws {
        try install("build", manifest: """
            {"schemaVersion": 1, "id": "build", "model": "model.wasm",
             "commands": [{"id": "go", "title": "Go", "kind": "command"}],
             "settings": [{"key": "config", "type": "string", "scope": "folder"},
                          {"key": "verbose", "type": "boolean", "scope": "user"},
                          {"key": "jobs", "type": "number"}]}
            """)
        let session = EditorSession()
        let folder = scratch.appendingPathComponent("project", isDirectory: true)
        try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        session.restoreProject(folder.path, expanded: [])
        let folderFile = folder.appendingPathComponent(".lava/settings.json")
        func read(_ file: URL) -> String { (try? String(contentsOf: file, encoding: .utf8)) ?? "" }

        session.setExtensionSetting("config", value: Array(#""debug""#.utf8), inUserFile: false, from: "build")
        XCTAssertTrue(read(folderFile).contains(#""config": "debug""#), read(folderFile))
        session.setExtensionSetting("verbose", value: Array("true".utf8), inUserFile: true, from: "build")
        XCTAssertTrue(read(session.settingsFiles.user).contains(#""verbose": true"#), read(session.settingsFiles.user))

        session.setExtensionSetting("verbose", value: Array("true".utf8), inUserFile: false, from: "build")
        session.setExtensionSetting("jobs", value: Array(#""eight""#.utf8), inUserFile: false, from: "build")
        session.setExtensionSetting("missing", value: Array("1".utf8), inUserFile: false, from: "build")
        session.setExtensionSetting("config", value: Array(#""x""#.utf8), inUserFile: false, from: "other")
        XCTAssertFalse(read(folderFile).contains("verbose"), "not in a file its scope does not allow")
        XCTAssertFalse(read(folderFile).contains("eight"), "not of the wrong type")
        XCTAssertFalse(read(folderFile).contains("missing"))
        XCTAssertFalse(read(folderFile).contains(#""x""#), "not another extension's")
        MainQueue.drain()
        let refusals = session.extensionLog.entries.map(\.text).joined(separator: "\n")
        XCTAssertTrue(refusals.contains("it is a user setting"), refusals)
        XCTAssertTrue(refusals.contains("it must be a number"), refusals)
        XCTAssertTrue(refusals.contains("declares no such setting"), refusals)

        session.setExtensionSetting("jobs", value: Array("12".utf8), inUserFile: false, from: "build")
        XCTAssertEqual(session.refreshExtensionSettings(), [])
        let resolved = ExtensionSettings.resolve(
            try XCTUnwrap(session.extensions.settings["build"]), extensionID: "build",
            user: session.settingsFiles.loader.document(at: session.settingsFiles.user),
            folder: session.settingsFiles.loader.document(at: folderFile))
        XCTAssertEqual(resolved.values, ["config": .string("debug"), "verbose": .bool(true), "jobs": .integer(12)])

        session.setExtensionSetting("config", value: [], inUserFile: false, from: "build")
        XCTAssertFalse(read(folderFile).contains("config"), "an empty value removes it")
    }

    // MARK: Asking

    func testTheUserIsAskedOnlyRightAfterAskingAndTheAnswerGoesBackOnce() throws {
        let fake = FakeExtensions()
        let relay = ExtensionSettingsRelay()
        let extensions = SettingsDeliveringExtensions(base: fake, relay: relay)
        let lock = NSLock()
        nonisolated(unsafe) var asked: [(PromptRequest, Bool, @Sendable (String?) -> Void)] = []
        relay.onPrompt { _, request, allowed, respond in lock.withLock { asked.append((request, allowed, respond)) } }
        let channel = extensions.openModel(extensionID: "build", instanceKey: "view", modelURL: scratch, workspaceRoot: "/",
                                           onMessage: { _ in }, onReset: {}, onError: { _ in }, onLog: { _ in },
                                           onEditorAction: { _ in XCTFail("a question is the relay's") },
                                           onReply: { _, _ in })
        let model = try XCTUnwrap(fake.opened.first)
        func ask(_ id: Int32) throws {
            model.onEditorAction(.prompt(try BinaryEncoder().encode(
                PromptRequest(id: id, kind: .pick, title: "Configuration", items: [PickItem(id: "debug", label: "Debug")]))))
        }

        try ask(1)
        waitUntil { MainQueue.drain(); return lock.withLock { asked.count } == 1 }
        XCTAssertEqual(lock.withLock { asked.first?.1 }, false, "nothing asked of it: not allowed")

        _ = channel.send([1])   // the view, after a click
        try ask(2)
        waitUntil { MainQueue.drain(); return lock.withLock { asked.count } == 2 }
        let (request, allowed, respond) = try XCTUnwrap(lock.withLock { asked.last })
        XCTAssertTrue(allowed)
        XCTAssertEqual(request.items.map(\.id), ["debug"])
        respond("debug")
        respond("other")
        waitUntil { model.answers.count == 1 }
        usleep(50_000)
        XCTAssertEqual(model.answers.map(\.0), [2])
        XCTAssertEqual(model.answers.map(\.1), ["debug"], "once, to the instance that asked")

        model.onEditorAction(.prompt([0xFF]))
        usleep(50_000)
        MainQueue.drain()
        XCTAssertEqual(lock.withLock { asked.count }, 2, "a request that does not decode has no one to answer")
    }

    func testTheUserSpendingTimeOnAQuestionIsNotTheModels() {
        let intent = UserIntent()
        XCTAssertFalse(intent.allows("build"))
        intent.begin("build")
        XCTAssertTrue(intent.allows("build"), "while a command runs")
        intent.end("build")
        XCTAssertTrue(intent.allows("build"), "just after")
        XCTAssertFalse(intent.allows("other"))

        let deadline = DispatchTime.now()
        XCTAssertNil(intent.extended("build", deadline: deadline, timeout: 30), "no question: no longer")
        intent.promptOpened("build")
        XCTAssertNotNil(intent.extended("build", deadline: deadline, timeout: 30), "while one is open")
        intent.promptClosed("build")
        let after = intent.extended("build", deadline: deadline, timeout: 30)
        XCTAssertGreaterThan(after?.uptimeNanoseconds ?? 0, DispatchTime.now().uptimeNanoseconds + 29_000_000_000,
                             "the whole timeout again once it closed")
    }
}
