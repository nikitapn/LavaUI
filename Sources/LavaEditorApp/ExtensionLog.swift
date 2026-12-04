import Foundation
import Glibc
import LavaModelRuntime
import LavaUI
import Observation

/// What extensions said: a WASM view's or model's stdout and stderr, a
/// model's `lava_model_log`, a guest that stopped or would not start, and
/// what reloading found. Shown in the panel under the editor (View →
/// Extension Log), so an extension's author does not need the terminal the
/// editor was started from — which a desktop launch does not have.
@Observable
final class ExtensionLog {
    enum Kind: Equatable {
        /// `lava_model_log`, stdout.
        case output
        /// stderr.
        case warning
        /// A guest stopped or did not start; an extension that did not load.
        case failure
        /// The editor's own note: reloaded, restarted.
        case info
    }

    struct Entry: Identifiable, Equatable {
        let id: Int
        let time: Date
        /// `extension-id/view`, `extension-id/model`, or `extensions`.
        let origin: String
        let kind: Kind
        let text: String

        /// Whose line it is: the extension id, or `ExtensionLog.editor`.
        var source: String { ExtensionLog.source(of: origin) }
    }

    /// The origin, and source, of the editor's own lines about extensions.
    static let editor = "extensions"

    static func source(of origin: String) -> String {
        origin.firstIndex(of: "/").map { String(origin[..<$0]) } ?? origin
    }

    /// Lines kept per source — an extension, or the editor's notes — so one
    /// that prints without pause cannot push another's lines, or its
    /// failure, out of the log.
    static let capacity = 2000

    private(set) var entries: [Entry] = []
    /// The source shown, or nil for all of them.
    var filter: String? {
        didSet {
            guard filter != oldValue else { return }
            scroll.scroll(to: max(0, Float(shown.count) * rowHeight - viewportHeight))
        }
    }
    /// Every source that has written since the log was last cleared, sorted
    /// with the editor's notes first.
    private(set) var sources: [String] = []
    /// Failures since the view was last looked at, for the panel's label.
    private(set) var unseenFailures = 0
    /// Whether the panel is showing the log, so a failure it shows is seen.
    @ObservationIgnored var isShown: () -> Bool = { false }
    @ObservationIgnored let scroll = ScrollPosition()
    /// The view's geometry, for following the newest line.
    @ObservationIgnored var rowHeight: Float = 20
    @ObservationIgnored var viewportHeight: Float = 0
    @ObservationIgnored private var nextID = 0
    @ObservationIgnored private var counts: [String: Int] = [:]
    @ObservationIgnored private var shownCache: (filter: String?, last: Int?, count: Int, entries: [Entry])?
    @ObservationIgnored let sink: ExtensionLogSink
    /// Where each source's lines are written too, or nil for none.
    let files: ExtensionLogFiles?

    init(files: ExtensionLogFiles? = nil) {
        self.files = files
        sink = ExtensionLogSink(files: files)
        sink.attach(self)
    }

    /// What the view lists: every line, or the filter's. Filtered once per
    /// change rather than once per frame.
    var shown: [Entry] {
        guard let filter else { return entries }
        if let cache = shownCache, cache.filter == filter, cache.last == entries.last?.id,
           cache.count == entries.count {
            return cache.entries
        }
        let filtered = entries.filter { $0.source == filter }
        shownCache = (filter, entries.last?.id, entries.count, filtered)
        return filtered
    }

    func append(origin: String, kind: Kind, text: String, time: Date = Date()) {
        append([(time, origin, kind, text)])
    }

    func append(_ batch: [(Date, String, Kind, String)]) {
        guard !batch.isEmpty else { return }
        // Stay at the newest line while the reader is there; leave them be
        // when they have scrolled up to read something.
        let bottom = Float(shown.count) * rowHeight - viewportHeight
        let follows = scroll.offset >= bottom - rowHeight
        var added = batch.map { item -> Entry in
            nextID += 1
            return Entry(id: nextID, time: item.0, origin: item.1, kind: item.2, text: item.3)
        }
        var over: [String: Int] = [:]
        for entry in added {
            let source = entry.source
            counts[source, default: 0] += 1
            if counts[source]! > Self.capacity { over[source, default: 0] += 1 }
        }
        if !over.isEmpty {
            // The oldest of each source that ran over, from the log and from
            // what was just added alike.
            var left = over
            let keep: (Entry) -> Bool = { entry in
                guard let n = left[entry.source], n > 0 else { return true }
                left[entry.source] = n - 1
                return false
            }
            entries = entries.filter(keep)
            added = added.filter(keep)
            for (source, n) in over { counts[source]! -= n }
        }
        entries.append(contentsOf: added)
        let fresh = Set(added.map(\.source)).subtracting(sources)
        if !fresh.isEmpty {
            sources = (sources + fresh).sorted { a, b in
                a == Self.editor ? b != Self.editor : (b == Self.editor ? false : a < b)
            }
        }
        if !isShown() { unseenFailures += added.filter { $0.kind == .failure }.count }
        if follows { scroll.scroll(to: max(0, Float(shown.count) * rowHeight - viewportHeight)) }
    }

    /// The lines shown as text, for the clipboard.
    var text: String {
        shown.map { "\(Self.clock($0.time)) \($0.origin): \($0.text)" }.joined(separator: "\n")
    }

    static func clock(_ time: Date) -> String {
        let seconds = Int(time.timeIntervalSince1970) + TimeZone.current.secondsFromGMT(for: time)
        let day = ((seconds % 86_400) + 86_400) % 86_400
        func two(_ value: Int) -> String { value < 10 ? "0\(value)" : "\(value)" }
        return "\(two(day / 3600)):\(two(day / 60 % 60)):\(two(day % 60))"
    }

    /// Clears what is shown: one source's lines under a filter, else all.
    /// The files keep theirs.
    func clear() {
        if let filter {
            entries.removeAll { $0.source == filter }
            counts[filter] = nil
        } else {
            entries.removeAll()
            counts.removeAll()
            sources.removeAll()
        }
        unseenFailures = 0
    }

    func markSeen() {
        if unseenFailures != 0 { unseenFailures = 0 }
    }
}

/// Each source's lines on disk as well, one file each, so what an extension
/// said outlives the window, the 2,000 lines kept in it, and the editor:
/// `$XDG_STATE_HOME/lavaeditor/logs/extensions/<extension id>.log`, and the
/// editor's own notes beside that folder in `extensions.log`. A file past
/// `rotateBytes` is moved to `.log.1`, replacing the one before.
///
/// Written on a queue of its own, appended a batch at a time with
/// `O_APPEND`, so two windows writing the same extension's file interleave
/// whole lines. Each window marks where it starts in each file.
final class ExtensionLogFiles: @unchecked Sendable {
    let directory: URL
    static let rotateBytes: Int64 = 2 << 20

    private let queue = DispatchQueue(label: "lavaeditor.extension-log-files", qos: .utility)
    /// Sources this process has written to, so each file says once where
    /// this window's lines start.
    private var started: Set<String> = []

    init(directory: URL) {
        self.directory = directory
    }

    /// `$XDG_STATE_HOME/lavaeditor/logs`, or `~/.local/state/lavaeditor/logs`.
    static var standard: ExtensionLogFiles {
        let base = ProcessInfo.processInfo.environment["XDG_STATE_HOME"]
            .flatMap { $0.hasPrefix("/") ? URL(fileURLWithPath: $0) : nil }
            ?? FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent(".local/state")
        return ExtensionLogFiles(directory: base.appendingPathComponent("lavaeditor/logs"))
    }

    /// The file a source's lines go to.
    func url(for source: String) -> URL {
        if source == ExtensionLog.editor { return directory.appendingPathComponent("extensions.log") }
        // Ids are checked when a manifest is read; a name that would leave
        // the folder is refused here anyway.
        let safe = String(source.map { $0.isLetter || $0.isNumber || "-._".contains($0) ? $0 : "_" })
        let name = safe.isEmpty || safe.allSatisfy({ $0 == "." }) ? "_" : safe
        return directory.appendingPathComponent("extensions/\(name).log")
    }

    func write(_ lines: [(Date, String, ExtensionLog.Kind, String)]) {
        guard !lines.isEmpty else { return }
        queue.async { [self] in
            var bySource: [String: String] = [:]
            var order: [String] = []
            for (time, origin, kind, text) in lines {
                let source = ExtensionLog.source(of: origin)
                if bySource[source] == nil { order.append(source) }
                if started.insert(source).inserted {
                    bySource[source, default: ""] += "--- \(Self.stamp(time)) LavaEditor \(getpid()) ---\n"
                }
                let role = origin == source ? "" : " " + origin[origin.index(after: origin.firstIndex(of: "/")!)...]
                let label = switch kind {
                case .output, .info: ""
                case .warning: " stderr"
                case .failure: " FAILED"
                }
                bySource[source, default: ""] += "\(Self.stamp(time))\(role)\(label): \(text)\n"
            }
            for source in order { append(bySource[source]!, to: url(for: source)) }
        }
    }

    /// Waits for what was handed over to be written. For tests.
    func flush() { queue.sync {} }

    private func append(_ text: String, to url: URL) {
        let folder = url.deletingLastPathComponent()
        try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        if let size = (try? FileManager.default.attributesOfItem(atPath: url.path))?[.size] as? Int64,
           size >= Self.rotateBytes {
            let old = url.appendingPathExtension("1")
            try? FileManager.default.removeItem(at: old)
            try? FileManager.default.moveItem(at: url, to: old)
        }
        let fd = open(url.path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0o644)
        guard fd >= 0 else { return }
        defer { close(fd) }
        var bytes = Array(text.utf8)
        var offset = 0
        while offset < bytes.count {
            let n = bytes.withUnsafeMutableBytes { Glibc.write(fd, $0.baseAddress! + offset, $0.count - offset) }
            guard n > 0 else { return }
            offset += n
        }
    }

    /// Local time to the millisecond: `2026-12-04 18:50:01.123`.
    static func stamp(_ time: Date) -> String {
        let total = time.timeIntervalSince1970 + Double(TimeZone.current.secondsFromGMT(for: time))
        let seconds = Int(total.rounded(.down))
        let millis = Int((total - Double(seconds)) * 1000)
        let days = seconds >= 0 ? seconds / 86_400 : (seconds - 86_399) / 86_400
        let (y, m, d) = civil(days)
        let day = seconds - days * 86_400
        func two(_ v: Int) -> String { v < 10 ? "0\(v)" : "\(v)" }
        let ms = millis < 10 ? "00\(millis)" : millis < 100 ? "0\(millis)" : "\(millis)"
        return "\(y)-\(two(m))-\(two(d)) \(two(day / 3600)):\(two(day / 60 % 60)):\(two(day % 60)).\(ms)"
    }

    /// Days since 1970-01-01 to a date (Howard Hinnant's `civil_from_days`).
    private static func civil(_ days: Int) -> (Int, Int, Int) {
        let z = days + 719_468
        let era = (z >= 0 ? z : z - 146_096) / 146_097
        let doe = z - era * 146_097
        let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365
        let doy = doe - (365 * yoe + yoe / 4 - yoe / 100)
        let mp = (5 * doy + 2) / 153
        let d = doy - (153 * mp + 2) / 5 + 1
        let m = mp < 10 ? mp + 3 : mp - 9
        return (yoe + era * 400 + (m <= 2 ? 1 : 0), m, d)
    }
}

/// Where guests write from: any thread. Lines are batched into one hop to
/// the UI loop, and a guest that writes faster than that drains is cut off
/// with a count rather than queued without end.
final class ExtensionLogSink: @unchecked Sendable {
    /// Lines waiting for the UI loop; past this they are counted instead.
    static let maximumPending = 1000

    private weak var log: ExtensionLog?
    private let files: ExtensionLogFiles?
    private let lock = NSLock()

    init(files: ExtensionLogFiles?) {
        self.files = files
    }
    private var pending: [(Date, String, ExtensionLog.Kind, String)] = []
    private var dropped: [String: Int] = [:]
    private var scheduled = false

    fileprivate func attach(_ log: ExtensionLog) {
        lock.withLock { self.log = log }
    }

    func write(_ line: GuestLogLine, from origin: String) {
        let kind: ExtensionLog.Kind = line.source == .stderr ? .warning : .output
        add(origin, kind, line.text)
    }

    func failure(_ text: String, from origin: String) {
        add(origin, .failure, text)
    }

    func info(_ text: String, from origin: String = "extensions") {
        add(origin, .info, text)
    }

    private func add(_ origin: String, _ kind: ExtensionLog.Kind, _ text: String) {
        // A row is a line: a trap's description runs over several, with a
        // backtrace after the first.
        let lines = text.split(whereSeparator: \.isNewline).map { String($0) }
        let now = Date()
        let schedule: Bool = lock.withLock {
            for line in lines.isEmpty ? [""] : lines {
                // A failure is never the line that gets dropped.
                if pending.count >= Self.maximumPending, kind != .failure {
                    dropped[origin, default: 0] += 1
                } else {
                    pending.append((now, origin, kind, line))
                }
            }
            defer { scheduled = true }
            return !scheduled
        }
        guard schedule else { return }
        MainQueue.async { [self] in deliver() }
    }

    private func deliver() {
        let (batch, lost): ([(Date, String, ExtensionLog.Kind, String)], [String: Int]) = lock.withLock {
            defer {
                pending.removeAll(keepingCapacity: true)
                dropped.removeAll()
                scheduled = false
            }
            return (pending, dropped)
        }
        var all = batch
        for (origin, count) in lost.sorted(by: { $0.key < $1.key }) {
            all.append((Date(), origin, .warning, "… \(count) lines not shown: written faster than the log keeps up"))
        }
        files?.write(all)
        lock.withLock { log }?.append(all)
    }
}
