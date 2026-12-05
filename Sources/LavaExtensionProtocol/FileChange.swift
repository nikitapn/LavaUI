// What a model's file watch reports (`watch_start`, event 13). The host
// encodes a batch and the guest SDK decodes it, so the layout lives here.
// Stdlib only; compiled into WASI guests.

/// One file that changed under a watch.
public struct FileChange: Equatable, Hashable, Sendable {
    public enum Kind: UInt8, Sendable {
        case created = 0
        /// Written and closed, or its attributes changed; also a file
        /// deleted and made again within one batch, as a build replaces its
        /// outputs.
        case modified = 1
        case deleted = 2
        /// Changes were lost — the kernel's queue overflowed, or a recursive
        /// watch ran out of folders to watch. `path` is the watch's first
        /// path; look again at whatever matters under it.
        case overflow = 3
    }

    /// Absolute, links resolved, on the model's machine.
    public var path: String
    public var kind: Kind

    public init(path: String, kind: Kind) {
        self.path = path
        self.kind = kind
    }

    /// A batch: per change, its kind, the path's length as a little-endian
    /// UInt16, then the path's UTF-8 bytes.
    public static func encode(_ changes: [FileChange]) -> [UInt8] {
        var bytes: [UInt8] = []
        for change in changes {
            let path = Array(change.path.utf8.prefix(Int(UInt16.max)))
            bytes.append(change.kind.rawValue)
            bytes.append(UInt8(truncatingIfNeeded: path.count))
            bytes.append(UInt8(truncatingIfNeeded: path.count >> 8))
            bytes.append(contentsOf: path)
        }
        return bytes
    }

    /// nil when `bytes` is not a whole batch.
    public static func decode(_ bytes: [UInt8]) -> [FileChange]? {
        var changes: [FileChange] = []
        var index = 0
        while index < bytes.count {
            guard index + 3 <= bytes.count, let kind = Kind(rawValue: bytes[index]) else { return nil }
            let length = Int(bytes[index + 1]) | Int(bytes[index + 2]) << 8
            index += 3
            guard index + length <= bytes.count else { return nil }
            changes.append(FileChange(path: String(decoding: bytes[index..<(index + length)], as: UTF8.self), kind: kind))
            index += length
        }
        return changes
    }
}
