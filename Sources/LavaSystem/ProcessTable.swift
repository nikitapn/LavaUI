import Foundation
#if canImport(Glibc)
import Glibc
#elseif canImport(Darwin)
import Darwin
#endif

/// What the system knows about another process: `/proc` on Linux, libproc on
/// macOS.
package enum ProcessTable {
    package static func parent(of pid: Int32) -> Int32? {
        #if canImport(Darwin)
        var info = proc_bsdinfo()
        let size = Int32(MemoryLayout<proc_bsdinfo>.size)
        guard proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, size) == size else { return nil }
        return Int32(bitPattern: info.pbi_ppid)
        #else
        // The fourth field of `/proc/<pid>/stat`. The name in parentheses may
        // itself hold spaces and parentheses, so the fields are counted from
        // the last `)`.
        guard let stat = try? String(contentsOfFile: "/proc/\(pid)/stat", encoding: .utf8),
              let close = stat.lastIndex(of: ")") else { return nil }
        let fields = stat[stat.index(after: close)...].split(separator: " ")
        return fields.count > 1 ? Int32(fields[1]) : nil
        #endif
    }

    /// The files `pid` has open and holds a lock on.
    package static func lockedFiles(of pid: Int32) -> [String] {
        #if canImport(Darwin)
        let entry = MemoryLayout<proc_fdinfo>.stride
        let needed = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, nil, 0)
        guard needed > 0 else { return [] }
        var list = [proc_fdinfo](repeating: proc_fdinfo(), count: Int(needed) / entry + 8)
        let got = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, &list, Int32(list.count * entry))
        guard got > 0 else { return [] }
        return list.prefix(Int(got) / entry).compactMap { fd in
            guard fd.proc_fdtype == UInt32(PROX_FDTYPE_VNODE) else { return nil }
            var info = vnode_fdinfowithpath()
            let size = Int32(MemoryLayout<vnode_fdinfowithpath>.size)
            guard proc_pidfdinfo(pid, fd.proc_fd, PROC_PIDFDVNODEPATHINFO, &info, size) == size else { return nil }
            let path = withUnsafeBytes(of: &info.pvip.vip_path) { raw in
                String(decoding: raw.prefix { $0 != 0 }, as: UTF8.self)
            }
            return isLocked(path) ? path : nil
        }
        #else
        let files = FileManager.default
        guard let entries = try? files.contentsOfDirectory(atPath: "/proc/\(pid)/fd") else { return [] }
        return entries.compactMap { fd in
            guard let path = try? files.destinationOfSymbolicLink(atPath: "/proc/\(pid)/fd/\(fd)"),
                  let info = try? String(contentsOfFile: "/proc/\(pid)/fdinfo/\(fd)", encoding: .utf8),
                  info.split(whereSeparator: \.isNewline).contains(where: { $0.hasPrefix("lock:") }) else {
                return nil
            }
            return path
        }
        #endif
    }

    #if canImport(Darwin)
    /// Whether someone holds a lock on the file, which macOS does not list by
    /// process: asked by trying for a shared one, given back at once.
    private static func isLocked(_ path: String) -> Bool {
        guard path.hasSuffix(".lock") else { return false }
        let fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK)
        guard fd >= 0 else { return false }
        defer { close(fd) }
        if flock(fd, LOCK_SH | LOCK_NB) == 0 { return false }
        return errno == EWOULDBLOCK
    }
    #endif
}
