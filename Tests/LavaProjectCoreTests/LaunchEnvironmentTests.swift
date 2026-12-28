#if os(macOS)
import Foundation
import XCTest
@testable import LavaSystem

final class LaunchEnvironmentTests: XCTestCase {
    /// A stand-in for the user's shell, whose startup files print and linger.
    private func shell(_ script: String) throws -> String {
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("shell-\(UUID().uuidString)")
        try Data("#!/bin/sh\n\(script)\n".utf8).write(to: url)
        try FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: url.path)
        addTeardownBlock { try? FileManager.default.removeItem(at: url) }
        return url.path
    }

    func testOnlyLaunchdsPathIsReplaced() {
        XCTAssertTrue(LaunchEnvironment.isLaunchdDefault(nil))
        XCTAssertTrue(LaunchEnvironment.isLaunchdDefault("/usr/bin:/bin:/usr/sbin:/sbin"))
        XCTAssertFalse(LaunchEnvironment.isLaunchdDefault("/opt/homebrew/bin:/usr/bin:/bin"))
    }

    func testMergeKeepsTheShellsOrderAndDropsRelativeFolders() {
        XCTAssertEqual(LaunchEnvironment.merged("/a:.:/usr/bin:/a", with: "/usr/bin:/b"), "/a:/usr/bin:/b")
    }

    func testReadsPathPastWhatStartupFilesPrintAndLeaveRunning() throws {
        let shell = try shell("""
            printf 'Welcome! '
            PATH=/made/up:/usr/bin
            export PATH
            /bin/sleep 20 &
            shift 3
            eval "$1"
            """)
        let started = Date()
        XCTAssertEqual(LaunchEnvironment.loginPath(shell: shell), "/made/up:/usr/bin")
        XCTAssertLessThan(Date().timeIntervalSince(started), 4)
    }

    func testAShellThatHangsIsGivenUpOn() throws {
        let shell = try shell("trap '' TERM; while :; do /bin/sleep 1; done")
        let started = Date()
        XCTAssertNil(LaunchEnvironment.loginPath(shell: shell, timeout: 0.5))
        XCTAssertLessThan(Date().timeIntervalSince(started), 3)
    }
}
#endif
