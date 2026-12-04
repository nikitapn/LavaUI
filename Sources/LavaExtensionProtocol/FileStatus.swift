// What a model learns about a file without reading it (`file_stat`,
// `file_list_status`), and the status a ranged read checks the file still
// has (`file_read_range`). The host encodes it and the guest SDK decodes it,
// so the layout lives here, once. Stdlib only; compiled into WASI guests.

/// A file's kind, size, modification time and identity on the model's
/// machine, links followed.
public struct FileStatus: Equatable, Hashable, Sendable {
    public enum Kind: UInt8, Sendable {
        case file = 0
        case directory = 1
        /// A device, socket or pipe; or, in a listing, an entry the model
        /// may not look at (a link that leaves the workspace, or a broken one).
        case other = 2
    }

    public var kind: Kind
    public var size: UInt64
    /// Nanoseconds since the Unix epoch.
    public var modified: UInt64
    /// Changes when the file is replaced rather than written in place: a
    /// build that renames a new file over the old one keeps neither size nor
    /// time reliably different, but always changes this. The inode number.
    public var identity: UInt64

    public init(kind: Kind, size: UInt64, modified: UInt64, identity: UInt64) {
        self.kind = kind
        self.size = size
        self.modified = modified
        self.identity = identity
    }

    /// The bytes of one status: kind, then size, modified and identity as
    /// little-endian 64-bit integers.
    public static let encodedSize = 25

    /// The errno a ranged read fails with when the file no longer has the
    /// status it was asked to have. Linux's `ESTALE`, fixed here so the
    /// guest need not know the host's numbering.
    public static let staleErrno: Int32 = 116

    public var encoded: [UInt8] {
        var bytes: [UInt8] = [kind.rawValue]
        bytes.reserveCapacity(Self.encodedSize)
        for value in [size, modified, identity] {
            for shift in stride(from: 0, to: 64, by: 8) { bytes.append(UInt8(truncatingIfNeeded: value >> UInt64(shift))) }
        }
        return bytes
    }

    /// nil unless `bytes` is exactly one status with a known kind.
    public init?<Bytes: Collection>(encoded bytes: Bytes) where Bytes.Element == UInt8 {
        guard bytes.count == Self.encodedSize else { return nil }
        let raw = Array(bytes)
        guard let kind = Kind(rawValue: raw[0]) else { return nil }
        func word(_ start: Int) -> UInt64 {
            (0..<8).reduce(0) { $0 | UInt64(raw[start + $1]) << UInt64($1 * 8) }
        }
        self.init(kind: kind, size: word(1), modified: word(9), identity: word(17))
    }
}

/// One entry of `file_list_status`.
public struct FileListEntry: Equatable, Sendable {
    /// The entry's name in its folder, without a trailing "/".
    public var name: String
    public var status: FileStatus

    public init(name: String, status: FileStatus) {
        self.name = name
        self.status = status
    }

    /// A listing: per entry, the name's length as a little-endian UInt16,
    /// the name's UTF-8 bytes, then its status.
    public static func encode(_ entries: [FileListEntry]) -> [UInt8] {
        var bytes: [UInt8] = []
        for entry in entries {
            let name = Array(entry.name.utf8.prefix(Int(UInt16.max)))
            bytes.append(UInt8(truncatingIfNeeded: name.count))
            bytes.append(UInt8(truncatingIfNeeded: name.count >> 8))
            bytes.append(contentsOf: name)
            bytes.append(contentsOf: entry.status.encoded)
        }
        return bytes
    }

    /// nil when `bytes` is not a whole listing.
    public static func decode(_ bytes: [UInt8]) -> [FileListEntry]? {
        var entries: [FileListEntry] = []
        var index = 0
        while index < bytes.count {
            guard index + 2 <= bytes.count else { return nil }
            let length = Int(bytes[index]) | Int(bytes[index + 1]) << 8
            index += 2
            guard index + length + FileStatus.encodedSize <= bytes.count,
                  let status = FileStatus(encoded: bytes[(index + length)..<(index + length + FileStatus.encodedSize)])
            else { return nil }
            entries.append(FileListEntry(name: String(decoding: bytes[index..<(index + length)], as: UTF8.self),
                                         status: status))
            index += length + FileStatus.encodedSize
        }
        return entries
    }
}
