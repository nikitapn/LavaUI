import Foundation
import LavaEditorSettings
import LavaLSPCore
import LavaProjectCore
import LavaShell
import LavaSystem
import LavaText
import LavaUI
import Observation

/// The language servers LavaEditor runs, and what each has been told.
///
/// One `LSPClient` per server and root — sourcekit-lsp for one package,
/// clangd for one build — started the first time a document needs it and
/// kept while it belongs to what the window has open: a language server is
/// slow to start and slower to index, so stopping it when the last tab
/// closes would be paid for on the next tab. What it does not outlive is the
/// window moving to another folder — a worktree switch is one, and each used
/// to leave a sourcekit-lsp indexing behind for the rest of the session — or
/// a change to its own settings (`retireUnrelatedServers`,
/// `retireChangedServers`). Documents are kept in step from `sync`, which the session
/// calls (debounced) whenever its documents change: open when a tab first
/// has text, change when its text differs from what the server last saw,
/// save when it stops being modified, close when the tab goes.
///
/// Main thread only. Client events arrive on the client's own queue and are
/// hopped here with `MainQueue`.
@Observable
final class LanguageServers {
    /// Published diagnostics, by file path. Observed, so a publish rebuilds
    /// the editor's decorations.
    private(set) var diagnostics: [String: [LSPDiagnostic]] = [:]
    /// Bumped when semantic tokens arrive. Observed, so a reply repaints.
    private(set) var semanticGeneration = 0

    /// Something worth saying once in the notice bar — a server that would
    /// not start, or one that died.
    @ObservationIgnored var report: (String) -> Void = { _ in }
    /// Asked for after a server lookup finishes, so the document it was for
    /// gets opened without waiting for an edit.
    @ObservationIgnored var requestSync: () -> Void = {}
    /// Where servers run, and where choosing one and warming read and list
    /// files: the window's, supplied by the session. A remote folder's
    /// servers run on its host; the clients stay here.
    @ObservationIgnored var processes: any WorkspaceProcesses = LocalWorkspaceProcesses()
    @ObservationIgnored var files: any WorkspaceFiles = LocalWorkspaceFiles()
    @ObservationIgnored var search: any WorkspaceSearch = LocalWorkspaceSearch()
    /// Text for an Output channel, by name: each server's stderr and what
    /// happened to it, and the colour cache's passes. A server running at
    /// 100% says there what it is working on.
    @ObservationIgnored var output: (_ channel: String, _ text: String) -> Void = { _, _ in }

    /// What the last `sync` was given, for warming, which picks a server per
    /// file the way a tab does.
    @ObservationIgnored private var configs: [LanguageServerConfig] = []
    @ObservationIgnored private var workspaceRoot: URL?
    /// Servers stopped from the menu: not started again for a tab until
    /// restarted, or the settings change.
    @ObservationIgnored private var stopped: Set<Key> = []
    /// Every server started this session and what it was started with, so
    /// its Output channel can start it again when no tab would.
    @ObservationIgnored private var known: [Key: LanguageServerConfig] = [:]

    struct Key: Hashable {
        let name: String
        let root: String
    }

    final class Server {
        let client: LSPClient
        /// What it was started with, so a change to its settings is noticed;
        /// and the settings it was sent since.
        var config: LanguageServerConfig
        /// What the config says it serves — which files it can warm.
        var languages: Set<String> { Set(config.languages) }
        var capabilities: ServerCapabilities?
        var reportedFailure = false
        init(client: LSPClient, config: LanguageServerConfig) {
            self.client = client
            self.config = config
        }
    }

    /// What one server has been told about one tab.
    struct Opened {
        let key: Key
        let uri: String
        let path: String
        /// The language id it was opened as: a changed
        /// `editor.fileAssociations` can make the same file another language.
        let language: String
        var text: String
        var modified: Bool
    }

    @ObservationIgnored private var servers: [Key: Server] = [:]
    @ObservationIgnored private var opened: [Int: Opened] = [:]
    /// Tabs whose server is being looked up, and tabs no server wants. The
    /// second is forgotten when the settings change.
    @ObservationIgnored private var lookingUp: Set<Int> = []
    @ObservationIgnored private var unserved: Set<Int> = []
    /// The last semantic tokens per tab, and the text they now describe —
    /// shifted across edits made since the reply, until the next one.
    @ObservationIgnored private var semantic: [Int: Semantic] = [:]
    @ObservationIgnored private var semanticWanted: Set<Int> = []
    @ObservationIgnored private var semanticInFlight: Set<Int> = []
    @ObservationIgnored private var semanticUnsupported: Set<Key> = []
    /// Asks made again for a tab whose answer was empty or did not come —
    /// see `retrySemantic`. Cleared by an answer with tokens in it.
    @ObservationIgnored private var semanticRetries: [Int: Int] = [:]
    /// Bumped by each refresh a server sends, so a reply to a request made
    /// before it knows it is out of date even when the tab had no tokens to
    /// mark stale yet.
    @ObservationIgnored private var refreshes: [Key: Int] = [:]

    private struct Semantic {
        var text: String
        var tokens: [SemanticToken]
        /// The server's own data, unshifted, for the next delta request.
        var snapshot: SemanticTokensSnapshot?
        let encoding: PositionEncoding
        var highlights: SemanticHighlights?
        /// The server said to ask again. Still shown until the answer comes.
        var stale = false
        /// `tokens` are the server's answer for exactly `text` — not shifted
        /// across edits, not read from the cache — and so worth caching.
        var fresh = false
    }

    /// Last answers on disk, for the seconds a server takes to warm up.
    @ObservationIgnored private let tokenCache = SemanticTokenCache.standard
    /// Tabs whose cache entry has been looked for, so a miss is looked for
    /// once rather than on every sync.
    @ObservationIgnored private var cacheLooked: Set<Int> = []

    /// Per document: each pane on screen converts its own file's problems.
    @ObservationIgnored private var positionsMemo: [Int: (text: String, encoding: PositionEncoding, positions: DocumentPositions)] = [:]

    // MARK: Keeping servers in step

    func sync(
        _ documents: [EditorDocument], active: Int, configs: [LanguageServerConfig], workspaceRoot: URL?
    ) {
        self.configs = configs
        self.workspaceRoot = workspaceRoot
        retireChangedServers(configs)
        var live = Set<Int>()
        warm.tabs = documents.compactMap { $0.url?.standardizedFileURL.path }
        if documents.contains(where: { document in
            opened[document.id].map { $0.text != document.text && !$0.text.isEmpty } ?? false
        }) {
            warm.lastActivity = Date()
        }
        for document in documents {
            guard document.isLoaded, document.loadError == nil, let url = document.url else { continue }
            let path = url.standardizedFileURL.path
            live.insert(document.id)
            if var open = opened[document.id] {
                guard open.path == path, open.language == Self.languageID(for: url),
                      let server = servers[open.key] else {
                    // Saved under another name, or now another language: the
                    // server knows it as it was, and the next sync opens it again.
                    close(document.id)
                    continue
                }
                if open.text != document.text {
                    server.client.didChange(uri: open.uri, text: document.text)
                    open.text = document.text
                }
                if open.modified, !document.isModified {
                    server.client.didSave(uri: open.uri)
                    // The answer for the unsaved text is now the answer for the file.
                    remember(document.id, open)
                }
                open.modified = document.isModified
                opened[document.id] = open
            } else if !lookingUp.contains(document.id), !unserved.contains(document.id) {
                attach(document, url: url, configs: configs, workspaceRoot: workspaceRoot)
            }
        }
        for id in opened.keys where !live.contains(id) { close(id) }
        lookingUp.formIntersection(live)
        unserved.formIntersection(live)
        retireUnrelatedServers(workspaceRoot)
        semantic = semantic.filter { live.contains($0.key) }
        // Pulled problems are asked again for the tab in front only, for the
        // same reason as the highlighting below.
        let front = opened[active]
        for (key, server) in servers { server.client.focus(uri: front?.key == key ? front?.uri : nil) }
        // Highlighting only for the tab in front: it is what is on screen,
        // and a server asked about every tab after each edit does the work
        // of all of them.
        if let open = opened[active],
           semantic[active] == nil || semantic[active]?.text != open.text || semantic[active]?.stale == true {
            if semantic[active] == nil, !open.text.isEmpty { lookInCache(active, open) }
            wantSemantic(active)
        }
    }

    // MARK: Semantic tokens

    /// Asks once typing has paused. A reply describes the text the server had
    /// when asked; edits since are shifted over until the next one.
    private func wantSemantic(_ id: Int) {
        guard !semanticWanted.contains(id), !semanticInFlight.contains(id) else { return }
        semanticWanted.insert(id)
        let owner = LanguageServersRef(self)
        DispatchQueue.global(qos: .userInitiated).asyncAfter(deadline: .now() + 0.3) {
            MainQueue.async { owner.servers?.requestSemantic(id) }
        }
    }

    private func requestSemantic(_ id: Int) {
        semanticWanted.remove(id)
        guard let open = opened[id], let server = servers[open.key],
              let capabilities = server.capabilities, capabilities.supportsSemanticTokensFull,
              !semanticUnsupported.contains(open.key), !semanticInFlight.contains(id) else { return }
        semanticInFlight.insert(id)
        let text = open.text
        let key = open.key
        let encoding = capabilities.positionEncoding
        let refresh = refreshes[key, default: 0]
        let owner = LanguageServersRef(self)
        server.client.semanticTokens(uri: open.uri, previous: semantic[id]?.snapshot) { result in
            MainQueue.async {
                owner.servers?.semanticArrived(
                    id, key: key, text: text, encoding: encoding, refresh: refresh, result: result
                )
            }
        }
    }

    private func semanticArrived(
        _ id: Int, key: Key, text: String, encoding: PositionEncoding, refresh: Int,
        result: Result<DecodedSemanticTokens?, LSPClientError>
    ) {
        semanticInFlight.remove(id)
        // From a server retired meanwhile: its tab is attached elsewhere now.
        guard servers[key] != nil, opened[id]?.key == key else { return }
        switch result {
        case .success(let decoded?):
            // Nothing at all for a file with text in it is a server that is
            // not ready, not a file with nothing to colour: sourcekit-lsp
            // answers that way until it has loaded the package's build
            // settings — seconds to a minute in — and does not send a
            // refresh once it has. Kept, and asked again.
            let early = decoded.tokens.isEmpty && !text.isEmpty
            if early, let shown = semantic[id], shown.text == text, !shown.tokens.isEmpty {
                // Cached tokens for this very text: better than nothing while
                // the server warms up. Kept, and asked again.
                semantic[id]?.stale = true
                semantic[id]?.snapshot = nil
            } else {
                semantic[id] = Semantic(text: text, tokens: decoded.tokens, snapshot: decoded.snapshot,
                                        encoding: encoding, highlights: nil, stale: early, fresh: !early)
                semanticGeneration &+= 1
            }
            if early {
                retrySemantic(id)
            } else {
                semanticRetries[id] = nil
                if let open = opened[id], open.text == text, !open.modified { remember(id, open) }
                // Past its warm-up: a server that answers a tab will answer
                // the files nobody has opened yet.
                if warm.answered.insert(key).inserted {
                    flushWaiting(key)
                    scheduleWarm(after: 2)
                }
            }
        case .success(nil):
            retrySemantic(id)
        case .failure(.unsupported):
            semanticUnsupported.insert(key)
        case .failure:
            // A delta the server no longer has the base for, a timeout: the
            // next request asks for everything again.
            semantic[id]?.snapshot = nil
            retrySemantic(id)
        }
        if refreshes[key, default: 0] != refresh {
            // The server said its answers were out of date while this one was
            // on its way — before the tab had anything to mark stale.
            semantic[id]?.stale = true
            requestSync()
        }
        // Typed into while the server was answering.
        if let open = opened[id], open.text != text { wantSemantic(id) }
    }

    /// Reads the tab's last answer from the cache, off the main thread, and
    /// shows it if the server has not answered by the time it is read.
    private func lookInCache(_ id: Int, _ open: Opened) {
        guard !cacheLooked.contains(id) else { return }
        cacheLooked.insert(id)
        let cache = tokenCache
        let path = open.path, text = open.text, server = open.key.name
        let owner = LanguageServersRef(self)
        DispatchQueue.global(qos: .userInitiated).async {
            guard let entry = cache.load(path: path, text: text, server: server) else { return }
            MainQueue.async {
                guard let servers = owner.servers, servers.semantic[id] == nil,
                      servers.opened[id]?.text == text else { return }
                // Stale: the server is still asked, and its answer replaces this.
                servers.semantic[id] = Semantic(
                    text: text, tokens: entry.tokens, snapshot: nil, encoding: entry.encoding,
                    highlights: nil, stale: true
                )
                servers.semanticGeneration &+= 1
            }
        }
    }

    /// Writes the tab's tokens to the cache when they are the server's own
    /// answer for what is now on disk.
    private func remember(_ id: Int, _ open: Opened) {
        guard let state = semantic[id], state.fresh, state.text == open.text, !state.tokens.isEmpty else { return }
        let cache = tokenCache
        let path = open.path, server = open.key.name
        let text = state.text, encoding = state.encoding, tokens = state.tokens
        DispatchQueue.global(qos: .utility).async {
            cache.store(path: path, text: text, server: server, encoding: encoding, tokens: tokens)
        }
    }

    // MARK: Warming the cache

    /// Off with `editor.warmSemanticTokens: false`.
    @ObservationIgnored var warmEnabled = true

    /// Filling the token cache for files nobody has opened, so they open
    /// coloured too: one file at a time, through the server `select` would
    /// give it, only while the editor is idle — nothing typed for a few
    /// seconds, nothing of the user's waiting on a server. A file is opened,
    /// asked for, and closed again at once, so the server does not keep its
    /// AST. Files whose entry is current (`SemanticTokenCache.isCurrent`)
    /// cost a `stat` and one line of the entry, so a warm cache is checked in
    /// moments at every start, and only files changed since are asked again.
    ///
    /// Left out: vendored code (submodules, `third-party/` and the like —
    /// thousands of files nobody edits, and the ones that kept a server at
    /// 100%), and files whose server would only be guessing their flags
    /// (`SemanticTokenWarmup.worthAsking`).
    ///
    /// Two modes. On its own (`editor.warmSemanticTokens`) it goes only
    /// through servers that have already answered a tab — which is how a
    /// server's warm-up (sourcekit-lsp's empty answers) is told from a file
    /// with nothing in it — and waits while a server reports `$/progress` or
    /// the machine is on battery. Asked for (`cacheWholeProject`, the Cache
    /// Colours for Whole Project command) it starts the servers the files
    /// need, and does not wait for their indexing or for mains power.
    private struct Warmup {
        var queue: [String] = []
        var queued: Set<String> = []
        /// Roots whose files have been listed.
        var listed: Set<String> = []
        /// Listings not back yet: a pass is not over while one is out.
        var listing = 0
        /// The session's tabs, opened or not, which go first.
        var tabs: [String] = []
        var inFlight: String?
        var requested = Date.distantPast
        var scheduled = false
        var lastActivity = Date.distantPast
        var answered: Set<Key> = []
        /// Servers a warm request crashed, or that timed out too often: left
        /// alone for the session (until asked for a whole-project pass).
        var crashed: Set<Key> = []
        var timeouts: [Key: Int] = [:]
        /// Empty answers from a server started for the pass, still loading.
        var loading: [Key: Int] = [:]
        /// Files for a server not running or not answered yet, asked once it is.
        var waiting: [Key: [String]] = [:]
        var progress: [Key: Set<String>] = [:]
        var battery: (checked: Date, onBattery: Bool)?
        /// A whole-project pass was asked for: see above.
        var full = false
        var started = Date()
        var asked = 0, stored = 0, current = 0, skipped = 0, vendored = 0
    }

    @ObservationIgnored private var warm = Warmup()

    /// Seconds without typing before warming resumes.
    private static let warmIdle: TimeInterval = 3
    /// Larger files are left until they are opened.
    private static let warmLargestFile = 2 << 20
    /// A timed-out file is quarantined; this many and the server is left alone.
    private static let warmTimeoutLimit = 3
    /// The Output channel the passes report to.
    static let warmChannel = "Colour cache"

    /// Asks every project file's server for its colours, starting servers
    /// that are not running: the cache filled for the whole project, not
    /// only for what was opened. Files already current are not asked again.
    func cacheWholeProject() {
        warm.full = true
        warm.listed.removeAll()
        warm.queued.removeAll()
        warm.queue.removeAll()
        warm.waiting.removeAll()
        warm.crashed.removeAll()
        warm.timeouts.removeAll()
        warm.loading.removeAll()
        warm.started = Date()
        (warm.asked, warm.stored, warm.current, warm.skipped, warm.vendored) = (0, 0, 0, 0, 0)
        output(Self.warmChannel, "Caching colours for every project file (\(Self.clock())).\n")
        scheduleWarm(after: 0)
    }

    private func scheduleWarm(after seconds: Double = 0.2) {
        guard warmEnabled || warm.full, !warm.scheduled else { return }
        warm.scheduled = true
        let owner = LanguageServersRef(self)
        DispatchQueue.global(qos: .utility).asyncAfter(deadline: .now() + seconds) {
            MainQueue.async { owner.servers?.warmStep() }
        }
    }

    private var warmIdleNow: Bool {
        guard Date().timeIntervalSince(warm.lastActivity) > Self.warmIdle,
              semanticWanted.isEmpty, semanticInFlight.isEmpty, lookingUp.isEmpty else { return false }
        if warm.full { return true }
        guard warm.progress.values.allSatisfy(\.isEmpty) else { return false }
        if warm.battery.map({ Date().timeIntervalSince($0.checked) > 30 }) ?? true {
            warm.battery = (Date(), PowerSupply.read().map { !$0.pluggedIn } ?? false)
        }
        return warm.battery?.onBattery != true
    }

    private func warmStep() {
        warm.scheduled = false
        guard warmEnabled || warm.full, warm.inFlight == nil else { return }
        guard warmIdleNow else { return scheduleWarm(after: 2) }
        listRootsForWarming()
        guard !warm.queue.isEmpty else { return finishPassIfDone() }
        let path = warm.queue.removeFirst()
        guard !opened.values.contains(where: { $0.path == path }) else { return scheduleWarm(after: 0) }
        warm.inFlight = path
        let url = URL(fileURLWithPath: path)
        let root = workspaceRoot ?? url.deletingLastPathComponent()
        let configs = configs
        let disk = Self.serverFiles(files)
        let cache = tokenCache
        let owner = LanguageServersRef(self)
        let files = files
        DispatchQueue.global(qos: .utility).async {
            var route: WarmRoute = .skip
            if let language = Self.languageID(for: url),
               let choice = LanguageServerConfig.choose(for: url, in: root, configs: configs,
                                                        language: language, files: disk) {
                let serverRoot = choice.root.standardizedFileURL
                let key = Key(name: choice.config.name, root: serverRoot.path)
                if !SemanticTokenWarmup.worthAsking(path: path, language: language, root: key.root,
                                                    reason: choice.reason) {
                    route = .skip
                } else if cache.isCurrent(path: path, server: key.name) {
                    route = .current
                } else if let data = try? files.read(url), data.count <= Self.warmLargestFile,
                          let text = String(data: data, encoding: .utf8) {
                    route = .ask(key: key, config: choice.config, root: serverRoot, language: language, text: text)
                }
            }
            let decided = route
            MainQueue.async { owner.servers?.warmRoute(path, decided) }
        }
    }

    private enum WarmRoute {
        case skip, current
        case ask(key: Key, config: LanguageServerConfig, root: URL, language: String, text: String)
    }

    private func warmRoute(_ path: String, _ route: WarmRoute) {
        warm.inFlight = nil
        guard case .ask(let key, let config, let root, let language, let text) = route else {
            if case .current = route { warm.current += 1 } else { warm.skipped += 1 }
            return scheduleWarm(after: 0)
        }
        guard !warm.crashed.contains(key), !semanticUnsupported.contains(key), !stopped.contains(key) else {
            warm.skipped += 1
            return scheduleWarm(after: 0)
        }
        let server: Server
        if let running = servers[key] {
            server = running
        } else if warm.full {
            output(Self.warmChannel, "Starting \(key.name) for \(key.root).\n")
            server = start(config, root: root, key: key)
        } else {
            // Its server is not running: asked if a tab starts it.
            warm.waiting[key, default: []].append(path)
            return scheduleWarm(after: 0)
        }
        guard server.capabilities != nil, warm.full || warm.answered.contains(key) else {
            warm.waiting[key, default: []].append(path)
            return scheduleWarm(after: 0)
        }
        warmRequest(path, key: key, language: language, text: text)
    }

    /// Files waiting on `key` go to the front of the queue: it can answer now.
    private func flushWaiting(_ key: Key) {
        guard let paths = warm.waiting.removeValue(forKey: key), !paths.isEmpty else { return }
        warm.queue.insert(contentsOf: paths, at: 0)
        scheduleWarm()
    }

    /// The folder open and the roots of servers that answered, listed once
    /// each. A server's root inside the folder is covered by the folder.
    private func listRootsForWarming() {
        var roots: [String] = []
        if let root = workspaceRoot?.standardizedFileURL.path, warm.full || !warm.answered.isEmpty {
            roots.append(root)
        }
        for key in warm.answered where !roots.contains(where: { key.root.hasPrefix($0 + "/") || key.root == $0 }) {
            roots.append(key.root)
        }
        for root in roots where warm.listed.insert(root).inserted { listForWarming(root) }
    }

    private func listForWarming(_ root: String) {
        let tabs = warm.tabs.filter { $0.hasPrefix(root + "/") }
        warm.listing += 1
        let owner = LanguageServersRef(self)
        let search = search
        let files = files
        DispatchQueue.global(qos: .utility).async {
            let gitmodules = (try? files.read(URL(fileURLWithPath: root).appendingPathComponent(".gitmodules")))
                .map { String(decoding: $0, as: UTF8.self) } ?? ""
            let submodules = SemanticTokenWarmup.submodules(gitmodules: gitmodules)
            let listed = (search.files(root: URL(fileURLWithPath: root)) ?? [])
                .filter { Self.languageID(for: URL(fileURLWithPath: $0)) != nil }
            let own = listed.filter { !SemanticTokenWarmup.isVendored($0, root: root, submodules: submodules) }
            let ordered = SemanticTokenWarmup.order(files: own, tabs: tabs)
            let vendored = listed.count - own.count
            MainQueue.async {
                guard let servers = owner.servers else { return }
                servers.warm.listing = max(0, servers.warm.listing - 1)
                var added = 0
                for path in ordered where servers.warm.queued.insert(path).inserted {
                    servers.warm.queue.append(path)
                    added += 1
                }
                servers.warm.vendored += vendored
                if servers.warm.full {
                    servers.output(Self.warmChannel, "\(root): \(added) files to check, \(vendored) vendored left out.\n")
                }
                servers.scheduleWarm()
            }
        }
    }

    private func finishPassIfDone() {
        guard warm.full, warm.inFlight == nil, warm.queue.isEmpty, warm.listing == 0,
              warm.waiting.allSatisfy({ key, paths in paths.isEmpty || servers[key] == nil }) else { return }
        warm.full = false
        let seconds = Int(Date().timeIntervalSince(warm.started))
        output(Self.warmChannel, "Done in \(seconds / 60)m\(seconds % 60)s: asked \(warm.asked), "
               + "cached \(warm.stored), \(warm.current) already current, \(warm.skipped) without build flags, "
               + "\(warm.vendored) vendored.\n")
        if !warm.crashed.isEmpty {
            output(Self.warmChannel, "Left out after failures: \(warm.crashed.map(\.name).sorted().joined(separator: ", ")).\n")
        }
    }

    private func warmRequest(_ path: String, key: Key, language: String, text: String) {
        guard warmIdleNow, let server = servers[key], let capabilities = server.capabilities,
              !opened.values.contains(where: { $0.path == path }) else {
            // Busy again: put it back at the front for later.
            if servers[key] != nil, warm.queued.contains(path) { warm.queue.insert(path, at: 0) }
            return scheduleWarm(after: 2)
        }
        guard capabilities.supportsSemanticTokensFull else {
            semanticUnsupported.insert(key)
            warm.waiting[key] = nil
            return scheduleWarm(after: 0)
        }
        warm.inFlight = path
        warm.requested = Date()
        warm.asked += 1
        let uri = URL(fileURLWithPath: path).absoluteString
        let encoding = capabilities.positionEncoding
        server.client.didOpen(uri: uri, languageID: language, text: text, pullDiagnostics: false)
        let owner = LanguageServersRef(self)
        server.client.semanticTokens(uri: uri) { result in
            MainQueue.async {
                owner.servers?.warmArrived(path, uri: uri, key: key, text: text, encoding: encoding, result: result)
            }
        }
    }

    private func warmArrived(
        _ path: String, uri: String, key: Key, text: String, encoding: PositionEncoding,
        result: Result<DecodedSemanticTokens?, LSPClientError>
    ) {
        warm.inFlight = nil
        // Unless a tab opened it meanwhile, which now owns the document.
        if let server = servers[key], !opened.values.contains(where: { $0.path == path }) {
            server.client.didClose(uri: uri)
        }
        let took = Date().timeIntervalSince(warm.requested)
        let name = URL(fileURLWithPath: path).lastPathComponent
        // Where a server spends its time: the files worth knowing about when
        // one sits at 100%.
        if took > 5 { output(Self.channel(for: key), "[colour cache] \(path) took \(Int(took)) s.\n") }
        let cache = tokenCache
        let server = key.name
        switch result {
        case .success(let decoded?) where !decoded.tokens.isEmpty:
            warm.stored += 1
            DispatchQueue.global(qos: .utility).async {
                cache.store(path: path, text: text, server: server, encoding: encoding, tokens: decoded.tokens)
            }
            if warm.answered.insert(key).inserted { flushWaiting(key) }
        case .success where !text.isEmpty && !warm.answered.contains(key):
            // A server started for the pass, still loading its build
            // settings (sourcekit-lsp answers empty until it has): this file
            // again in a moment, for up to a minute.
            warm.loading[key, default: 0] += 1
            if warm.loading[key, default: 0] < 30 {
                warm.queue.insert(path, at: 0)
                warm.asked -= 1
                return scheduleWarm(after: 2)
            }
            giveUp(key, "\(server) gave no colours for a minute after starting")
        case .failure(.serverExited):
            // Servers have bugs on particular files: sourcekit-lsp crashes on
            // some in this repository whether a tab or the warmer opens them.
            // Not this file again until it changes, and not this server again
            // this session: each crash spends one of the client's restarts.
            DispatchQueue.global(qos: .utility).async { cache.quarantine(path: path, server: server) }
            giveUp(key, "\(server) crashed on \(name) while caching colours in the background; "
                   + "it will not be asked about that file again until it changes")
        case .failure(.timedOut):
            // The server may still be working on it — a clangd parse is not
            // interrupted by a cancel — so the file is not asked again until
            // it changes, and a server that keeps timing out is left alone.
            DispatchQueue.global(qos: .utility).async { cache.quarantine(path: path, server: server) }
            output(Self.channel(for: key), "[colour cache] \(path) timed out; not asked again until it changes. "
                   + "If the server stays busy, restart it (View → Language Servers).\n")
            warm.timeouts[key, default: 0] += 1
            if warm.timeouts[key, default: 0] >= Self.warmTimeoutLimit {
                giveUp(key, "\(server) timed out on \(Self.warmTimeoutLimit) files while caching colours")
            }
        default:
            break
        }
        if warm.full, warm.asked > 0, warm.asked % 100 == 0 {
            output(Self.warmChannel, "\(warm.asked) asked, \(warm.stored) cached, \(warm.queue.count) to check.\n")
        }
        scheduleWarm()
    }

    /// No more background asking of `key` this session.
    private func giveUp(_ key: Key, _ why: String) {
        warm.crashed.insert(key)
        warm.waiting[key] = nil
        output(Self.warmChannel, why + ".\n")
        report(why + ".")
    }

    /// Asks again later, backing off, for a tab the server had nothing for
    /// yet. Through the sync, which asks only for the tab in front — one that
    /// is not is asked when it comes to the front, being stale or unanswered.
    private func retrySemantic(_ id: Int) {
        let attempt = semanticRetries[id, default: 0]
        let delays: [Double] = [1, 2, 4, 8, 16, 30]
        guard attempt < delays.count else { return }
        semanticRetries[id] = attempt + 1
        let owner = LanguageServersRef(self)
        DispatchQueue.global(qos: .utility).asyncAfter(deadline: .now() + delays[attempt]) {
            MainQueue.async { owner.servers?.requestSync() }
        }
    }

    /// The tab's semantic highlighting for `text`, its current contents, with
    /// `style` deciding which palette entry each token type takes (nil leaves
    /// the lexer's colour).
    func highlights(
        for id: Int, text: String, style: (String, [String]) -> Int?
    ) -> SemanticHighlights? {
        _ = semanticGeneration
        guard var state = semantic[id] else { return nil }
        if state.text != text {
            // Which logical lines the edit replaced, and what they are now.
            var edited: (old: ClosedRange<Int>, newLast: Int)?
            if let change = IncrementalChange.between(state.text, and: text, encoding: state.encoding) {
                state.tokens = SemanticToken.shifting(state.tokens, for: change, encoding: state.encoding)
                let breaks = change.text.utf8.reduce(0) { $0 + ($1 == 10 ? 1 : 0) }
                let first = change.range.start.line
                edited = (first...change.range.end.line, first + breaks)
            }
            state.text = text
            state.fresh = false
            if let edited, let previous = state.highlights {
                // A keystroke converts the tokens on the lines it touched;
                // every other line's spans are columns in a line it did not
                // change, and only its number moves.
                let touched = edited.old.lowerBound...edited.newLast
                let positions = positions(for: id, text: text, encoding: state.encoding)
                let spans = Self.spans(state.tokens.filter { touched.contains($0.line) },
                                       positions: positions, style: style)
                state.highlights = previous.replacing(edited.old, newLast: edited.newLast, with: spans)
            } else {
                state.highlights = nil
            }
        }
        if state.highlights == nil {
            let positions = positions(for: id, text: text, encoding: state.encoding)
            state.highlights = SemanticHighlights(
                lines: Self.spans(state.tokens, positions: positions, style: style)
            )
        }
        semantic[id] = state
        return state.highlights
    }

    /// `tokens` as spans per line, in characters from each line's start.
    private static func spans(
        _ tokens: [SemanticToken], positions: DocumentPositions, style: (String, [String]) -> Int?
    ) -> [Int: [HighlightSpan]] {
        var lines: [Int: [HighlightSpan]] = [:]
        var lineStarts: [Int: Int] = [:]
        for token in tokens {
            guard let styleIndex = style(token.type, token.modifiers) else { continue }
            let lineStart: Int
            if let known = lineStarts[token.line] {
                lineStart = known
            } else if let found = positions.characterOffset(at: LSPPosition(line: token.line, character: 0)) {
                lineStart = found
                lineStarts[token.line] = found
            } else { continue }
            guard let lower = positions.characterOffset(at: token.range.start),
                  let upper = positions.characterOffset(at: token.range.end, roundingUp: true),
                  lower < upper else { continue }
            lines[token.line, default: []].append(
                HighlightSpan(range: (lower - lineStart)..<(upper - lineStart), styleIndex: styleIndex)
            )
        }
        return lines
    }

    /// Settings changed: tabs no server wanted may be wanted now. A server
    /// whose own settings changed is restarted by the next `sync`.
    func settingsChanged() {
        unserved.removeAll()
        stopped.removeAll()
    }

    /// Extensions were reloaded: stop any running model-backed language
    /// servers so the next `sync` starts them against the reloaded modules,
    /// and reconsider tabs that had no server before.
    func extensionsReloaded() {
        unserved.removeAll()
        let modelKeys = servers.compactMap { key, server in
            ModelLanguageServerCommand.parse(server.config.command) != nil ? key : nil
        }
        for key in modelKeys { retire(key) }
    }

    // MARK: Retiring servers

    /// The folder the last `sync` was for, to notice the window leaving one.
    @ObservationIgnored private var syncedRoot: String?

    /// A server whose config changed — command, languages, options — or that
    /// was disabled or removed is stopped, and its tabs are attached again by
    /// the same `sync`, to the server as it is configured now. Anything else
    /// would keep the old command until the editor restarts. A change to its
    /// `settings` alone is sent to it instead: a server reads those while it
    /// runs, and a restart would throw away its index.
    private func retireChangedServers(_ configs: [LanguageServerConfig]) {
        for (key, server) in servers {
            let wanted = configs.first(where: { $0.name == key.name })
            guard wanted != server.config else { continue }
            if let wanted, wanted.differsOnlyInSettings(from: server.config) {
                server.client.updateSettings(wanted.settings)
                server.config = wanted
            } else {
                retire(key)
            }
        }
    }

    /// Servers no tab is open with and that have nothing to do with the
    /// folder the window has now: rooted outside it, and not above it. A
    /// package nested inside the folder (`Examples/X`) is the folder's; so is
    /// the package a subfolder belongs to. With no folder open, idle servers
    /// stop only when the folder goes away — a lone file's server is still
    /// kept between its tabs, which is what it always did.
    private func retireUnrelatedServers(_ workspaceRoot: URL?) {
        let root = workspaceRoot?.standardizedFileURL.path
        let left = root != syncedRoot && syncedRoot != nil
        syncedRoot = root
        guard root != nil || left else { return }
        let used = Set(opened.values.map(\.key))
        for key in servers.keys where !used.contains(key) {
            if let root, Self.related(key.root, root) { continue }
            retire(key)
        }
    }

    /// One folder is the other, or inside it.
    static func related(_ a: String, _ b: String) -> Bool {
        a == b || a.hasPrefix(b.hasSuffix("/") ? b : b + "/") || b.hasPrefix(a.hasSuffix("/") ? a : a + "/")
    }

    /// Stops one server and forgets everything it said. Its tabs are
    /// forgotten as opened, so the next `sync` attaches them afresh.
    private func retire(_ key: Key) {
        guard let server = servers.removeValue(forKey: key) else { return }
        server.client.stop()
        var paths = Set<String>()
        for (id, open) in opened where open.key == key {
            opened[id] = nil
            paths.insert(open.path)
            semantic[id] = nil
            semanticRetries[id] = nil
            semanticWanted.remove(id)
            cacheLooked.remove(id)
        }
        // What it published for files no other server has open.
        let elsewhere = Set(opened.values.map(\.path))
        for path in diagnostics.keys
        where (paths.contains(path) || path.hasPrefix(key.root + "/")) && !elsewhere.contains(path) {
            diagnostics[path] = nil
        }
        semanticUnsupported.remove(key)
        refreshes[key] = nil
        warm.answered.remove(key)
        warm.crashed.remove(key)
        warm.timeouts[key] = nil
        warm.loading[key] = nil
        warm.progress[key] = nil
        warm.listed.remove(key.root)
        semanticGeneration &+= 1
        requestSync()
    }

    /// The servers running, by name and root.
    var running: [Key] { Array(servers.keys) }

    // MARK: Control from the menu

    /// The Output channel a server writes to: its name and the folder it
    /// serves, since a window can run one clangd per build.
    static func channel(for key: Key) -> String {
        "\(key.name) · \(URL(fileURLWithPath: key.root).lastPathComponent)"
    }

    /// The server behind an Output channel, running or stopped from the menu.
    func server(forChannel name: String) -> Key? {
        known.keys.first { Self.channel(for: $0) == name }
    }

    /// The server the tab is open with.
    func server(for document: Int) -> Key? { opened[document]?.key }

    /// Stops `keys` (every server when nil) and starts them again for the
    /// tabs that use them — the way out of a server stuck on a file.
    func restart(_ keys: [Key]? = nil) {
        let keys = keys ?? (Array(servers.keys) + Array(stopped))
        for key in keys {
            output(Self.channel(for: key), "── \(Self.clock()) restarting, as asked\n")
            stopped.remove(key)
            retire(key)
        }
        unserved.removeAll()
        // One no tab uses — started for the colour cache, or stopped —
        // is started here; the sync starts the rest for their tabs.
        let used = Set(opened.values.map(\.key))
        for key in keys where !used.contains(key) && servers[key] == nil {
            guard let config = known[key], configs.contains(config) else { continue }
            _ = start(config, root: URL(fileURLWithPath: key.root), key: key)
        }
        requestSync()
    }

    /// Stops `keys` (every server when nil) until restarted: their tabs go
    /// without colours, problems and completion meanwhile.
    func stop(_ keys: [Key]? = nil) {
        for key in keys ?? Array(servers.keys) {
            output(Self.channel(for: key), "── \(Self.clock()) stopped, as asked\n")
            stopped.insert(key)
            retire(key)
        }
    }

    /// Every cached colour gone, so each file is asked again — when a
    /// server's answers changed (an upgrade, a new compile database).
    func clearColourCache() {
        let cache = tokenCache
        warm.listed.removeAll()
        warm.queued.removeAll()
        warm.queue.removeAll()
        output(Self.warmChannel, "Cleared \(cache.directory.path).\n")
        DispatchQueue.global(qos: .utility).async { cache.clear() }
    }

    /// What resetting removes of a server's own: clangd's background index
    /// (beside the compile database's project, and in the build folder
    /// meson's database is in), and sourcekit-lsp's whole index build,
    /// which costs one background build of the package to replace.
    static func indexFolders(for key: Key) -> [URL] {
        let root = URL(fileURLWithPath: key.root)
        switch key.name {
        case "clangd":
            return [root.appendingPathComponent(".cache/clangd/index"),
                    root.appendingPathComponent("build/.cache/clangd/index")]
        case "sourcekit-lsp":
            // sourcekit-lsp's own build of the package, made to type-check
            // and index. Its plan is taken once: a file added to a path
            // dependency outside this root is never seen, so the
            // dependency's module goes on missing that file's API and every
            // use of it is reported as an error. Only a fresh plan fixes
            // that, and a removed folder is the only way to force one.
            return [root.appendingPathComponent(".build/index-build")]
        default:
            return []
        }
    }

    /// Clears the colour cache and every running server's own index, then
    /// starts the servers again.
    func resetCaches(local: Bool) {
        clearColourCache()
        resetIndexes(Array(servers.keys), local: local, channel: Self.warmChannel)
    }

    /// Clears these servers' own indexes and starts them again — one
    /// server's, so a stale Swift package does not cost clangd its index of
    /// the whole C++ tree. The colour cache is kept: a server's colours are
    /// asked again as files change, and an open file is coloured afresh
    /// when the server comes back. A server that was stopped is started.
    /// The servers are stopped first, so none is writing its index while it
    /// goes, and kept stopped until it has. Only for a folder on this
    /// machine: a remote host's files are not removed from here.
    func resetIndexes(_ keys: [Key], local: Bool, channel: String? = nil) {
        let channels = channel.map { [$0] } ?? keys.map(Self.channel(for:))
        guard local else {
            for channel in channels { output(channel, "Servers' own indexes are on the remote host and were left; restarting.\n") }
            return restart(keys)
        }
        let group = DispatchGroup()
        for key in keys {
            stopped.insert(key)
            guard let server = servers[key] else { continue }
            group.enter()
            // The completion holds the client: `retire` drops the editor's
            // reference, and a client released mid-stop is killed by its
            // deinit and never calls back — nor finishes writing its index.
            let client = server.client
            client.stop { withExtendedLifetime(client) { group.leave() } }
            retire(key)
        }
        let owner = LanguageServersRef(self)
        group.notify(queue: .global(qos: .utility)) {
            var removed: [String] = []
            for folder in keys.flatMap(Self.indexFolders(for:))
            where FileManager.default.fileExists(atPath: folder.path) {
                if (try? FileManager.default.removeItem(at: folder)) != nil { removed.append(folder.path) }
            }
            let gone = removed
            MainQueue.async {
                guard let servers = owner.servers else { return }
                let text = gone.isEmpty
                    ? "No server index to remove; restarting.\n"
                    : "Removed \(gone.joined(separator: ", ")); restarting.\n"
                for channel in channels { servers.output(channel, text) }
                servers.restart(keys)
            }
        }
    }

    static func clock() -> String {
        let formatter = DateFormatter()
        formatter.dateFormat = "HH:mm:ss"
        return formatter.string(from: Date())
    }

    private func attach(
        _ document: EditorDocument, url: URL, configs: [LanguageServerConfig], workspaceRoot: URL?
    ) {
        guard let language = Self.languageID(for: url),
              configs.contains(where: { $0.languages.contains(language) }) else {
            unserved.insert(document.id)
            return
        }
        lookingUp.insert(document.id)
        let id = document.id
        let file = url.standardizedFileURL
        let root = workspaceRoot ?? file.deletingLastPathComponent()
        let owner = LanguageServersRef(self)
        let disk = Self.serverFiles(files)
        // `select` walks the disk for root markers, off the main thread.
        Task.detached {
            let match = await LanguageServerConfig.select(
                for: file, in: root, configs: configs, language: language, files: disk
            )
            #if os(macOS)
            // The server is about to be looked up on it.
            LaunchEnvironment.waitForPath()
            #endif
            MainQueue.async {
                guard let servers = owner.servers else { return }
                servers.lookingUp.remove(id)
                guard let match else {
                    servers.unserved.insert(id)
                    return
                }
                servers.open(id, file: file, language: language, config: match.config, root: match.root)
            }
        }
    }

    private func open(_ id: Int, file: URL, language: String, config: LanguageServerConfig, root: URL) {
        let key = Key(name: config.name, root: root.standardizedFileURL.path)
        guard !stopped.contains(key) else {
            unserved.insert(id)
            return
        }
        let server = servers[key] ?? start(config, root: root, key: key)
        // Opened with empty text and brought up to date by the sync it asks
        // for: the text here would be whatever it was before the lookup.
        let uri = file.absoluteString
        server.client.didOpen(uri: uri, languageID: language, text: "")
        opened[id] = Opened(key: key, uri: uri, path: file.path, language: language, text: "", modified: false)
        requestSync()
    }

    /// What choosing a server asks of the disk, answered by the window's files.
    private static func serverFiles(_ files: any WorkspaceFiles) -> ServerFiles {
        ServerFiles(
            exists: { files.exists($0, followingLinks: true) },
            modified: { files.info($0, followingLinks: true)?.modified },
            read: { try? files.read($0) }
        )
    }

    private func start(_ config: LanguageServerConfig, root: URL, key: Key) -> Server {
        let owner = LanguageServersRef(self)
        let client = LSPClient(
            config: config, root: root, restart: RestartPolicy(maxRetries: 3), processes: processes
        ) { event in
            MainQueue.async { owner.servers?.handle(event, from: key) }
        }
        let server = Server(client: client, config: config)
        servers[key] = server
        known[key] = config
        client.start()
        return server
    }

    private func close(_ id: Int) {
        guard let open = opened.removeValue(forKey: id) else { return }
        servers[open.key]?.client.didClose(uri: open.uri)
        diagnostics[open.path] = nil
        positionsMemo[id] = nil
        semantic[id] = nil
        semanticRetries[id] = nil
        cacheLooked.remove(id)
    }

    /// Shuts every server down — the session is ending or the folder changed.
    func stopAll() {
        for server in servers.values { server.client.stop() }
        servers.removeAll()
        opened.removeAll()
        lookingUp.removeAll()
        unserved.removeAll()
        diagnostics.removeAll()
        semantic.removeAll()
        semanticRetries.removeAll()
        cacheLooked.removeAll()
        warm = Warmup()
        refreshes.removeAll()
        stopped.removeAll()
        known.removeAll()
    }

    private func handle(_ event: LSPEvent, from key: Key) {
        guard let server = servers[key] else { return }
        switch event {
        case .log(let text):
            output(Self.channel(for: key), text)
        case .launched(let command):
            output(Self.channel(for: key), "── \(Self.clock()) started \(command.joined(separator: " ")) in \(key.root)\n")
        case .ready(let capabilities):
            server.capabilities = capabilities
            server.reportedFailure = false
            // Files the whole-project pass started it for.
            if warm.full { flushWaiting(key) }
            // A restarted server has none of the results it handed out.
            for (id, open) in opened where open.key == key { semantic[id]?.snapshot = nil }
            requestSync()
        case .diagnostics(let published):
            guard let path = URL(string: published.uri)?.standardizedFileURL.path else { return }
            // Only for a file a tab has open. Warming the colour cache opens
            // files on the server for a moment too, and a server publishes
            // for those — clangd's report on a header nobody had open went
            // into the Problems list, and its empty one on the close took it
            // out again a moment later.
            guard opened.values.contains(where: { $0.path == path }) else { return }
            diagnostics[path] = published.diagnostics.isEmpty ? nil : published.diagnostics
        case .exited(let exit, let willRestart):
            output(Self.channel(for: key), "── \(Self.clock()) exited with \(exit.signaled ? "signal" : "status") \(exit.status)"
                   + (willRestart ? ", restarting\n" : "\n"))
            if !willRestart { warm.waiting[key] = nil }
            server.capabilities = nil
            warm.answered.remove(key)
            warm.progress[key] = nil
            if !willRestart, !server.reportedFailure {
                server.reportedFailure = true
                report("\(key.name) stopped (\(exit)).")
            }
        case .failed(let error):
            output(Self.channel(for: key), "── \(Self.clock()) failed: \(error)\n")
            if !server.reportedFailure {
                server.reportedFailure = true
                report("\(key.name): \(error)")
            }
        case .notification(method: "$/progress", let params):
            // A server busy with its own work — indexing, loading a package —
            // is left to it.
            let token = params?["token"].map { $0.string ?? $0.integer.map(String.init) ?? "" } ?? ""
            switch params?["value"]?["kind"]?.string {
            case "begin":
                warm.progress[key, default: []].insert(token)
            case "end":
                warm.progress[key]?.remove(token)
            default: break
            }
        case .notification:
            break
        case .refresh(.semanticTokens):
            refreshes[key, default: 0] += 1
            // Every tab this server colours is out of date. Only the one in
            // front is asked again now; the rest when they come to the front.
            for (id, open) in opened where open.key == key {
                semantic[id]?.snapshot = nil
                semantic[id]?.stale = true
            }
            requestSync()
        }
    }

    // MARK: Asking

    /// The server a tab is open with, once it has answered the handshake.
    func ready(_ id: Int) -> (client: LSPClient, uri: String, encoding: PositionEncoding)? {
        guard let open = opened[id], let server = servers[open.key],
              let capabilities = server.capabilities else { return nil }
        return (server.client, open.uri, capabilities.positionEncoding)
    }

    /// Converts between the editor's character offsets and a server's
    /// positions for one tab's text. Kept for the last text asked about: the
    /// line table is a pass over the whole buffer, and every frame that
    /// shows diagnostics asks again about the same text.
    func positions(for id: Int, text: String, encoding: PositionEncoding) -> DocumentPositions {
        if let memo = positionsMemo[id], memo.encoding == encoding, memo.text == text {
            return memo.positions
        }
        let positions = DocumentPositions(text, encoding: encoding)
        positionsMemo[id] = (text, encoding, positions)
        return positions
    }

    /// The language ID a server is asked about a file as. Keeps clangd's
    /// C / C++ / Objective-C split; everything else uses the editor's own
    /// language ID (including languages declared by extensions).
    static func languageID(for url: URL) -> String? {
        // The editor's own settings files have a server of their own.
        if SettingsServerProcesses.serves(url) { return SettingsServerProcesses.config.languages[0] }
        // An association says what the file is, whatever its suffix.
        if let associated = LanguageAssociations.languageID(for: url) { return associated }
        switch url.pathExtension.lowercased() {
        case "swift": return "swift"
        case "c": return "c"
        case "h", "hh", "hpp", "hxx", "cc", "cpp", "cxx", "c++", "ipp", "inl": return "cpp"
        case "m", "mm": return "objective-c"
        case "ts", "mts", "cts": return "typescript"
        case "tsx": return "typescriptreact"
        case "js", "mjs", "cjs": return "javascript"
        case "jsx": return "javascriptreact"
        default:
            let language = Language.of(url)
            return language == .plain ? nil : language.rawValue
        }
    }
}

/// Only dereferenced on the main thread. A server's callbacks must not keep
/// the session alive.
private final class LanguageServersRef: @unchecked Sendable {
    weak var servers: LanguageServers?
    init(_ servers: LanguageServers) { self.servers = servers }
}

extension LanguageServerConfig {
    /// The enabled servers from the effective settings, followed by servers
    /// installed extensions provide. A server named in `settings.servers`
    /// (even when disabled there) wins over an extension's of the same name.
    static func from(_ settings: EditorSettings,
                     extensions: [InstalledLanguageServer] = []) -> [LanguageServerConfig] {
        var configs = settings.servers.keys.sorted().compactMap { name -> LanguageServerConfig? in
            guard let server = settings.servers[name], server.enabled, !server.command.isEmpty else { return nil }
            return LanguageServerConfig(
                name: name, command: server.command, languages: server.languages,
                rootMarkers: server.rootMarkers,
                initializationOptions: server.initializationOptions.map(JSON.init),
                settings: server.settings.map(JSON.init)
            )
        }
        for server in extensions where settings.servers[server.name] == nil {
            configs.append(server.config())
        }
        return configs
    }
}

extension JSON {
    /// The settings file's JSON as the protocol's. Numbers there are kept as
    /// their source text, so a server is sent an integer where one was written.
    init(_ value: JSONValue) {
        switch value {
        case .null: self = .null
        case .bool(let bool): self = .bool(bool)
        case .string(let string): self = .string(string)
        case .number(let text): self = Int(text).map(JSON.integer) ?? .number(Double(text) ?? 0)
        case .array(let items): self = .array(items.map(JSON.init))
        case .object(let fields): self = .object(fields.mapValues(JSON.init))
        }
    }
}
