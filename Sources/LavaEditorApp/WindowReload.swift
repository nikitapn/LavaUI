import Foundation
import LavaProjectCore
import LavaSystem
import LavaUI

enum PendingExit: Equatable {
    case quit
    case reload
}

/// Relaunches the binary at its original path. The build may have already
/// replaced the inode that /proc/self/exe points to by the time we reload.
final class WindowReload {
    static let flag = "--reload-window-state"

    struct State: Codable {
        let snapshot: EditorSessionSnapshot
        let workspace: URL?
        let agents: AgentTabLayout?
    }

    private let executable: String
    private let launchDirectory: URL
    private let remoteArguments: [String]
    private var scheduled = false

    init(launchDirectory: URL, arguments: [String]) {
        self.launchDirectory = launchDirectory
        remoteArguments = arguments.contains("--remote") ? arguments.filter { $0 != "--take-over" } : []
        let invoked = CommandLine.arguments[0]
        let candidate = URL(fileURLWithPath: invoked, relativeTo: launchDirectory).standardizedFileURL.path
        if invoked.contains("/"), FileManager.default.isExecutableFile(atPath: candidate) {
            executable = candidate
        } else {
            executable = ExecutablePath.own ?? candidate
        }
    }

    static func takeToken(from arguments: inout [String]) -> UUID? {
        guard arguments.count >= 2, arguments[0] == flag,
              let token = UUID(uuidString: arguments[1]) else { return nil }
        arguments.removeFirst(2)
        return token
    }

    static func readState(_ token: UUID) throws -> State {
        let url = stateURL(token)
        let state = try JSONDecoder().decode(State.self, from: Data(contentsOf: url))
        try? FileManager.default.removeItem(at: url)
        return state
    }

    func request(session: EditorSession, editor: Editor, force: Bool = false) {
        guard !scheduled else { return }
        if !force, session.hasUnsavedWork {
            session.pendingExit = .reload
            return
        }
        guard FileManager.default.isExecutableFile(atPath: executable) else {
            session.notice = "Could not reload. The editor executable is unavailable."
            return
        }
        let token = UUID()
        let url = Self.stateURL(token)
        let state = State(snapshot: session.sessionSnapshot(), workspace: session.workspaceURL,
                          agents: session.agentTabLayout)
        do {
            try JSONEncoder().encode(state).write(to: url, options: .atomic)
            try launchAfterExit(token)
        } catch {
            try? FileManager.default.removeItem(at: url)
            session.notice = "Could not reload the window. \(error.localizedDescription)"
            return
        }
        scheduled = true
        session.checkpointSession()
        SessionPersistence.shared.flush()
        for tab in session.agentTerminals { tab.session.stop() }
        editor.requestClose()
    }

    private static func stateURL(_ token: UUID) -> URL {
        AppSettings.directoryURL.appendingPathComponent("reload-\(token.uuidString).json")
    }

    private func launchAfterExit(_ token: UUID) throws {
        // EOF is the old process's exit signal. Closing the helper's copy
        // of the write end lets it wait without polling a PID or racing the
        // old window's session lock and agent attachments.
        var ends: [Int32] = [0, 0]
        guard Spawning.closedOnExecPipe(&ends) == 0 else { throw POSIXFailure(code: errno) }
        defer { close(ends[0]) }
        var actions = Spawning.fileActions()
        posix_spawn_file_actions_init(&actions)
        defer { posix_spawn_file_actions_destroy(&actions) }
        posix_spawn_file_actions_adddup2(&actions, ends[0], STDIN_FILENO)
        if FileManager.default.fileExists(atPath: launchDirectory.path) {
            posix_spawn_file_actions_addchdir_np(&actions, launchDirectory.path)
        }

        var attributes = Spawning.attributes()
        posix_spawnattr_init(&attributes)
        defer { posix_spawnattr_destroy(&attributes) }
        Spawning.keepOnlyStdio(&actions, &attributes, flags: Spawning.newSession)

        let shell = "/bin/sh"
        let args = [shell, "-c", #"IFS= read -r marker || :; exec "$@" </dev/null"#, "lavaeditor-reload",
                    executable, Self.flag, token.uuidString] + remoteArguments
        let argv = args.map { strdup($0) } + [nil]
        defer { for arg in argv { free(arg) } }
        var pid: pid_t = 0
        let error = posix_spawn(&pid, shell, &actions, &attributes, argv, Spawning.environment)
        guard error == 0 else {
            close(ends[1])
            throw POSIXFailure(code: error)
        }
        // Only this process holds ends[1]. The kernel closes it at exit.
    }

    private struct POSIXFailure: LocalizedError {
        let code: Int32
        var errorDescription: String? { String(cString: strerror(code)) }
    }
}
