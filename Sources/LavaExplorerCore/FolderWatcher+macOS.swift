#if os(macOS)
import Foundation
import LavaFolderEvents

/// `FolderWatcher` on macOS: the same reports, over FSEvents.
///
/// Bursts are one report here too — after `quiet` without an event, and at
/// most `patience` after the first. A file being written may be reported
/// more than once, as FSEvents has no event for its being closed.
public final class FolderWatcher: @unchecked Sendable {
    /// Folders that changed. Called on the watcher's own queue.
    public typealias Handler = @Sendable (Set<String>) -> Void

    private let lock = NSLock()
    private var byPath: [String: FolderEvents.Token] = [:]
    private var pending = Set<String>()
    private var firstAt = DispatchTime.now()
    private var lastAt = DispatchTime.now()
    private var scheduled = false
    private var stopped = false
    private let queue = DispatchQueue(label: "FolderWatcher")
    private let onChange: Handler
    private let quiet: TimeInterval
    private let patience: TimeInterval

    public init?(
        quiet: TimeInterval = 0.15, patience: TimeInterval = 1.0,
        onChange: @escaping Handler
    ) {
        self.quiet = quiet
        self.patience = patience
        self.onChange = onChange
    }

    deinit { stop() }

    /// Watches exactly `paths` from now on: new ones are added, ones no
    /// longer wanted are dropped.
    public func watch(_ paths: Set<String>) {
        lock.lock()
        defer { lock.unlock() }
        guard !stopped else { return }
        for gone in Set(byPath.keys).subtracting(paths) {
            if let token = byPath.removeValue(forKey: gone) { FolderEvents.shared.remove(token) }
        }
        for path in paths where byPath[path] == nil {
            byPath[path] = FolderEvents.shared.add(path) { [weak self] event in
                self?.received(event, in: path)
            }
        }
    }

    /// What is being watched now. For tests.
    public var watched: Set<String> { lock.withLock { Set(byPath.keys) } }

    public func stop() {
        lock.withLock {
            stopped = true
            for token in byPath.values { FolderEvents.shared.remove(token) }
            byPath = [:]
            pending = []
        }
    }

    private func received(_ event: FolderEvents.Event, in path: String) {
        lock.withLock {
            guard !stopped, byPath[path] != nil else { return }
            // Made again under that name it is another folder, which the
            // next `watch` that still wants it adds.
            if event == .gone { byPath[path] = nil }
            lastAt = .now()
            if pending.isEmpty { firstAt = lastAt }
            pending.insert(path)
            if !scheduled { schedule() }
        }
    }

    /// Under `lock`.
    private func schedule() {
        scheduled = true
        queue.asyncAfter(deadline: min(lastAt + quiet, firstAt + patience)) { [weak self] in self?.report() }
    }

    private func report() {
        let changed: Set<String> = lock.withLock {
            guard !pending.isEmpty else {
                scheduled = false
                return []
            }
            guard min(lastAt + quiet, firstAt + patience) <= .now() else {
                schedule()
                return []
            }
            scheduled = false
            defer { pending = [] }
            return pending
        }
        if !changed.isEmpty { onChange(changed) }
    }
}
#endif
