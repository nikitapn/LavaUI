// lava-editor-host: what an editor on another machine talks to
// (docs/lavaeditor-remote.md). One per Unix user per machine: started by
// the editor's ssh bootstrap, it serves `EditorHost` over QUIC to clients
// whose certificates the bootstrap put in `clients.pem`, and prints its
// object reference — the only line on stdout.
//
//   lava-editor-host [--port N] [--hostname NAME] [--state DIR] [--grace SECONDS]
//                    [--idle-exit SECONDS] [--detach] [--replace] [--stop]
//
// `--grace`: how long a language server or shell runs on after the editor
// that started it lost its connection (60 s), for it to attach again.
// `--idle-exit`: how long the host waits, with no workspace open and no
// process left, before it exits (600 s); the bootstrap starts another.
//
// A second start while one runs prints the running host's reference and
// exits, so the bootstrap never has to know which case it is in.
// `--detach` serves from a new session and returns once the reference is
// printed — what an ssh command needs, which must end for the bootstrap to
// go on. `--replace` stops a running host first (one speaking another
// protocol); `--stop` only stops it.

import Foundation
#if canImport(Glibc)
import Glibc
#else
import Darwin
#endif
import LavaEditorHostAPI
import LavaEditorRemote
import LavaSystem
import NPRPC

let version = "0.1"

func fail(_ message: String, status: Int32 = 1) -> Never {
    FileHandle.standardError.write(Data("lava-editor-host: \(message)\n".utf8))
    exit(status)
}

func errorText() -> String { String(cString: strerror(errno)) }

// MARK: Arguments

var port: UInt16 = 0
var hostname: String = {
    var name = [CChar](repeating: 0, count: 256)
    gethostname(&name, name.count)
    return String(decoding: name.prefix { $0 != 0 }.map { UInt8(bitPattern: $0) }, as: UTF8.self)
}()
let environment = ProcessInfo.processInfo.environment
let home = environment["HOME"] ?? NSHomeDirectory()
var state = (environment["XDG_CONFIG_HOME"].flatMap { $0.isEmpty ? nil : $0 } ?? home + "/.config")
    + "/lava-editor-host"
var grace: TimeInterval = 60
var idleExit: TimeInterval = 600
var detach = false
var replace = false
var stopOnly = false
/// What a detached child is started with: everything but the modes.
var serveArguments: [String] = []

var arguments = CommandLine.arguments.dropFirst()
while let argument = arguments.popFirst() {
    switch argument {
    case "--port":
        guard let value = arguments.popFirst().flatMap(UInt16.init) else { fail("--port takes a number") }
        port = value
        serveArguments += [argument, String(value)]
    case "--hostname":
        guard let value = arguments.popFirst() else { fail("--hostname takes a name") }
        hostname = value
        serveArguments += [argument, value]
    case "--state":
        guard let value = arguments.popFirst() else { fail("--state takes a folder") }
        state = value
        serveArguments += [argument, value]
    case "--grace":
        guard let value = arguments.popFirst().flatMap(TimeInterval.init), value >= 0 else {
            fail("--grace takes a number of seconds")
        }
        grace = value
        serveArguments += [argument, String(value)]
    case "--idle-exit":
        guard let value = arguments.popFirst().flatMap(TimeInterval.init), value > 0 else {
            fail("--idle-exit takes a number of seconds")
        }
        idleExit = value
        serveArguments += [argument, String(value)]
    case "--detach":
        detach = true
    case "--replace":
        replace = true
    case "--stop":
        stopOnly = true
    case "--version":
        print(version)
        exit(0)
    default:
        fail("unknown argument \(argument)", status: 2)
    }
}

// MARK: One per user

umask(0o077)
guard mkdir(state, 0o700) == 0 || errno == EEXIST else {
    fail("cannot make \(state): \(errorText())")
}
let runtime = environment["XDG_RUNTIME_DIR"].flatMap { $0.isEmpty ? nil : $0 + "/lava-editor-host" } ?? state
guard mkdir(runtime, 0o700) == 0 || errno == EEXIST else {
    fail("cannot make \(runtime): \(errorText())")
}
let referenceFile = runtime + "/host.ior"
let lockFile = runtime + "/host.lock"
let lock = open(lockFile, O_RDWR | O_CREAT | O_CLOEXEC, 0o600)
guard lock >= 0 else { fail("cannot open the lock: \(errorText())") }

/// Ends the running host, if one is: the lock holds its pid.
func stopRunning() {
    guard flock(lock, LOCK_EX | LOCK_NB) != 0 else {
        flock(lock, LOCK_UN)
        return
    }
    let text = (try? String(contentsOfFile: lockFile, encoding: .utf8)) ?? ""
    guard let pid = pid_t(text.trimmingCharacters(in: .whitespacesAndNewlines)), pid > 0 else {
        fail("a host holds \(lockFile) but did not write its pid")
    }
    kill(pid, SIGTERM)
    for _ in 0..<100 {
        if flock(lock, LOCK_EX | LOCK_NB) == 0 {
            flock(lock, LOCK_UN)
            return
        }
        usleep(50_000)
    }
    fail("the running host (pid \(pid)) did not stop")
}

if stopOnly || replace { stopRunning() }
if stopOnly { exit(0) }

if detach {
    // This process returns once the reference is printed; the host itself
    // is a child in a session of its own, so the ssh command that ran this
    // can end without taking it along. Its stderr goes to host.log.
    var pipeEnds: [Int32] = [0, 0]
    guard pipe(&pipeEnds) == 0 else { fail("pipe: \(errorText())") }
    let log = open(state + "/host.log", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0o600)
    #if canImport(Darwin)
    var actions: posix_spawn_file_actions_t?
    var attributes: posix_spawnattr_t?
    #else
    var actions = posix_spawn_file_actions_t()
    var attributes = posix_spawnattr_t()
    #endif
    posix_spawn_file_actions_init(&actions)
    posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0)
    posix_spawn_file_actions_adddup2(&actions, pipeEnds[1], 1)
    if log >= 0 { posix_spawn_file_actions_adddup2(&actions, log, 2) }
    // Nothing else the starter had open goes along: a descriptor of the
    // ssh session's own pipes held by the host keeps that session — and the
    // bootstrap waiting on it — open for as long as the host runs.
    #if canImport(Darwin)
    let flags = POSIX_SPAWN_SETSID | POSIX_SPAWN_CLOEXEC_DEFAULT
    #else
    posix_spawn_file_actions_addclosefrom_np(&actions, 3)
    let flags = POSIX_SPAWN_SETSID
    #endif
    posix_spawnattr_init(&attributes)
    posix_spawnattr_setflags(&attributes, Int16(flags))
    let executable = ExecutablePath.own ?? CommandLine.arguments[0]
    let argv = ([executable] + serveArguments).map { strdup($0) } + [nil]
    var child: pid_t = 0
    let spawned = posix_spawn(&child, executable, &actions, &attributes, argv, Spawning.environment)
    guard spawned == 0 else { fail("cannot start the host: \(String(cString: strerror(spawned)))") }
    close(pipeEnds[1])
    var line = Data()
    var byte: UInt8 = 0
    while read(pipeEnds[0], &byte, 1) == 1, byte != UInt8(ascii: "\n") { line.append(byte) }
    guard !line.isEmpty else {
        fail("the host did not start; see \(state)/host.log")
    }
    FileHandle.standardOutput.write(line + Data("\n".utf8))
    exit(0)
}

let trustedFile = runtime + "/host.trusted"

if flock(lock, LOCK_EX | LOCK_NB) != 0 {
    // Running already. The bootstrap may just have added a client to
    // clients.pem, which a running host has not read: it reloads on SIGHUP
    // and says so in host.trusted, which is waited for before anyone is
    // told where to connect.
    let text = (try? String(contentsOfFile: lockFile, encoding: .utf8)) ?? ""
    let running = pid_t(text.trimmingCharacters(in: .whitespacesAndNewlines)) ?? 0
    // Another build of the host: this one takes its place, or a fix never
    // reaches a machine whose host keeps running. (Two laptops with
    // different builds would take turns; rare enough for now.)
    let ownBinary = ExecutablePath.own
    if running > 0, let theirs = ExecutablePath.of(running),
       let ownBinary, theirs != ownBinary {
        stopRunning()
    }
    if running > 0, flock(lock, LOCK_EX | LOCK_NB) != 0 {
        let pid = running
        let before = try? String(contentsOfFile: trustedFile, encoding: .utf8)
        kill(pid, SIGHUP)
        for _ in 0..<60 {
            if let now = try? String(contentsOfFile: trustedFile, encoding: .utf8), now != before { break }
            // A host from before SIGHUP meant reload ends on it instead:
            // this one serves in its place.
            if flock(lock, LOCK_EX | LOCK_NB) == 0 { break }
            usleep(50_000)
        }
    }
    if flock(lock, LOCK_EX | LOCK_NB) != 0 {
        // Its reference, once it has written one.
        for _ in 0..<50 {
            if let running = try? String(contentsOfFile: referenceFile, encoding: .utf8), !running.isEmpty {
                print(running.trimmingCharacters(in: .whitespacesAndNewlines))
                exit(0)
            }
            usleep(100_000)
        }
        fail("another host holds \(runtime)/host.lock but published no reference")
    }
}
// The pid, for `--stop` and `--replace` to find.
ftruncate(lock, 0)
_ = "\(getpid())\n".withCString { write(lock, $0, strlen($0)) }

// MARK: Certificates

let clients = state + "/clients.pem"
let certificate = state + "/host.pem"
let key = state + "/host.key"

guard let trusted = try? String(contentsOfFile: clients, encoding: .utf8),
      trusted.contains("BEGIN CERTIFICATE") else {
    fail("no trusted clients in \(clients); the editor's ssh bootstrap adds them")
}

// Self-signed: the editor pins this certificate itself, so no authority is
// involved. Made again if an older one shares its subject with other hosts'.
do {
    try SelfSignedCertificate.ensure(certificate: URL(fileURLWithPath: certificate),
                                     key: URL(fileURLWithPath: key), name: HostCertificate.serverName,
                                     alternativeName: HostCertificate.serverName)
} catch {
    fail("cannot make the host's certificate: \(error)")
}

// MARK: Serving

/// A UDP port nothing is bound to now. Racy, as any such choice is; the
/// listener failing to bind is reported below.
func freePort() -> UInt16 {
    #if canImport(Darwin)
    let datagram = SOCK_DGRAM
    #else
    let datagram = Int32(SOCK_DGRAM.rawValue)
    #endif
    let fd = socket(AF_INET, datagram, 0)
    guard fd >= 0 else { return 0 }
    defer { close(fd) }
    var address = sockaddr_in()
    address.sin_family = sa_family_t(AF_INET)
    var length = socklen_t(MemoryLayout<sockaddr_in>.size)
    let bound = withUnsafeMutablePointer(to: &address) { pointer in
        pointer.withMemoryRebound(to: sockaddr.self, capacity: 1) { address in
            bind(fd, address, length) == 0 && getsockname(fd, address, &length) == 0
        }
    }
    return bound ? UInt16(bigEndian: address.sin_port) : 0
}

if port == 0 { port = freePort() }
guard port != 0 else { fail("found no free UDP port; pass --port") }

/// What serves, held where stopping can let go of it: the runtime's
/// teardown is what tells every client the connection is over.
final class Serving: @unchecked Sendable {
    var rpc: Rpc?
    var server: EditorHostServer?
}
let serving = Serving()
// This process was started by a non-interactive ssh command, whose PATH has
// little: ripgrep in ~/.cargo/bin, a toolchain in /opt, are on a login
// shell's. Read once, before anything runs: the host's own searches use its
// PATH, and language servers start with the whole environment.
let login = loginEnvironment()
if let path = login?["PATH"] { setenv("PATH", path, 1) }
do {
    let rpc = try RpcBuilder()
        .setLogLevel(.warn)
        .withHostname(hostname)
        .withQuic(port)
        .ssl(certFile: certificate, keyFile: key)
        .requireClientCertificates(caFile: clients)
        .build()
    try rpc.startThreadPool(8)
    serving.rpc = rpc
    let processes = HostProcessTable(grace: grace, environment: { login })
    let extensions = HostExtensionTable(grace: grace, environment: { login })
    serving.server = try EditorHostServer(rpc: rpc, flags: .quic, version: version,
                                          processes: processes, extensions: extensions)
} catch {
    fail("cannot serve on UDP port \(port): \(error)")
}

let reference = serving.server!.reference.toString()
do {
    let temporary = referenceFile + ".new"
    try Data((reference + "\n").utf8).write(to: URL(fileURLWithPath: temporary))
    guard rename(temporary, referenceFile) == 0 else { throw POSIXError(.EIO) }
} catch {
    fail("cannot write \(referenceFile): \(error)")
}
FileHandle.standardOutput.write(Data((reference + "\n").utf8))
// Detached, stdout was the starter's pipe, which is gone once it has the
// line.
let devNull = open("/dev/null", O_WRONLY)
if devNull >= 0 { dup2(devNull, 1) }

// SIGHUP: clients.pem (or the host's own certificate) changed — read them
// again, then say so, for the starter waiting on it.
Foundation.signal(SIGHUP, SIG_IGN)
let reload = DispatchSource.makeSignalSource(signal: SIGHUP, queue: .main)
reload.setEventHandler {
    if serving.rpc?.reloadCertificates() == false {
        FileHandle.standardError.write(Data("lava-editor-host: could not reload \(clients)\n".utf8))
    }
    try? Data("\(UInt64.random(in: 0...UInt64.max))\n".utf8)
        .write(to: URL(fileURLWithPath: trustedFile), options: .atomic)
}
reload.resume()

// Until told to stop, or idle for `idleExit`. Clients are told the
// connection is over — the runtime's teardown closes each one — so an editor
// reconnects at once rather than when its idle timeout notices. The lock
// goes with the process.
func shutDown() -> Never {
    unlink(referenceFile)
    serving.server = nil
    serving.rpc = nil
    exit(0)
}
let stops = [SIGTERM, SIGINT].map { signal in
    Foundation.signal(signal, SIG_IGN)
    let source = DispatchSource.makeSignalSource(signal: signal, queue: .main)
    source.setEventHandler { shutDown() }
    source.resume()
    return source
}

// Idle: no window, no process. Looked at a few times per period rather than
// told, which is precise enough for minutes. Starting counts as a moment of
// activity, so the bootstrap's editor has the whole period to connect.
var idleSince = Date()
let idleTimer = DispatchSource.makeTimerSource(queue: .main)
let idleCheck = min(5, idleExit / 4)
idleTimer.schedule(deadline: .now() + idleCheck, repeating: idleCheck)
idleTimer.setEventHandler {
    guard serving.server?.isIdle == true else {
        idleSince = Date()
        return
    }
    if Date().timeIntervalSince(idleSince) >= idleExit {
        FileHandle.standardError.write(Data("lava-editor-host: idle for \(Int(idleExit)) s, exiting\n".utf8))
        shutDown()
    }
}
idleTimer.resume()

withExtendedLifetime((stops, reload, idleTimer)) {
    dispatchMain()
}
