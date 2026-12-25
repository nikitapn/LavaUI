import XCTest
@testable import LavaForgeCore

final class EngineProgramTests: XCTestCase {
    private var root = URL(fileURLWithPath: "/")

    override func setUpWithError() throws {
        root = FileManager.default.temporaryDirectory.appendingPathComponent("forge-engine-\(UUID().uuidString)")
            .standardizedFileURL
        try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
    }
    override func tearDownWithError() throws { try FileManager.default.removeItem(at: root) }

    private func put(_ path: String, age: TimeInterval = 0) throws -> String {
        let file = root.appendingPathComponent(path)
        try FileManager.default.createDirectory(at: file.deletingLastPathComponent(), withIntermediateDirectories: true)
        XCTAssertTrue(FileManager.default.createFile(atPath: file.path, contents: Data(), attributes: [
            .posixPermissions: 0o755, .modificationDate: Date(timeIntervalSinceNow: -age),
        ]))
        return file.path
    }

    func testTheNewestBuildOfTheRepositoryIsTaken() throws {
        let app = try put(".build/out/Products/LavaForge")
        let beside = try put(".build/out/Products/LavaForgeEngine")
        XCTAssertEqual(EngineProgram.find(from: app, environment: [:]), beside, "installed somewhere by itself")

        _ = try put("forge/meson.build")
        let mine = root.appendingPathComponent("build-forge/forge/LavaForgeEngine").path
        XCTAssertEqual(EngineProgram.find(from: app, environment: [:]), mine, "never the old one beside it")
        XCTAssertTrue(EngineProgram.missing(mine).contains("run-forge-cpp.sh"))

        let installed = try put("build-release/forge/LavaForgeEngine", age: 100)
        XCTAssertEqual(EngineProgram.find(from: app, environment: [:]), installed)
        _ = try put("build-forge/forge/LavaForgeEngine", age: 10)
        XCTAssertEqual(EngineProgram.find(from: app, environment: [:]), mine)
        try FileManager.default.setAttributes([.modificationDate: Date()], ofItemAtPath: installed)
        XCTAssertEqual(EngineProgram.find(from: app, environment: [:]), installed)

        XCTAssertEqual(EngineProgram.find(from: app, environment: ["LAVA_FORGE_ENGINE": "/x"]), "/x")
        XCTAssertEqual(EngineProgram.find(from: app, environment: ["LAVA_FORGE_ENGINE": ""]), installed)
    }
}
