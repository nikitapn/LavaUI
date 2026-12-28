import Foundation
#if canImport(Glibc)
import Glibc
#elseif canImport(Darwin)
import Darwin
#endif

/// The parts of `posix_spawn` Linux and macOS spell differently.
package enum Spawning {
    /// This process's environment, to hand to a child. Read here because a
    /// module with C++ interop finds two on Linux, Glibc's and the one the
    /// C++ library's headers bring, and cannot choose.
    package static var environment: UnsafeMutablePointer<UnsafeMutablePointer<CChar>?>! { environ }

    /// `POSIX_SPAWN_SETSID`: a session of the child's own. Not a flag to write
    /// as a number: Linux's 0x80 is `POSIX_SPAWN_START_SUSPENDED` on macOS.
    package static var newSession: Int16 {
        #if canImport(Darwin)
        Int16(POSIX_SPAWN_SETSID)
        #else
        // Glibc's overlay does not always export it.
        0x80
        #endif
    }

    /// Leaves the child nothing but standard input, output and error. Call
    /// after the file actions that set those up; `flags` go on the attributes
    /// with it, since one call to `setflags` replaces another.
    #if canImport(Darwin)
    package static func keepOnlyStdio(
        _ actions: inout posix_spawn_file_actions_t?, _ attributes: inout posix_spawnattr_t?, flags: Int16 = 0
    ) {
        // The flag closes everything not named, these too: a child that is to
        // share this process's output has to be given it.
        for fd in STDIN_FILENO...STDERR_FILENO { posix_spawn_file_actions_addinherit_np(&actions, fd) }
        posix_spawnattr_setflags(&attributes, flags | Int16(POSIX_SPAWN_CLOEXEC_DEFAULT))
    }
    #else
    package static func keepOnlyStdio(
        _ actions: inout posix_spawn_file_actions_t, _ attributes: inout posix_spawnattr_t, flags: Int16 = 0
    ) {
        posix_spawn_file_actions_addclosefrom_np(&actions, 3)
        posix_spawnattr_setflags(&attributes, flags)
    }
    #endif

    #if canImport(Darwin)
    package typealias FileActions = posix_spawn_file_actions_t?
    package typealias Attributes = posix_spawnattr_t?
    package static func fileActions() -> FileActions { nil }
    package static func attributes() -> Attributes { nil }
    #else
    package typealias FileActions = posix_spawn_file_actions_t
    package typealias Attributes = posix_spawnattr_t
    package static func fileActions() -> FileActions { .init() }
    package static func attributes() -> Attributes { .init() }
    #endif

    /// A pipe whose ends no child inherits by accident.
    package static func closedOnExecPipe(_ ends: inout [Int32]) -> Int32 {
        #if canImport(Darwin)
        // No pipe2. A child spawned between the two calls could inherit an
        // end; everything here that spawns closes what it was not given.
        guard pipe(&ends) == 0 else { return -1 }
        for end in ends { _ = fcntl(end, F_SETFD, FD_CLOEXEC) }
        return 0
        #else
        return systemPipe2(&ends, O_CLOEXEC)
        #endif
    }
}

#if !canImport(Darwin)
// Glibc's Swift overlay does not expose pipe2.
@_silgen_name("pipe2")
private func systemPipe2(_ descriptors: UnsafeMutablePointer<Int32>, _ flags: Int32) -> Int32
#endif
