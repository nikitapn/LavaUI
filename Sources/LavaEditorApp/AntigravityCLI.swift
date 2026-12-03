import Foundation

struct AntigravityConversation: Equatable, Identifiable, Sendable {
    let id: UUID
    let title: String
    let modified: String
    let isActive: Bool
}

enum AntigravityCLI {
    static let executable: URL? = {
        let path = ProcessInfo.processInfo.environment["PATH"] ?? ""
        let home = FileManager.default.homeDirectoryForCurrentUser.path
        for directory in path.split(separator: ":").map(String.init) + [home + "/.local/bin"] where directory.hasPrefix("/") {
            let candidate = URL(fileURLWithPath: directory).appendingPathComponent("agy")
            if FileManager.default.isExecutableFile(atPath: candidate.path) { return candidate }
        }
        return nil
    }()

    static func conversations() -> [AntigravityConversation] {
        guard let executable,
              let output = AgentListCommand.run(executable, ["conversations", "list", "--limit", "0"]) else { return [] }
        return parseList(String(decoding: output, as: UTF8.self))
    }

    /// agy reports a global list without paths or a JSON flag. Parse its
    /// documented table and keep the title intact after the status column.
    static func parseList(_ output: String) -> [AntigravityConversation] {
        var seen = Set<UUID>()
        return output.split(whereSeparator: \.isNewline).compactMap { line -> AntigravityConversation? in
            let fields = line.split(maxSplits: 6, whereSeparator: \.isWhitespace)
            guard fields.count >= 6, let id = UUID(uuidString: String(fields[0])),
                  fields[5] == "active" || fields[5] == "idle", seen.insert(id).inserted else { return nil }
            let title = fields.count == 7 ? fields[6].trimmingCharacters(in: .whitespaces) : ""
            return AntigravityConversation(id: id, title: title.isEmpty || title == "(untitled)" ? "Untitled conversation" : title,
                                           modified: "\(fields[3]) \(fields[4])", isActive: fields[5] == "active")
        }.sorted {
            if $0.modified != $1.modified { return $0.modified > $1.modified }
            return $0.id.uuidString < $1.id.uuidString
        }
    }
}

extension EditorSession {
    func startAntigravity(in directory: URL, resuming conversation: AntigravityConversation? = nil) {
        guard let executable = AntigravityCLI.executable else {
            agents.notice = "The agy command was not found."
            return
        }
        let id = conversation?.id.uuidString.lowercased()
        if let id, let existing = detachedAgents?.sessions().first(where: {
            $0.agent.kind == .agy && $0.agent.conversation == id
        }) {
            openDetachedAgent(existing)
            return
        }
        if conversation?.isActive == true {
            agents.notice = "This conversation is already open. For an agent started here, use its terminal row."
            return
        }
        let resume = id.map { " --conversation " + Self.shellQuoted($0) } ?? ""
        agents.notice = nil
        launchAgentTerminal(kind: .agy, conversation: id, name: conversation?.title ?? directory.lastPathComponent,
                            directory: directory, command: Self.shellQuoted(executable.path) + resume)
    }
}
