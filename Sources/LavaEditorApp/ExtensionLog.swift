import Foundation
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
    }

    /// Lines kept; the oldest go first.
    static let capacity = 2000

    private(set) var entries: [Entry] = []
    /// Failures since the view was last looked at, for the panel's label.
    private(set) var unseenFailures = 0
    /// Whether the panel is showing the log, so a failure it shows is seen.
    @ObservationIgnored var isShown: () -> Bool = { false }
    @ObservationIgnored let scroll = ScrollPosition()
    /// The view's geometry, for following the newest line.
    @ObservationIgnored var rowHeight: Float = 20
    @ObservationIgnored var viewportHeight: Float = 0
    @ObservationIgnored private var nextID = 0
    @ObservationIgnored let sink = ExtensionLogSink()

    init() {
        sink.attach(self)
    }

    func append(origin: String, kind: Kind, text: String, time: Date = Date()) {
        append([(time, origin, kind, text)])
    }

    func append(_ batch: [(Date, String, Kind, String)]) {
        guard !batch.isEmpty else { return }
        var added = batch.map { item -> Entry in
            nextID += 1
            return Entry(id: nextID, time: item.0, origin: item.1, kind: item.2, text: item.3)
        }
        // Stay at the newest line while the reader is there; leave them be
        // when they have scrolled up to read something.
        let bottom = Float(entries.count) * rowHeight - viewportHeight
        let follows = scroll.offset >= bottom - rowHeight
        if added.count > Self.capacity { added.removeFirst(added.count - Self.capacity) }
        let overflow = entries.count + added.count - Self.capacity
        if overflow > 0 { entries.removeFirst(overflow) }
        entries.append(contentsOf: added)
        if !isShown() { unseenFailures += added.filter { $0.kind == .failure }.count }
        if follows { scroll.scroll(to: max(0, Float(entries.count) * rowHeight - viewportHeight)) }
    }

    /// The whole log as text, for the clipboard.
    var text: String {
        entries.map { "\(Self.clock($0.time)) \($0.origin): \($0.text)" }.joined(separator: "\n")
    }

    static func clock(_ time: Date) -> String {
        let seconds = Int(time.timeIntervalSince1970) + TimeZone.current.secondsFromGMT(for: time)
        let day = ((seconds % 86_400) + 86_400) % 86_400
        func two(_ value: Int) -> String { value < 10 ? "0\(value)" : "\(value)" }
        return "\(two(day / 3600)):\(two(day / 60 % 60)):\(two(day % 60))"
    }

    func clear() {
        entries.removeAll()
        unseenFailures = 0
    }

    func markSeen() {
        if unseenFailures != 0 { unseenFailures = 0 }
    }
}

/// Where guests write from: any thread. Lines are batched into one hop to
/// the UI loop, and a guest that writes faster than that drains is cut off
/// with a count rather than queued without end.
final class ExtensionLogSink: @unchecked Sendable {
    /// Lines waiting for the UI loop; past this they are counted instead.
    static let maximumPending = 1000

    private weak var log: ExtensionLog?
    private let lock = NSLock()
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
        lock.withLock { log }?.append(all)
    }
}
