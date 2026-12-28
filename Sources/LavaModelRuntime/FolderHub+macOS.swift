#if os(macOS)
import Foundation
import LavaFolderEvents

// The inotify events `FileWatch` is written in terms of, with Linux's values.
let IN_ATTRIB: Int32 = 0x4
let IN_CLOSE_WRITE: Int32 = 0x8
let IN_MOVED_FROM: Int32 = 0x40
let IN_MOVED_TO: Int32 = 0x80
let IN_CREATE: Int32 = 0x100
let IN_DELETE: Int32 = 0x200
let IN_DELETE_SELF: Int32 = 0x400
let IN_MOVE_SELF: Int32 = 0x800
let IN_ISDIR: Int32 = 0x4000_0000

/// What the inotify hub is on Linux, over FSEvents: tells each `FileWatch`
/// what happened in its folders, as inotify events.
final class InotifyHub: @unchecked Sendable {
    static let shared: InotifyHub? = InotifyHub()

    /// `path`, a folder, for `watch`; nil when it cannot be watched.
    func add(_ path: String, for watch: FileWatch) -> Int32? {
        let token = TokenBox()
        let added = FolderEvents.shared.add(path) { [weak watch] event in
            guard let watch else { return }
            switch event {
            case .appeared(let name, let isFolder):
                watch.received(folder: path, name: name, mask: Self.mask(IN_CREATE, isFolder))
            case .modified(let name, let isFolder):
                watch.received(folder: path, name: name, mask: Self.mask(IN_CLOSE_WRITE, isFolder))
            case .removed(let name, let isFolder):
                watch.received(folder: path, name: name, mask: Self.mask(IN_DELETE, isFolder))
            case .gone:
                watch.received(folder: path, name: "", mask: UInt32(IN_DELETE_SELF))
                watch.folderGone(token.value)
            case .overflow:
                watch.overflow()
            }
        }
        guard let added else { return nil }
        token.value = added
        return added
    }

    func remove(_ wd: Int32, for watch: FileWatch) {
        FolderEvents.shared.remove(wd)
    }

    private static func mask(_ event: Int32, _ isFolder: Bool) -> UInt32 {
        UInt32(event) | (isFolder ? UInt32(IN_ISDIR) : 0)
    }

    /// The token a handler belongs to, which exists only once it is added.
    private final class TokenBox: @unchecked Sendable {
        private let lock = NSLock()
        private var stored: Int32 = -1
        var value: Int32 {
            get { lock.withLock { stored } }
            set { lock.withLock { stored = newValue } }
        }
    }
}
#endif
