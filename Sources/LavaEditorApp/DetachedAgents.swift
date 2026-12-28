import Foundation
import LavaSystem
import LavaTermCore

enum AgentTerminalKind: String, Codable, Sendable {
    case claude, codex, agy

    var name: String {
        switch self {
        case .claude: "Claude"
        case .codex: "Codex"
        case .agy: "Antigravity"
        }
    }
}

/// Metadata lives on the tmux session, so even a crash before LavaEditor
/// checkpoints its tabs leaves a discoverable session in the Agents sidebar.
struct DetachedAgent: Codable, Equatable, Identifiable, Sendable {
    let id: UUID
    let kind: AgentTerminalKind
    let conversation: String?
    let name: String
    let directory: URL

    var target: String {
        if let conversation, let nativeID = UUID(uuidString: conversation) {
            return "lava-" + kind.rawValue + "-" + nativeID.uuidString.lowercased()
        }
        return "lava-" + id.uuidString.lowercased()
    }
}

struct RunningDetachedAgent: Equatable, Identifiable, Sendable {
    let agent: DetachedAgent
    let panePID: Int32
    let isAttached: Bool

    var id: UUID { agent.id }
}

struct DetachedAgents: Sendable {
    let executable: String
    private let socket: [String]

    static let local: DetachedAgents? = {
        let environment = ProcessInfo.processInfo.environment
        let path = environment["PATH"] ?? ""
        let directories = path.split(separator: ":").map(String.init) + ["/usr/bin", "/usr/local/bin", "/opt/homebrew/bin"]
        var socket = ["-L", "lavaeditor-agents"]
        if let runtime = environment["XDG_RUNTIME_DIR"], runtime.hasPrefix("/") {
            let path = URL(fileURLWithPath: runtime).appendingPathComponent("lavaeditor-agents.sock").path
            if path.utf8.count < 104 { socket = ["-S", path] }
        }
        for directory in directories where directory.hasPrefix("/") {
            let executable = URL(fileURLWithPath: directory).appendingPathComponent("tmux").path
            if FileManager.default.isExecutableFile(atPath: executable) {
                return DetachedAgents(executable: executable, socket: socket)
            }
        }
        return nil
    }()

    // An explicit socket lets tests use a disposable server.
    init(executable: String, socket: [String]) {
        self.executable = executable
        self.socket = socket
    }

    func launch(_ agent: DetachedAgent, command: String) throws {
        let metadata = try JSONEncoder().encode(agent).base64EncodedString()
        let shell = ProcessInfo.processInfo.environment["SHELL"] ?? "/bin/bash"
        let target = agent.target
        let directory = agent.directory.path.replacingOccurrences(of: "#", with: "##")
        _ = try run([
            "new-session", "-d", "-s", agent.target, "-c", directory, shell, "-lc", "exec " + command,
            ";", "set-option", "-g", "status", "off",
            ";", "set-option", "-g", "prefix", "None",
            ";", "set-option", "-g", "mouse", "on",
            ";", "set-option", "-t", target, "@lava-agent", metadata,
        ])
    }

    func sessions() -> [RunningDetachedAgent] {
        let format = "#{session_name} #{pane_pid} #{session_attached} #{@lava-agent}"
        let output = (try? run(["list-sessions", "-F", format])) ?? ""
        return output.split(whereSeparator: \.isNewline).compactMap { line in
            let fields = line.split(separator: " ")
            guard fields.count == 4, let pid = Int32(fields[1]), let clients = Int(fields[2]),
                  let data = Data(base64Encoded: String(fields[3])),
                  let agent = try? JSONDecoder().decode(DetachedAgent.self, from: data),
                  agent.target == fields[0] else { return nil }
            return RunningDetachedAgent(agent: agent, panePID: pid, isAttached: clients > 0)
        }
    }

    func viewer(for agent: DetachedAgent) -> LocalWorkspaceTerminals {
        let target = agent.target
        // Check from the server's command queue, including when two editors
        // happen to request the same session between listing and attaching.
        let args = [
            "if-shell", "-F", "-t", target, "#{==:#{session_attached},0}",
            "attach-session -t " + target,
            "display-message -p 'This agent is attached in another LavaEditor window.'",
        ]
        return LocalWorkspaceTerminals(executable: "/usr/bin/env",
            arguments: commandArguments(args))
    }

    func stop(_ agent: DetachedAgent) throws {
        _ = try run(["kill-session", "-t", agent.target])
    }

    private func commandArguments(_ arguments: [String]) -> [String] {
        ["-u", "TMUX", "-u", "TMUX_TMPDIR", executable] + socket + ["-f", "/dev/null"] + arguments
    }

    private func run(_ args: [String]) throws -> String {
        // Foundation Process waits on a monitor descriptor inherited by
        // tmux's daemon. Spawn with only stdio so the command can be reaped
        // as soon as the short-lived client exits.
        var ends: [Int32] = [0, 0]
        guard pipe(&ends) == 0 else { throw commandError(errno) }
        defer { close(ends[0]) }
        let program = "/usr/bin/env"
        let argv = ([program] + commandArguments(args)).map { strdup($0) } + [nil]
        defer { for arg in argv { free(arg) } }

        var actions = Spawning.fileActions()
        posix_spawn_file_actions_init(&actions)
        defer { posix_spawn_file_actions_destroy(&actions) }
        posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0)
        posix_spawn_file_actions_adddup2(&actions, ends[1], STDOUT_FILENO)
        posix_spawn_file_actions_adddup2(&actions, ends[1], STDERR_FILENO)
        var attributes = Spawning.attributes()
        posix_spawnattr_init(&attributes)
        defer { posix_spawnattr_destroy(&attributes) }
        Spawning.keepOnlyStdio(&actions, &attributes)

        var client: pid_t = 0
        let failure = posix_spawn(&client, program, &actions, &attributes, argv, Spawning.environment)
        close(ends[1])
        guard failure == 0 else { throw commandError(failure) }
        let data = FileHandle(fileDescriptor: ends[0]).readDataToEndOfFile()
        var status: Int32 = 0
        var reaped: pid_t
        repeat {
            reaped = waitpid(client, &status, 0)
        } while reaped < 0 && errno == EINTR
        guard reaped == client else { throw commandError(errno) }
        let message = String(decoding: data, as: UTF8.self)
        guard status == 0 else {
            throw CommandFailure(message: message.trimmingCharacters(in: .whitespacesAndNewlines))
        }
        return message
    }

    private func commandError(_ code: Int32) -> CommandFailure {
        CommandFailure(message: String(cString: strerror(code)))
    }

    private struct CommandFailure: LocalizedError {
        let message: String
        var errorDescription: String? { message.isEmpty ? "tmux command failed." : message }
    }
}

struct AgentTabLayout: Codable, Equatable, Sendable {
    struct Tab: Codable, Equatable, Sendable {
        let id: UUID
        let filesBefore: Int
    }

    let tabs: [Tab]
    let active: UUID?
}
