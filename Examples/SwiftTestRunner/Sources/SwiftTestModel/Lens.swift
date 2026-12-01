import LavaModelGuest
import SwiftTestDiscovery

/// The "Swift Tests" gutter lens (`documentActions`): a ▶ and a Run hint on
/// every test in a Swift file of a SwiftPM package, and running one when it
/// is clicked. What the native `SwiftTestExtension` did, through the host's
/// files and processes — so on the remote host for a remote folder.
enum TestLens {
    static func answer(_ invocation: EditorInvocation) async -> InvocationResult {
        switch invocation {
        case .discoverActions(_, let document):
            // No ▶ on a file that is not in a package: there is nothing to run.
            guard !document.path.isEmpty, await packageRoot(for: document.path) != nil else {
                return InvocationResult(lineActions: [])
            }
            let actions = discoverSwiftTests(in: document.text).map {
                LineAction(line: $0.line, id: $0.name, gutterPlay: true, hint: "Run")
            }
            return InvocationResult(lineActions: actions)
        case .runAction(_, let document, let id):
            do {
                return InvocationResult(message: try await run(id, in: document))
            } catch let failure as Failure {
                return InvocationResult(message: failure.message)
            } catch {
                return InvocationResult(message: "\(error)")
            }
        default:
            return InvocationResult(error: "The Swift test lens does not do \(invocation.commandID).")
        }
    }

    struct Failure: Error {
        let message: String
        init(_ message: String) { self.message = message }
    }

    /// The nearest folder up from `path` holding a `Package.swift`, inside
    /// the workspace.
    static func packageRoot(for path: String) async -> String? {
        let root = ModelHost.workspaceRoot
        var folder = parent(of: path)
        while !folder.isEmpty, folder.hasPrefix(root) {
            if let names = try? await HostFiles.list(folder), names.contains("Package.swift") { return folder }
            if folder == root { break }
            folder = parent(of: folder)
        }
        return nil
    }

    private static func parent(of path: String) -> String {
        guard let slash = path.lastIndex(of: "/") else { return "" }
        return slash == path.startIndex ? "/" : String(path[..<slash])
    }

    private static func run(_ id: String, in document: ActionDocument) async throws -> String {
        guard let test = discoverSwiftTests(in: document.text).first(where: { $0.name == id }) else {
            throw Failure("This test is no longer in the file.")
        }
        guard let disk = try? await HostFiles.read(document.path), disk == Array(document.text.utf8) else {
            throw Failure("The file changed on disk. Save or reload it before running the test.")
        }
        guard let root = await packageRoot(for: document.path) else {
            throw Failure("This file is not in a Swift package.")
        }
        let module = try await testModule(of: document.path, root: root)
        let identifier = module + "." + test.name

        // Build and list, then run exactly that test with the build it made.
        let (listed, listing) = await swift(["test", "list"], root: root)
        guard listed == 0 else { throw Failure("Test build failed. " + diagnostic(listing)) }
        guard listing.split(whereSeparator: \.isNewline).filter({ $0 == identifier }).count == 1 else {
            throw Failure("SwiftPM did not discover one test named \(identifier).")
        }
        let filter = "^" + TestRunnerModel.escapeRegex(identifier) + (test.swiftTesting ? "($|/)" : "$")
        let (code, log) = await swift(["test", "--skip-build", "--filter", filter], root: root)
        if code != 0 { return "Failed: \(test.name) · " + diagnostic(log) }
        if log.contains("No matching test cases were run") { return "No matching test: \(test.name)" }
        if log.contains("skipped") && !log.contains("passed after") { return "Skipped: \(test.name)" }
        return "Passed: \(test.name)"
    }

    /// The test target whose sources include `path`, from SwiftPM's own
    /// description of the package.
    private static func testModule(of path: String, root: String) async throws -> String {
        let (status, json) = await swift(["package", "describe", "--type", "json"], root: root, errors: false)
        guard status == 0, let package = JSONValue.parse(Array(json.utf8)),
              case .array(let targets)? = package["targets"] else {
            throw Failure("Could not read the Swift package description.")
        }
        var modules: [String] = []
        for target in targets {
            guard target["type"]?.string == "test", let module = target["c99name"]?.string,
                  let folder = target["path"]?.string, case .array(let sources)? = target["sources"] else { continue }
            let base = folder.hasPrefix("/") ? folder : root + "/" + folder
            if sources.contains(where: { $0.string.map { base + "/" + $0 } == path }) { modules.append(module) }
        }
        guard modules.count == 1, let module = modules.first else {
            throw Failure("This file must belong to one SwiftPM test target.")
        }
        return module
    }

    /// `swift <arguments>` for the package at `root`: its exit status and
    /// output, the last 4 MiB of it. `errors` folds stderr in, which a test
    /// run wants and a JSON description must not have.
    private static func swift(_ arguments: [String], root: String, errors: Bool = true) async -> (Int32, String) {
        let argv = ["swift"] + [arguments[0], "--package-path", root] + arguments.dropFirst()
        guard let process = try? HostProcess.start(argv) else { return (-1, "Could not start swift.") }
        let output = Buffer(limit: 4 << 20)
        await withTaskGroup(of: Void.self) { group in
            // Both streams drained, so a chatty one never blocks the child;
            // stderr kept, interleaved as it arrives, only when asked for.
            group.addTask { for await chunk in process.output { output.add(chunk) } }
            group.addTask { for await chunk in process.errors where errors { output.add(chunk) } }
        }
        return (await process.exitStatus, String(decoding: output.bytes, as: UTF8.self))
    }

    /// Output kept while a command runs; the model is single-threaded.
    private final class Buffer: @unchecked Sendable {
        let limit: Int
        private(set) var bytes: [UInt8] = []
        init(limit: Int) { self.limit = limit }
        func add(_ chunk: [UInt8]) {
            bytes += chunk
            if bytes.count > limit { bytes.removeFirst(bytes.count - limit) }
        }
    }

    private static func diagnostic(_ output: String) -> String {
        let lines = output.split(whereSeparator: \.isNewline).map { TestRunnerModel.stripANSI(String($0)) }
        let line = lines.last(where: { $0.contains("error:") || $0.contains("Expectation failed") || $0.contains("XCTAssert") })
            ?? lines.last
        return String((line ?? "See SwiftPM output").prefix(420))
    }
}
