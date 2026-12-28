import Foundation
#if canImport(Glibc)
import Glibc
#elseif canImport(Darwin)
import Darwin
#endif

/// What the desktop session gives a program, by its name on each system.
package enum Desktop {
    /// Opens a file, folder or address with the user's application for it.
    /// Both take the target as the one argument.
    package static var openProgram: String {
        #if os(macOS)
        "open"
        #else
        "xdg-open"
        #endif
    }

    /// A folder only the user can enter, for sockets and the like:
    /// `$XDG_RUNTIME_DIR`, or macOS's per-user temporary folder. Nil when a
    /// Linux session has none.
    package static var runtimeFolder: String? {
        if let runtime = ProcessInfo.processInfo.environment["XDG_RUNTIME_DIR"], runtime.hasPrefix("/") {
            return runtime
        }
        #if os(macOS)
        // Asked of the system: TMPDIR may be anywhere.
        var buffer = [CChar](repeating: 0, count: Int(PATH_MAX))
        guard confstr(_CS_DARWIN_USER_TEMP_DIR, &buffer, buffer.count) > 0 else { return nil }
        return String(cString: buffer)
        #else
        return nil
        #endif
    }

    /// `SOCK_STREAM` as `socket` takes it.
    package static var streamSocket: Int32 {
        #if canImport(Glibc)
        Int32(SOCK_STREAM.rawValue)
        #else
        SOCK_STREAM
        #endif
    }
}
