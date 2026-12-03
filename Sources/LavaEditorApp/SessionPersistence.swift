import Foundation
import LavaProjectCore
import LavaUI

extension EditorSessionSnapshot.Position {
    init(_ position: EditorPosition) {
        self.init(scrollX: position.scrollX, scrollY: position.scrollY,
                  anchor: position.anchor, focus: position.focus,
                  topOffset: position.topOffset, topFraction: position.topFraction)
    }

    var editorPosition: EditorPosition {
        EditorPosition(scrollX: scrollX, scrollY: scrollY, anchor: anchor, focus: focus,
                       topOffset: topOffset, topFraction: topFraction)
    }
}

/// The compositor can exit the process from its input thread. Keep an immutable
/// snapshot and its destination so the exit hook can save without reading the UI.
final class SessionPersistence: @unchecked Sendable {
    static let shared = SessionPersistence()

    enum Destination: Equatable {
        case implicit
        case folder(URL)
        case workspace(URL)
    }

    static var folderSessionsDirectory: URL {
        AppSettings.directoryURL.appendingPathComponent("sessions", isDirectory: true)
    }

    private struct Checkpoint: Equatable {
        let snapshot: EditorSessionSnapshot
        let destination: Destination
    }

    private let lock = NSLock()
    private var latest: Checkpoint?
    private var saved: Checkpoint?
    private var scheduled = false

    private init() {
        atexit { SessionPersistence.shared.flush() }
    }

    func checkpoint(_ snapshot: EditorSessionSnapshot, to destination: Destination) {
        lock.lock()
        defer { lock.unlock() }
        let checkpoint = Checkpoint(snapshot: snapshot, destination: destination)
        guard latest != checkpoint else { return }
        latest = checkpoint
        guard !scheduled else { return }
        scheduled = true
        DispatchQueue.global(qos: .utility).asyncAfter(deadline: .now() + 0.4) {
            self.flushScheduled()
        }
    }

    /// The outgoing session is flushed before a workspace or folder is opened
    /// or saved. Start the new checkpoint from its current state so simply
    /// opening a saved session does not immediately rewrite it.
    func adopt(_ snapshot: EditorSessionSnapshot, at destination: Destination, markSaved: Bool = true) {
        lock.lock()
        defer { lock.unlock() }
        let checkpoint = Checkpoint(snapshot: snapshot, destination: destination)
        latest = checkpoint
        saved = markSaved ? checkpoint : nil
    }

    /// Back to the implicit session: forget the previous checkpoint, so the
    /// next one is compared against nothing and written to settings.
    func adoptImplicit() {
        lock.lock()
        defer { lock.unlock() }
        latest = nil
        saved = nil
    }

    static func writeWorkspace(_ snapshot: EditorSessionSnapshot, to url: URL) throws {
        try EditorWorkspace.encode(snapshot, at: url).write(to: url, options: .atomic)
    }

    func flush() {
        lock.lock()
        defer { lock.unlock() }
        flushLocked()
    }

    private func flushScheduled() {
        lock.lock()
        defer { lock.unlock() }
        scheduled = false
        flushLocked()
    }

    private func flushLocked() {
        guard let latest, latest != saved else { return }
        // An older worker must never overwrite the final snapshot on exit.
        switch latest.destination {
        case .workspace(let url):
            do {
                try Self.writeWorkspace(latest.snapshot, to: url)
            } catch {
                FileHandle.standardError.write(
                    Data("Could not checkpoint \(url.path): \(error.localizedDescription)\n".utf8)
                )
                return
            }
        case .folder(let root):
            do {
                try FolderSessionStore.save(latest.snapshot, for: root, in: Self.folderSessionsDirectory)
            } catch {
                FileHandle.standardError.write(
                    Data("Could not checkpoint session for \(root.path): \(error.localizedDescription)\n".utf8)
                )
                return
            }
        case .implicit:
            AppSettings.set(latest.snapshot, forKey: "session")
        }
        saved = latest
    }
}
