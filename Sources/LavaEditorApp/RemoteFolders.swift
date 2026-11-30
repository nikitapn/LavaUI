import Foundation
import LavaShell
import LavaUI
import Observation

/// A folder on another machine, as the user names it: an ssh destination
/// and a path there (docs/lavaeditor-remote.md → The editor's side).
struct RemoteFolder: Equatable, Hashable {
    /// `[user@]host`, or a `Host` alias of the user's ssh config.
    let destination: String
    /// Absolute on the host, or under its home (`~`).
    let path: String

    /// `devbox:~/project`, as scp writes it.
    var label: String { "\(destination):\(path)" }

    var name: String {
        let last = (path as NSString).lastPathComponent
        return last.isEmpty || last == "~" ? path : last
    }

    /// What the editor is started with to open it.
    var arguments: [String] { ["--remote", destination, path] }

    /// `host:/path`, `host:~/path`, `host /path`, or `host` alone for its
    /// home. Nil for what cannot be one — a local path, an empty host.
    static func parse(_ text: String) -> RemoteFolder? {
        let trimmed = text.trimmingCharacters(in: .whitespaces)
        var destination = trimmed, path = "~"
        if let space = trimmed.firstIndex(where: \.isWhitespace) {
            destination = String(trimmed[..<space])
            path = trimmed[space...].trimmingCharacters(in: .whitespaces)
        } else if let colon = trimmed.firstIndex(of: ":") {
            destination = String(trimmed[..<colon])
            let rest = String(trimmed[trimmed.index(after: colon)...])
            if !rest.isEmpty { path = rest }
        }
        guard !destination.isEmpty, !destination.hasPrefix("/"), !destination.hasPrefix("~"),
              !destination.hasPrefix("-"), path.hasPrefix("/") || path.hasPrefix("~") else { return nil }
        return RemoteFolder(destination: destination, path: path)
    }
}

/// Remote folders opened before, most recent first. Kept in the editor's
/// jump list, so the dock offers them too: an item there is the editor
/// started with `--remote <destination> <path>`, which is exactly how one
/// opens. No item has a `path`, so the dock never hides one for not being
/// on this machine.
enum RemoteFolders {
    static let sectionID = "remote-folders"
    static let limit = 10

    static func load() -> [RemoteFolder] {
        guard let section = JumpList.read(appId: "LavaEditor")?[section: sectionID] else { return [] }
        return section.items.compactMap { item in
            guard item.arguments.count == 3, item.arguments[0] == "--remote" else { return nil }
            return RemoteFolder(destination: item.arguments[1], path: item.arguments[2])
        }
    }

    @discardableResult
    static func record(_ folder: RemoteFolder) -> [RemoteFolder] {
        update { [folder] + $0.filter { $0 != folder } }
    }

    @discardableResult
    static func clear() -> [RemoteFolder] {
        update { _ in [] }
    }

    @discardableResult
    private static func update(_ change: ([RemoteFolder]) -> [RemoteFolder]) -> [RemoteFolder] {
        var updated: [RemoteFolder] = []
        JumpList.update(appId: "LavaEditor") { list in
            let current = list[section: sectionID].map { section in
                section.items.compactMap { item -> RemoteFolder? in
                    guard item.arguments.count == 3, item.arguments[0] == "--remote" else { return nil }
                    return RemoteFolder(destination: item.arguments[1], path: item.arguments[2])
                }
            } ?? []
            updated = Array(change(current).prefix(limit))
            list.set(JumpList.Section(id: sectionID, title: "Remote Folders", items: updated.map { folder in
                JumpList.Item(title: folder.name, detail: folder.label, arguments: folder.arguments)
            }))
        }
        return updated
    }
}

/// File → Open Remote Folder…: a minibuffer for `host:/path`, with the
/// recent ones under it. The folder opens in a new window — a window is
/// local or remote for its life — which is this editor started again with
/// `--remote`; the minibuffer follows that process's log until its window
/// has connected, showing the bootstrap's steps, or says why it did not.
@Observable
final class RemoteOpening {
    var query = "" {
        didSet {
            guard query != oldValue else { return }
            selection = 0
            if !isRunning { failure = nil; offerTakeOver = nil }
        }
    }
    var selection = 0
    var fieldFocused = true
    let recent: [RemoteFolder]
    /// The step the new window is at: "Checking devbox…".
    private(set) var progress: String?
    private(set) var failure: String?
    /// The folder is open on another machine: Enter again takes it over.
    private(set) var offerTakeOver: RemoteFolder?
    private(set) var isRunning = false
    @ObservationIgnored let height = CommandPalette.TallestHeight()
    @ObservationIgnored let returnFocus: NodeID?

    init(recent: [RemoteFolder], returnFocus: NodeID?) {
        self.recent = recent
        self.returnFocus = returnFocus
    }

    var matches: [RemoteFolder] {
        let needle = query.trimmingCharacters(in: .whitespaces).lowercased()
        guard !needle.isEmpty else { return recent }
        return recent.filter { $0.label.lowercased().contains(needle) }
    }

    /// What Enter opens: what was typed, once it is a whole `host:path`,
    /// else the recent folder chosen, else what was typed as a host alone
    /// (its home).
    var chosen: RemoteFolder? {
        let typed = RemoteFolder.parse(query)
        if let typed, query.contains(":") || query.contains(where: \.isWhitespace) { return typed }
        let matches = matches
        if selection < matches.count { return matches[selection] }
        return typed
    }

    func complain(_ message: String) {
        failure = message
    }

    func move(by delta: Int) {
        let count = matches.count
        guard count > 0 else { return }
        selection = max(0, min(count - 1, selection + delta))
    }

    // MARK: Running

    /// Starts this editor again on `folder`. `done` runs on the main thread
    /// once its window has connected.
    func open(_ folder: RemoteFolder, takeOver: Bool, done: @escaping () -> Void) {
        guard !isRunning else { return }
        isRunning = true
        failure = nil
        offerTakeOver = nil
        progress = "Connecting to \(folder.destination)…"
        do {
            let log = try Self.logFile(for: folder)
            let process = Process()
            process.executableURL = URL(fileURLWithPath: Self.executable)
            process.arguments = folder.arguments + (takeOver ? ["--take-over"] : [])
            var environment = ProcessInfo.processInfo.environment
            // A port is this window's: the new one would fail to take it.
            environment["LAVA_AGENT_PORT"] = nil
            process.environment = environment
            process.standardOutput = FileHandle.nullDevice
            process.standardError = try FileHandle(forWritingTo: log)
            process.standardInput = FileHandle.nullDevice
            try process.run()
            follow(process, log: log, folder: folder, done: done)
        } catch {
            isRunning = false
            progress = nil
            failure = "Could not start the editor: \(error.localizedDescription)"
        }
    }

    /// Reads the new window's log until it says it connected, or the
    /// process ends having said why not.
    private func follow(_ process: Process, log: URL, folder: RemoteFolder, done: @escaping () -> Void) {
        let model = UncheckedBox(self)
        let done = UncheckedBox(done)
        Thread.detachNewThread {
            let started = Date()
            while true {
                let lines = Self.lines(of: log)
                if lines.contains(where: { $0.hasPrefix(RemoteOpening.connectedLine) }) {
                    MainQueue.async {
                        model.value.isRunning = false
                        model.value.progress = nil
                        done.value()
                    }
                    return
                }
                if !process.isRunning {
                    let said = lines.last(where: { $0.hasPrefix("LavaEditor: ") && !$0.hasPrefix("LavaEditor: Checking")
                        && !$0.hasPrefix("LavaEditor: Copying") && !$0.hasPrefix("LavaEditor: Starting") })
                        .map { String($0.dropFirst("LavaEditor: ".count)) }
                        ?? "The editor for \(folder.label) exited (status \(process.terminationStatus))."
                    MainQueue.async {
                        let opening = model.value
                        opening.isRunning = false
                        opening.progress = nil
                        if said.contains("--take-over") {
                            let holder = said.components(separatedBy: " is open on ").last?
                                .components(separatedBy: ";").first ?? "another machine"
                            opening.failure = "\(folder.path) is open on \(holder). Press Enter to take it over."
                            opening.offerTakeOver = folder
                        } else {
                            opening.failure = said
                        }
                    }
                    return
                }
                if let step = lines.last(where: { $0.hasPrefix("LavaEditor: ") }) {
                    let text = String(step.dropFirst("LavaEditor: ".count))
                    MainQueue.async { model.value.progress = text }
                }
                // The bootstrap copies a binary over ssh, which on a slow
                // link takes a while; nothing here waits on it but the user.
                if Date().timeIntervalSince(started) > 600 { return }
                Thread.sleep(forTimeInterval: 0.1)
            }
        }
    }

    /// What `RemoteLaunch` prints once the window has its folder.
    static let connectedLine = "LavaEditor: Connected to "

    private static var executable: String {
        (try? FileManager.default.destinationOfSymbolicLink(atPath: "/proc/self/exe")) ?? CommandLine.arguments[0]
    }

    /// `$XDG_CACHE_HOME/lavaeditor/remote/<destination>.log`, emptied: the
    /// new window's stderr, which is also where to look when it misbehaves.
    private static func logFile(for folder: RemoteFolder) throws -> URL {
        let environment = ProcessInfo.processInfo.environment
        let cache = environment["XDG_CACHE_HOME"].flatMap { $0.isEmpty ? nil : $0 }
            ?? NSHomeDirectory() + "/.cache"
        let folderURL = URL(fileURLWithPath: cache).appendingPathComponent("lavaeditor/remote")
        try FileManager.default.createDirectory(at: folderURL, withIntermediateDirectories: true)
        let name = String(folder.destination.map { $0.isLetter || $0.isNumber || "-_.@".contains($0) ? $0 : "_" })
        let url = folderURL.appendingPathComponent(name + ".log")
        try Data().write(to: url)
        return url
    }

    private static func lines(of log: URL) -> [String] {
        guard let data = try? Data(contentsOf: log) else { return [] }
        return String(decoding: data, as: UTF8.self).split(separator: "\n").map(String.init)
    }
}

private final class UncheckedBox<T>: @unchecked Sendable {
    let value: T
    init(_ value: T) { self.value = value }
}

extension EditorSession {
    func openRemoteFolderPrompt() {
        guard remoteOpening == nil else { return }
        if commandPalette != nil { closeCommandPalette() }
        remoteOpening = RemoteOpening(recent: RemoteFolders.load(), returnFocus: FocusManager.focusedID)
    }

    func closeRemoteFolderPrompt() {
        guard let opening = remoteOpening else { return }
        remoteOpening = nil
        if let id = opening.returnFocus, FocusManager.refocus(id) { return }
        controller.focus()
    }

    /// Enter in the prompt.
    func openChosenRemoteFolder() {
        guard let opening = remoteOpening, !opening.isRunning else { return }
        if let folder = opening.offerTakeOver {
            openRemoteFolder(folder, takeOver: true)
            return
        }
        guard let folder = opening.chosen else {
            opening.complain("Type an ssh destination and a folder there: devbox:~/project")
            return
        }
        openRemoteFolder(folder, takeOver: false)
    }

    /// In a new window, with the prompt showing its progress — opened if it
    /// was not, as from File → Open Recent Remote Folder.
    func openRemoteFolder(_ folder: RemoteFolder, takeOver: Bool = false) {
        if remoteOpening == nil { openRemoteFolderPrompt() }
        guard let opening = remoteOpening else { return }
        opening.open(folder, takeOver: takeOver) { [weak self] in
            guard let self, self.remoteOpening === opening else { return }
            self.closeRemoteFolderPrompt()
            self.notice = "Opened \(folder.label) in a new window."
        }
    }
}
