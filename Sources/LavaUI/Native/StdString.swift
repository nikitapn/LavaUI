#if os(macOS)
import CxxStdlib

extension String {
    /// A C++ string's bytes, read as UTF-8.
    ///
    /// CxxStdlib declares this very initializer, and whether the compiler sees
    /// it on macOS depends on the order it happens to load the module's
    /// imports in: a new file, or an incremental build, is enough to lose it.
    /// See AgentId.swift for the same thing on Linux. One of our own is always
    /// found.
    init(_ cxxString: std.string) {
        self.init(decoding: cxxString.lazy.map { UInt8(bitPattern: $0) }, as: UTF8.self)
    }
}
#endif
