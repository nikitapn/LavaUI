import Foundation
#if canImport(Darwin)
import Darwin
#endif

/// Which file a process runs, links resolved.
package enum ExecutablePath {
    package static var own: String? { of(getpid()) }

    /// Nil when there is no such process, or it is another user's.
    package static func of(_ pid: pid_t) -> String? {
        #if canImport(Darwin)
        // PROC_PIDPATHINFO_MAXSIZE, a macro Swift does not import.
        var buffer = [CChar](repeating: 0, count: 4 * Int(MAXPATHLEN))
        guard proc_pidpath(pid, &buffer, UInt32(buffer.count)) > 0 else { return nil }
        return String(cString: buffer)
        #else
        return try? FileManager.default.destinationOfSymbolicLink(atPath: "/proc/\(pid)/exe")
        #endif
    }
}
