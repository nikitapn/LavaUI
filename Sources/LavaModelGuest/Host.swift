@_exported import LavaBinaryCoding
@_exported import LavaExtensionProtocol
@_exported import LavaJSONRPC
@_exported import LavaJSONStream

/// One event arriving on a model's view↔model channel (ADR 004).
public enum ModelChannelEvent: Equatable, Sendable {
    /// One whole message sent by the paired view.
    case message([UInt8])
    /// The view attached (or reattached after a reconnect): resend a fresh snapshot.
    case reset
}

/// What a model sets for a language server in its workspace
/// (`ModelEditor.configureServer`), applied over the server's configuration
/// after the user's and the folder's settings.
public struct ServerOverlay: Equatable, Sendable {
    /// Appended to the server's command: `--compile-commands-dir=…` for
    /// clangd, say. A change to these restarts the server.
    public var arguments: [String]
    /// Merged over the server's, objects key by key. A change restarts it.
    public var initializationOptions: JSONValue?
    /// Merged over the server's, objects key by key. A change is sent to
    /// the running server (`workspace/didChangeConfiguration`), with no
    /// restart.
    public var settings: JSONValue?

    public init(arguments: [String] = [], initializationOptions: JSONValue? = nil, settings: JSONValue? = nil) {
        self.arguments = arguments
        self.initializationOptions = initializationOptions
        self.settings = settings
    }

    /// The JSON the editor reads.
    public var encoded: [UInt8] {
        var fields: [String: JSONValue] = ["arguments": .array(arguments.map(JSONValue.string))]
        if let initializationOptions { fields["initializationOptions"] = initializationOptions }
        if let settings { fields["settings"] = settings }
        return JSONValue.object(fields).serialized()
    }
}

#if os(WASI)
import CLavaModelHost

/// The guest model's side of the workspace host's capabilities (ADR 004):
/// workspace root, non-blocking child processes, timers, log, and the single
/// view↔model channel.
public enum ModelHost {
    public static func log(_ message: String) {
        var bytes = Array(message.utf8)
        bytes.withUnsafeMutableBytes { lava_model_log($0.baseAddress, UInt32($0.count)) }
    }

    /// The workspace folder on the host machine (local or remote).
    public static var workspaceRoot: String {
        var capacity = 256
        while true {
            var out = [UInt8](repeating: 0, count: capacity)
            let length = out.withUnsafeMutableBytes { lava_model_workspace_root($0.baseAddress, UInt32($0.count)) }
            guard length >= 0 else { return "" }
            if Int(length) > capacity {
                capacity = Int(length)
                continue
            }
            return String(decoding: out.prefix(Int(length)), as: UTF8.self)
        }
    }

    /// The environment a process started by the model inherits, on the
    /// model's machine — the remote host's for a remote folder, whose `PATH`
    /// may not be the editor's.
    public static var environment: [String: String] {
        var capacity = 16 << 10
        while true {
            var out = [UInt8](repeating: 0, count: capacity)
            let length = out.withUnsafeMutableBytes { lava_model_environment($0.baseAddress, UInt32($0.count)) }
            guard length >= 0 else { return [:] }
            if Int(length) > capacity {
                capacity = Int(length)
                continue
            }
            var result: [String: String] = [:]
            for entry in out.prefix(Int(length)).split(separator: 0) {
                guard let equals = entry.firstIndex(of: UInt8(ascii: "=")) else { continue }
                result[String(decoding: entry[entry.startIndex..<equals], as: UTF8.self)] =
                    String(decoding: entry[(equals + 1)...], as: UTF8.self)
            }
            return result
        }
    }

    /// Entry point for `lava_start`: installs the host-driven Swift concurrency
    /// executor and starts `body` as the root task.
    public static func start(_ body: @escaping @Sendable () async -> Void) {
        ModelHostExecutor.shared.install()
        Task {
            await body()
            lava_model_finish(0)
        }
        ModelHostExecutor.shared.drain()
    }

    /// Entry point returning an explicit exit status (useful for standalone test models).
    public static func start(_ body: @escaping @Sendable () async -> Int32) {
        ModelHostExecutor.shared.install()
        Task {
            let status = await body()
            lava_model_finish(status)
        }
        ModelHostExecutor.shared.drain()
    }

    // MARK: Events

    enum EventKind: Int32 {
        case stdout = 1
        case stderr = 2
        case exited = 3
        case writable = 4
        case timer = 5
        case channelMessage = 6
        case channelReset = 7
        case fileRead = 8
        case fileWritten = 9
        case fileListed = 10
        case invoke = 11
        case fileStatus = 12
        case fileChanged = 13
    }

    nonisolated(unsafe) static var processes: [Int32: HostProcess] = [:]

    static func deliver(kind: Int32, handle: Int32, value: Int64, bytes: [UInt8]) {
        switch EventKind(rawValue: kind) {
        case .stdout: processes[handle]?.received(bytes, error: false)
        case .stderr: processes[handle]?.received(bytes, error: true)
        case .exited: processes.removeValue(forKey: handle)?.exited(Int32(truncatingIfNeeded: value))
        case .writable: processes[handle]?.becameWritable()
        case .timer: ModelHostExecutor.shared.wake(timer: handle)
        case .channelMessage: ModelChannel.deliver(.message(bytes))
        case .channelReset: ModelChannel.deliver(.reset)
        case .fileRead, .fileWritten, .fileListed, .fileStatus: HostFiles.answer(handle, status: value, bytes: bytes)
        case .invoke: EditorCommands.received(handle, bytes)
        case .fileChanged: HostWatch.received(handle, bytes)
        case nil: log("model: unknown event \(kind)")
        }
        ModelHostExecutor.shared.drain()
    }
}

/// The model's end of the single ordered view↔model channel (ADR 004).
public enum ModelChannel {
    nonisolated(unsafe) private static var pair: (
        stream: AsyncStream<ModelChannelEvent>,
        continuation: AsyncStream<ModelChannelEvent>.Continuation
    ) = AsyncStream.makeStream(of: ModelChannelEvent.self, bufferingPolicy: .unbounded)

    /// Incoming messages and reset notifications from the paired view.
    public static var events: AsyncStream<ModelChannelEvent> { pair.stream }

    /// Sends one whole message to the paired view. Returns true when accepted.
    @discardableResult
    public static func send(_ bytes: [UInt8]) -> Bool {
        var bytes = bytes
        let status = bytes.withUnsafeMutableBytes {
            lava_model_channel_send($0.baseAddress, UInt32($0.count))
        }
        return status == 0
    }

    /// Encodes `value` with `BinaryEncoder` and sends it to the paired view.
    @discardableResult
    public static func send<T: Encodable>(_ value: T) throws -> Bool {
        send(try BinaryEncoder().encode(value))
    }

    static func deliver(_ event: ModelChannelEvent) {
        pair.continuation.yield(event)
    }
}

/// What the editor showing this model's view is asked to do. Each returns
/// false when refused: a path outside the workspace or not a file, too many
/// asked too fast, or no editor to ask (a model run on its own).
public enum ModelEditor {
    /// Opens `path` (absolute, or relative to the workspace root) in a tab,
    /// at `line` and `column`, one-based; 0 leaves the tab's caret.
    @discardableResult
    public static func openFile(_ path: String, line: Int = 0, column: Int = 0) -> Bool {
        var bytes = Array(path.utf8)
        return bytes.withUnsafeMutableBytes {
            lava_model_open_file($0.baseAddress, UInt32($0.count), UInt32(clamping: line), UInt32(clamping: column))
        } == 0
    }

    /// Configures a language server for this workspace, or takes this
    /// extension's configuration away with nil. The server need not be the
    /// extension's own — clangd, sourcekit-lsp — but the manifest must name
    /// it in `configuresServers`; the editor says in the Extension Log when
    /// it does not. A server the user disabled stays disabled. Nothing is
    /// written to the settings files: the overlay lasts while the folder is
    /// open, so set it again when the model starts.
    @discardableResult
    public static func configureServer(_ server: String, _ overlay: ServerOverlay?) -> Bool {
        var name = Array(server.utf8)
        var bytes = overlay?.encoded ?? []
        return name.withUnsafeMutableBytes { name in
            bytes.withUnsafeMutableBytes { bytes in
                lava_model_configure_server(name.baseAddress, UInt32(name.count), bytes.baseAddress, UInt32(bytes.count))
            }
        } == 0
    }

    nonisolated(unsafe) private static var prompts: [Int32: CheckedContinuation<String?, Never>] = [:]
    nonisolated(unsafe) private static var nextPrompt: Int32 = 1

    /// Asks the user to pick one of `items` in the editor's palette, where
    /// typing narrows them as it narrows commands. The picked row's id, or
    /// nil when the user dismissed it.
    ///
    /// Only while the model answers something the user did — a command, a
    /// line action, a section's action — or just after its view sent it a
    /// message: a question nobody asked for is refused, and nil comes back
    /// at once. One question at a time per window.
    public static func pick(_ items: [PickItem], title: String = "", placeholder: String = "") async -> String? {
        await ask(PromptRequest(id: 0, kind: .pick, title: title, placeholder: placeholder,
                                items: Array(items.prefix(PromptRequest.maximumItems))))
    }

    /// Asks the user for a line of text in the editor's palette, starting
    /// as `value`. The text, or nil when the user dismissed it. Allowed when
    /// `pick` is.
    public static func input(title: String = "", placeholder: String = "", value: String = "") async -> String? {
        await ask(PromptRequest(id: 0, kind: .input, title: title, placeholder: placeholder, value: value))
    }

    private static func ask(_ request: PromptRequest) async -> String? {
        var request = request
        request.id = nextPrompt
        nextPrompt = nextPrompt == Int32.max ? 1 : nextPrompt + 1
        guard var bytes = try? BinaryEncoder().encode(request) else { return nil }
        let sent = bytes.withUnsafeMutableBytes { lava_model_prompt($0.baseAddress, UInt32($0.count)) } == 0
        guard sent else { return nil }
        return await withCheckedContinuation { prompts[request.id] = $0 }
    }

    static func answered(_ id: Int32, _ value: String?) {
        prompts.removeValue(forKey: id)?.resume(returning: value)
    }

    /// A line for the editor's notice bar; cut to 1000 bytes.
    @discardableResult
    public static func showNotice(_ text: String) -> Bool {
        var bytes = Array(text.utf8.prefix(1000))
        while !bytes.isEmpty, String(validating: bytes, as: UTF8.self) == nil { bytes.removeLast() }
        return bytes.withUnsafeMutableBytes { lava_model_show_notice($0.baseAddress, UInt32($0.count)) } == 0
    }
}

/// The model's side of the extension kinds that run on a model rather than
/// a native library — `command`, `selectionEdit`, `documentActions` (ADR
/// 004). The editor starts one instance of the model per extension for them
/// and asks it things; each answer goes back once, whenever it is ready.
///
/// ```swift
/// @_cdecl("lava_start") func start() {
///     ModelHost.start {
///         await EditorCommands.serve { invocation in
///             switch invocation {
///             case .selectionEdit(_, let selection):
///                 return InvocationResult(edits: [TextEdit(start: selection.start, end: selection.end,
///                                                          text: selection.text.uppercased())])
///             default:
///                 return InvocationResult(error: "not handled")
///             }
///         }
///     }
/// }
/// ```
public enum EditorCommands {
    nonisolated(unsafe) private static var pair: (
        stream: AsyncStream<(Int32, EditorInvocation)>,
        continuation: AsyncStream<(Int32, EditorInvocation)>.Continuation
    ) = AsyncStream.makeStream(of: (Int32, EditorInvocation).self, bufferingPolicy: .unbounded)

    /// Answers every invocation with `handler`, each in a task of its own,
    /// so a long one does not hold up the next. A thrown error is the
    /// answer's `error`. Does not return.
    public static func serve(_ handler: @escaping @Sendable (EditorInvocation) async throws -> InvocationResult) async {
        for await (id, invocation) in pair.stream {
            Task {
                let result: InvocationResult
                do { result = try await handler(invocation) } catch { result = InvocationResult(error: "\(error)") }
                reply(id, result)
            }
        }
    }

    /// Tells the editor a `sidebarSection`'s rows changed, so it asks for
    /// them again: `itemID`'s, or the whole section's (every opened row
    /// with it) for nil. Rows not shown are not asked for.
    @discardableResult
    public static func sectionChanged(_ commandID: String, itemID: String? = nil) -> Bool {
        (try? ModelChannel.send(ModelNotice.sectionChanged(commandID: commandID, itemID: itemID))) ?? false
    }

    /// Tells the editor a `fileDecorations` extension's marks changed, so it
    /// asks for them again — a language server's diagnostics arriving, say.
    @discardableResult
    public static func decorationsChanged(_ commandID: String) -> Bool {
        (try? ModelChannel.send(ModelNotice.decorationsChanged(commandID: commandID))) ?? false
    }

    static func received(_ id: Int32, _ bytes: [UInt8]) {
        guard let invocation = try? BinaryDecoder().decode(EditorInvocation.self, from: bytes) else {
            reply(id, InvocationResult(error: "The model could not read the editor's request."))
            return
        }
        if case .promptAnswer(let prompt, let value) = invocation {
            reply(id, InvocationResult())
            ModelEditor.answered(prompt, value)
            return
        }
        if case .settings(let values) = invocation {
            reply(id, InvocationResult())
            ModelSettings.receive(values)
            return
        }
        if case .languageServer(let name, let session, let event) = invocation {
            // In order, here: a handler task per invocation would not keep it.
            reply(id, InvocationResult())
            EditorLanguageServers.router.receive(name: name, session: session, event: event)
            return
        }
        pair.continuation.yield((id, invocation))
    }

    private static func reply(_ id: Int32, _ result: InvocationResult) {
        guard var bytes = try? BinaryEncoder().encode(result) else { return }
        _ = bytes.withUnsafeMutableBytes { lava_model_invocation_reply(id, $0.baseAddress, UInt32($0.count)) }
    }
}

/// An output channel of the extension's in the editor's Output panel: a
/// build's log, a server's. Text is sent in batches, every 100 ms at most,
/// so a tool that prints thousands of lines a second costs a few messages.
///
/// ```swift
/// let log = ModelOutput.channel("Build")
/// log.clear()
/// log.show()                       // the panel, on this channel
/// for await chunk in process.output { log.append(chunk) }
/// ```
///
/// From the model that serves the extension's commands and sections: a
/// view's model talks to its view.
public struct OutputChannel: Sendable {
    public let name: String

    /// Adds text, as it comes: a line may arrive in pieces.
    public func append(_ text: String) { ModelOutput.add(name, text) }
    public func append(_ bytes: [UInt8]) { ModelOutput.add(name, String(decoding: bytes, as: UTF8.self)) }
    public func appendLine(_ line: String) { ModelOutput.add(name, line + "\n") }
    /// Empties it; what was appended before and not yet sent is dropped.
    public func clear() { ModelOutput.send(name, text: "", clear: true, show: false, dropPending: true) }
    /// Brings the Output panel up on it. The editor does only while the
    /// user has just asked the extension for something — a command, a
    /// section's action — not on its own.
    public func show() { ModelOutput.send(name, text: "", clear: false, show: true, dropPending: false) }
}

public enum ModelOutput {
    public static func channel(_ name: String) -> OutputChannel { OutputChannel(name: name) }

    nonisolated(unsafe) private static var pending: [String: String] = [:]
    nonisolated(unsafe) private static var order: [String] = []
    nonisolated(unsafe) private static var scheduled = false
    /// Under the channel's 4 MiB a message, with room for the encoding.
    static let maximumText = 1 << 20

    static func add(_ name: String, _ text: String) {
        guard !text.isEmpty else { return }
        if pending[name] == nil { order.append(name) }
        pending[name, default: ""] += text
        if pending[name]!.utf8.count >= maximumText { flush(name) }
        guard !scheduled else { return }
        scheduled = true
        Task {
            try? await Task.sleep(for: .milliseconds(100))
            scheduled = false
            for name in order { flush(name) }
        }
    }

    static func send(_ name: String, text: String, clear: Bool, show: Bool, dropPending: Bool) {
        if dropPending { pending[name] = nil; order.removeAll { $0 == name } } else { flush(name) }
        _ = try? ModelChannel.send(ModelNotice.output(channel: name, text: text, clear: clear, show: show))
    }

    private static func flush(_ name: String) {
        guard var text = pending.removeValue(forKey: name) else { return }
        order.removeAll { $0 == name }
        while !text.isEmpty {
            var cut = text.utf8.count <= maximumText ? text.endIndex
                : text.utf8.index(text.utf8.startIndex, offsetBy: maximumText)
            while cut != text.endIndex, !text.unicodeScalars.indices.contains(cut) { cut = text.utf8.index(before: cut) }
            let piece = String(text[..<cut])
            text = String(text[cut...])
            _ = try? ModelChannel.send(ModelNotice.output(channel: name, text: piece, clear: false, show: false))
        }
    }
}

/// The extension's settings, as its manifest declares them (`"settings"`),
/// resolved by the editor from the user's and the folder's settings files
/// — `"extensions": {"<id>": {"<key>": …}}` — with defaults filled in and
/// values of the wrong type replaced by them. For a remote folder too: the
/// editor resolves them where the files are and sends them over.
///
/// They arrive just after the model starts, and again whenever one changes;
/// `ready()` waits for the first.
///
/// ```swift
/// await ModelSettings.ready()
/// let config = ModelSettings.value("config").string
/// for await changed in ModelSettings.changes() where changed.contains("config") { reload() }
/// ```
public enum ModelSettings {
    /// Which settings file `set` writes.
    public enum File: UInt8, Sendable {
        /// `.lava/settings.json` in the open folder.
        case folder = 0
        /// The user's `editor.json`.
        case user = 1
    }

    nonisolated(unsafe) private static var values: [String: JSONValue] = [:]
    nonisolated(unsafe) private static var received = false
    nonisolated(unsafe) private static var waiting: [CheckedContinuation<Void, Never>] = []
    nonisolated(unsafe) private static var listeners: [Int: AsyncStream<Set<String>>.Continuation] = [:]
    nonisolated(unsafe) private static var nextListener = 0

    /// Every setting, by key.
    public static var all: [String: JSONValue] { values }

    /// One setting; `.null` for a key the manifest does not declare, or
    /// before the first delivery.
    public static func value(_ key: String) -> JSONValue { values[key] ?? .null }

    /// One setting decoded as `type`.
    public static func decode<T: Decodable>(_ key: String, as type: T.Type) throws -> T {
        try JSONValueDecoder().decode(type, from: value(key))
    }

    /// Whether the editor has sent them yet.
    public static var isReady: Bool { received }

    /// Returns once the editor has sent them: at once after the first time.
    public static func ready() async {
        guard !received else { return }
        await withCheckedContinuation { waiting.append($0) }
    }

    /// The keys that changed, each time any do; the first delivery lists
    /// every key. Each call is a stream of its own.
    public static func changes() -> AsyncStream<Set<String>> {
        let (stream, continuation) = AsyncStream.makeStream(of: Set<String>.self, bufferingPolicy: .unbounded)
        let id = nextListener
        nextListener += 1
        listeners[id] = continuation
        continuation.onTermination = { _ in listeners[id] = nil }
        return stream
    }

    /// Writes one setting to a settings file, or removes it with nil. The
    /// editor checks it against the manifest — a key it declares, a value of
    /// its type, a file its `scope` allows — writes the file, and the new
    /// value comes back as a change. False when refused at once (too many
    /// requests too fast); the editor logs anything it refuses after.
    @discardableResult
    public static func set(_ key: String, _ value: JSONValue?, in file: File = .folder) -> Bool {
        var name = Array(key.utf8)
        var bytes = value?.serialized() ?? []
        return name.withUnsafeMutableBytes { name in
            bytes.withUnsafeMutableBytes { bytes in
                lava_model_settings_set(name.baseAddress, UInt32(name.count), bytes.baseAddress, UInt32(bytes.count),
                                        UInt32(file.rawValue))
            }
        } == 0
    }

    static func receive(_ bytes: [UInt8]) {
        guard case .object(let fields)? = JSONValue.parse(bytes) else { return }
        let first = !received
        let changed = first ? Set(fields.keys).union(values.keys)
            : Set(fields.keys.filter { fields[$0] != values[$0] }).union(values.keys.filter { fields[$0] == nil })
        values = fields
        received = true
        for continuation in waiting { continuation.resume() }
        waiting.removeAll()
        guard !changed.isEmpty else { return }
        for listener in listeners.values { listener.yield(changed) }
    }
}

/// A file call that failed: `code` is the errno (`EPERM` for a path outside
/// the workspace, `ENOENT`, `EFBIG` over 16 MiB, …), or -1 when the host
/// refused it at once.
public struct HostFileError: Error, Equatable, Sendable {
    public let code: Int32

    /// A ranged read whose file no longer has the status it was asked to
    /// have: rewritten or replaced since it was looked at.
    public var isStale: Bool { code == FileStatus.staleErrno }
}

/// The workspace's files, on the machine the model runs on. Paths are
/// absolute or relative to `ModelHost.workspaceRoot`, and stay inside it.
/// What is on disk — not the editor's unsaved edits.
public enum HostFiles {
    nonisolated(unsafe) private static var waiting: [Int32: CheckedContinuation<[UInt8], Error>] = [:]

    public static func read(_ path: String) async throws -> [UInt8] {
        try await request { lava_model_file_read($0, $1) }(path)
    }

    /// The file as UTF-8 text; invalid bytes are replaced.
    public static func readText(_ path: String) async throws -> String {
        String(decoding: try await read(path), as: UTF8.self)
    }

    /// Replaces the file whole; its folder must exist.
    public static func write(_ path: String, _ bytes: [UInt8]) async throws {
        var data = bytes
        _ = try await request { path, length in
            data.withUnsafeMutableBytes { lava_model_file_write(path, length, $0.baseAddress, UInt32($0.count)) }
        }(path)
    }

    public static func write(_ path: String, text: String) async throws {
        try await write(path, Array(text.utf8))
    }

    /// A folder's entries, sorted; a folder's name ends in "/".
    public static func list(_ path: String = ".") async throws -> [String] {
        let bytes = try await request { lava_model_file_list($0, $1) }(path)
        return bytes.isEmpty ? [] : bytes.split(separator: 0, omittingEmptySubsequences: false)
            .map { String(decoding: $0, as: UTF8.self) }
    }

    /// The most bytes one read returns: a whole `read`, or one `read(_:offset:length:)`.
    public static let maximumReadBytes = 16 << 20

    /// Kind, size, modification time and identity, links followed. Cheap:
    /// what to call before deciding whether to read a file again.
    public static func stat(_ path: String) async throws -> FileStatus {
        let bytes = try await request { lava_model_file_stat($0, $1) }(path)
        guard let status = FileStatus(encoded: bytes) else { throw HostFileError(code: -1) }
        return status
    }

    /// At most `length` bytes from `offset`, fewer at the end of the file,
    /// none past it — of a file of any size. With `expecting`, throws an
    /// error whose `isStale` is true when the file no longer has that
    /// status, so pieces of two versions are never mixed.
    public static func read(_ path: String, offset: UInt64, length: Int,
                            expecting: FileStatus? = nil) async throws -> [UInt8] {
        guard length >= 0, length <= maximumReadBytes else { throw HostFileError(code: -1) }
        var expected = expecting?.encoded ?? []
        return try await request { path, pathLength in
            expected.withUnsafeMutableBytes {
                lava_model_file_read_range(path, pathLength, offset, UInt32(length), $0.baseAddress, UInt32($0.count))
            }
        }(path)
    }

    /// A folder's entries with their status, sorted by name; names have no
    /// trailing "/". One request rather than a `stat` per entry.
    public static func listWithStatus(_ path: String = ".") async throws -> [FileListEntry] {
        let bytes = try await request { lava_model_file_list_status($0, $1) }(path)
        guard let entries = FileListEntry.decode(bytes) else { throw HostFileError(code: -1) }
        return entries
    }

    /// The file in pieces of `chunkSize` bytes, in order, one read ahead of
    /// the reader and no more: reading a 100 MB file this way never holds
    /// more than two pieces. Every piece is read against the status the file
    /// had at the start; if a build rewrites it meanwhile, the next piece
    /// throws an error whose `isStale` is true and the reader starts over.
    public static func chunks(_ path: String, chunkSize: Int = 1 << 20) -> HostFileChunks {
        HostFileChunks(path: path, chunkSize: min(max(chunkSize, 4096), maximumReadBytes))
    }

    /// Watches files and folders inside the workspace and reports their
    /// changes in batches. A folder is watched one level deep, or every
    /// level when `recursive`; `matching` (`fnmatch` patterns on a name,
    /// such as `"*.json"`) filters what is reported in watched folders. A
    /// file is watched through its folder, so a build that renames a new
    /// file over it is seen, and a file that does not exist yet may be
    /// watched as long as its folder does. A batch goes `latency` after its
    /// first change.
    ///
    /// A model may hold 32 watches, covering 256 folders together; a
    /// recursive watch counts every folder under it. Throws a
    /// `HostFileError`: `EPERM` or `ENOENT` for a path outside the
    /// workspace or under a missing folder, `EMFILE` or `ENOSPC` past those
    /// limits.
    public static func watch(_ paths: [String], recursive: Bool = false, matching: [String] = [],
                             latency: Duration = .milliseconds(200)) throws -> HostWatch {
        var rawPaths = Array(paths.joined(separator: "\0").utf8)
        var rawGlobs = Array(matching.joined(separator: "\0").utf8)
        let milliseconds = latency.components.seconds * 1000 + latency.components.attoseconds / 1_000_000_000_000_000
        let handle = rawPaths.withUnsafeMutableBytes { paths in
            rawGlobs.withUnsafeMutableBytes { globs in
                lava_model_watch_start(paths.baseAddress, UInt32(paths.count), recursive ? 1 : 0,
                                       globs.baseAddress, UInt32(globs.count),
                                       UInt32(clamping: max(0, milliseconds)))
            }
        }
        guard handle > 0 else { throw HostFileError(code: -handle) }
        return HostWatch.register(handle)
    }

    /// Reads a JSON file of any size through `chunks`, reporting it to
    /// `handle` as `JSONStreamParser` events with their nesting level. Each
    /// piece is parsed in a call of its own, so a large file does not run
    /// into the model's per-call deadline. Throws a `JSONStreamError` for a
    /// file that is not JSON, and a stale `HostFileError` when the file is
    /// replaced while it is read: start again then, with what was built so
    /// far thrown away.
    ///
    /// ```swift
    /// // Each entry of a compile database, whole, one at a time.
    /// try await HostFiles.readJSON("build/compile_commands.json") { event, depth in
    ///     if event == .beginObject, depth == 2 { return .collect }
    ///     if case .value(let entry) = event { index(entry) }
    ///     return .proceed
    /// }
    /// ```
    public static func readJSON(_ path: String, chunkSize: Int = 1 << 20,
                                _ handle: (JSONStreamEvent, Int) throws -> JSONStreamParser.Control) async throws {
        var parser = JSONStreamParser()
        for try await piece in chunks(path, chunkSize: chunkSize) {
            try parser.feed(piece, handle)
        }
        try parser.finish(handle)
    }

    private static func request(
        _ call: @escaping (UnsafeMutableRawPointer?, UInt32) -> Int32
    ) -> (String) async throws -> [UInt8] {
        { path in
            var bytes = Array(path.utf8)
            let id = bytes.withUnsafeMutableBytes { call($0.baseAddress, UInt32($0.count)) }
            guard id >= 0 else { throw HostFileError(code: -1) }
            return try await withCheckedThrowingContinuation { waiting[id] = $0 }
        }
    }

    static func answer(_ id: Int32, status: Int64, bytes: [UInt8]) {
        guard let continuation = waiting.removeValue(forKey: id) else { return }
        if status < 0 {
            continuation.resume(throwing: HostFileError(code: Int32(truncatingIfNeeded: -status)))
        } else {
            continuation.resume(returning: bytes)
        }
    }
}

/// A `HostFiles.watch`: its changes, a batch at a time, until `stop`.
///
/// Changes are folded together within a batch: a file made and removed
/// again is not reported, one removed and made again is `modified`. An
/// `overflow` change means some were lost; look again at what matters.
/// Paths are absolute, with links resolved.
public final class HostWatch: @unchecked Sendable {
    public let changes: AsyncStream<[FileChange]>
    private let continuation: AsyncStream<[FileChange]>.Continuation
    private let handle: Int32

    nonisolated(unsafe) private static var live: [Int32: HostWatch] = [:]

    private init(handle: Int32) {
        self.handle = handle
        (changes, continuation) = AsyncStream.makeStream(of: [FileChange].self, bufferingPolicy: .unbounded)
    }

    static func register(_ handle: Int32) -> HostWatch {
        let watch = HostWatch(handle: handle)
        live[handle] = watch
        return watch
    }

    static func received(_ handle: Int32, _ bytes: [UInt8]) {
        guard let watch = live[handle], let batch = FileChange.decode(bytes) else { return }
        watch.continuation.yield(batch)
    }

    /// Stops watching and ends `changes`. A watch the model no longer
    /// references keeps running until this is called: it is the model's
    /// to end, like a process.
    public func stop() {
        guard Self.live.removeValue(forKey: handle) != nil else { return }
        lava_model_watch_stop(handle)
        continuation.finish()
    }
}

/// `HostFiles.chunks(path)`: a file in order, a piece at a time.
///
/// An `AsyncSequence` rather than a stream fed by a task: a task would read
/// as fast as the host answers and buffer whatever the reader had not got
/// to yet, which for a 20 MB compile database is all of it. Here the next
/// piece is asked for only when one is handed out.
public struct HostFileChunks: AsyncSequence, Sendable {
    public typealias Element = [UInt8]
    let path: String
    let chunkSize: Int

    public struct AsyncIterator: AsyncIteratorProtocol {
        let path: String
        let chunkSize: Int
        var status: FileStatus?
        var offset: UInt64 = 0
        var pending: Task<[UInt8], Error>?
        var done = false

        public mutating func next() async throws -> [UInt8]? {
            guard !done else { return nil }
            do {
                if status == nil {
                    let found = try await HostFiles.stat(path)
                    guard found.kind == .file else { throw HostFileError(code: 21) }   // EISDIR
                    status = found
                    pending = request(at: 0)
                }
                guard let current = pending else {
                    done = true
                    return nil
                }
                let piece = try await current.value
                offset += UInt64(piece.count)
                pending = piece.isEmpty ? nil : request(at: offset)
                if piece.isEmpty {
                    done = true
                    return nil
                }
                return piece
            } catch {
                done = true
                pending?.cancel()
                pending = nil
                throw error
            }
        }

        /// The piece at `offset`, started now so it is on its way while the
        /// reader works on the one before; nil past the end.
        private func request(at offset: UInt64) -> Task<[UInt8], Error>? {
            guard let status, offset < status.size else { return nil }
            let (path, length) = (path, chunkSize)
            return Task { try await HostFiles.read(path, offset: offset, length: length, expecting: status) }
        }
    }

    public func makeAsyncIterator() -> AsyncIterator {
        AsyncIterator(path: path, chunkSize: chunkSize)
    }
}

public struct ProcessGone: Error, Sendable {}

/// A process that could not be started: `code` is the errno — `EINVAL` for
/// an empty argv or a bad variable name, `EPERM`, `ENOENT` or `ENOTDIR` for
/// the folder, `EAGAIN` past the model's process limit.
public struct ProcessStartError: Error, Equatable, Sendable {
    public let code: Int32
}

/// A native child process run by the host in `ModelHost.workspaceRoot`.
public final class HostProcess: @unchecked Sendable {
    public let handle: Int32
    public let output: AsyncStream<[UInt8]>
    public let errors: AsyncStream<[UInt8]>
    private let outputSink: AsyncStream<[UInt8]>.Continuation
    private let errorSink: AsyncStream<[UInt8]>.Continuation
    private var status: Int32?
    private var exitWaiters: [CheckedContinuation<Int32, Never>] = []
    private var writeWaiters: [CheckedContinuation<Void, Never>] = []

    private init(handle: Int32) {
        self.handle = handle
        (output, outputSink) = AsyncStream.makeStream(of: [UInt8].self, bufferingPolicy: .unbounded)
        (errors, errorSink) = AsyncStream.makeStream(of: [UInt8].self, bufferingPolicy: .unbounded)
    }

    public static func start(_ argv: [String]) throws -> HostProcess {
        var bytes = Array(argv.joined(separator: "\0").utf8)
        let handle = bytes.withUnsafeMutableBytes { lava_model_process_start($0.baseAddress, UInt32($0.count)) }
        guard handle >= 0 else { throw ProcessGone() }
        let process = HostProcess(handle: handle)
        ModelHost.processes[handle] = process
        return process
    }

    /// Starts a process in `directory` — inside the workspace, relative to
    /// its root or absolute; the root when nil — with `environment` applied
    /// over the one it would inherit (`ModelHost.environment`), or over an
    /// empty one when `inheritEnvironment` is false. A nil value removes the
    /// variable. `argv[0]` is found on the resulting `PATH`; there is no
    /// shell. Throws a `ProcessStartError`.
    ///
    /// ```swift
    /// let build = try HostProcess.start(["ninja", "-C", "out/debug", "all"],
    ///                                   environment: ["NINJA_STATUS": "[%f/%t] ", "MAKEFLAGS": nil])
    /// ```
    public static func start(_ argv: [String], directory: String? = nil, environment: [String: String?] = [:],
                             inheritEnvironment: Bool = true) throws -> HostProcess {
        guard !argv.isEmpty else { throw ProcessStartError(code: 22) }   // EINVAL
        for name in environment.keys where name.isEmpty || name.utf8.contains(UInt8(ascii: "=")) || name.utf8.contains(0) {
            throw ProcessStartError(code: 22)
        }
        var rawArgv = Array(argv.joined(separator: "\0").utf8)
        var rawDirectory = Array((directory ?? "").utf8)
        var rawEnvironment = Array(environment.sorted { $0.key < $1.key }
            .map { name, value in value.map { name + "=" + $0 } ?? name }
            .joined(separator: "\0").utf8)
        let handle = rawArgv.withUnsafeMutableBytes { argv in
            rawDirectory.withUnsafeMutableBytes { directory in
                rawEnvironment.withUnsafeMutableBytes { environment in
                    lava_model_process_start_ex(argv.baseAddress, UInt32(argv.count),
                                                directory.baseAddress, UInt32(directory.count),
                                                environment.baseAddress, UInt32(environment.count),
                                                inheritEnvironment ? 0 : 1)
                }
            }
        }
        guard handle >= 0 else { throw ProcessStartError(code: -handle) }
        let process = HostProcess(handle: handle)
        ModelHost.processes[handle] = process
        return process
    }

    @discardableResult
    public func write(_ bytes: [UInt8]) async throws -> Bool {
        var bytes = bytes
        let status = bytes.withUnsafeMutableBytes { lava_model_process_write(handle, $0.baseAddress, UInt32($0.count)) }
        switch status {
        case 0: return false
        case 1:
            await withCheckedContinuation { writeWaiters.append($0) }
            return true
        default: throw ProcessGone()
        }
    }

    public func closeInput() {
        lava_model_process_close_input(handle)
    }

    /// Terminates this process on the host.
    public func stop() {
        lava_model_process_stop(handle)
    }

    public var exitStatus: Int32 {
        get async {
            if let status { return status }
            return await withCheckedContinuation { exitWaiters.append($0) }
        }
    }

    func received(_ bytes: [UInt8], error: Bool) {
        (error ? errorSink : outputSink).yield(bytes)
    }

    func becameWritable() {
        let waiters = writeWaiters
        writeWaiters = []
        for waiter in waiters { waiter.resume() }
    }

    func exited(_ code: Int32) {
        status = code
        outputSink.finish()
        errorSink.finish()
        becameWritable()
        let waiters = exitWaiters
        exitWaiters = []
        for waiter in waiters { waiter.resume(returning: code) }
    }
}

// MARK: - Exports

@_cdecl("lava_alloc")
func lavaModelAlloc(_ length: UInt32) -> UnsafeMutableRawPointer {
    UnsafeMutableRawPointer.allocate(byteCount: max(Int(length), 1), alignment: 1)
}

@_cdecl("lava_free")
func lavaModelFree(_ address: UnsafeMutableRawPointer?, _ length: UInt32) {
    address?.deallocate()
}

@_cdecl("lava_event")
func lavaModelEvent(_ kind: Int32, _ handle: Int32, _ value: Int64, _ address: UnsafeRawPointer?, _ length: UInt32) {
    let bytes = address.map { Array(UnsafeRawBufferPointer(start: $0, count: Int(length))) } ?? []
    ModelHost.deliver(kind: kind, handle: handle, value: value, bytes: bytes)
}
#endif
