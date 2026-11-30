// lava-editor-host: what an editor on another machine talks to
// (docs/lavaeditor-remote.md). One per Unix user per machine: started by
// the editor's ssh bootstrap, it serves `EditorHost` over QUIC to clients
// whose certificates the bootstrap put in `clients.pem`, and prints its
// object reference — the only line on stdout.
//
//   lava-editor-host [--port N] [--hostname NAME] [--state DIR]
//
// A second start while one runs prints the running host's reference and
// exits, so the bootstrap never has to know which case it is in.

import Foundation
import Glibc
import LavaEditorHostAPI
import LavaEditorRemote
import NPRPC

let version = "0.1"

func fail(_ message: String, status: Int32 = 1) -> Never {
    FileHandle.standardError.write(Data("lava-editor-host: \(message)\n".utf8))
    exit(status)
}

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

var arguments = CommandLine.arguments.dropFirst()
while let argument = arguments.popFirst() {
    switch argument {
    case "--port":
        guard let value = arguments.popFirst().flatMap(UInt16.init) else { fail("--port takes a number") }
        port = value
    case "--hostname":
        guard let value = arguments.popFirst() else { fail("--hostname takes a name") }
        hostname = value
    case "--state":
        guard let value = arguments.popFirst() else { fail("--state takes a folder") }
        state = value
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
    fail("cannot make \(state): \(String(cString: strerror(errno)))")
}
let runtime = environment["XDG_RUNTIME_DIR"].flatMap { $0.isEmpty ? nil : $0 + "/lava-editor-host" } ?? state
guard mkdir(runtime, 0o700) == 0 || errno == EEXIST else {
    fail("cannot make \(runtime): \(String(cString: strerror(errno)))")
}
let referenceFile = runtime + "/host.ior"
let lock = open(runtime + "/host.lock", O_RDWR | O_CREAT | O_CLOEXEC, 0o600)
guard lock >= 0 else { fail("cannot open the lock: \(String(cString: strerror(errno)))") }
if flock(lock, LOCK_EX | LOCK_NB) != 0 {
    // Running already: its reference, once it has written one.
    for _ in 0..<50 {
        if let running = try? String(contentsOfFile: referenceFile, encoding: .utf8), !running.isEmpty {
            print(running.trimmingCharacters(in: .whitespacesAndNewlines))
            exit(0)
        }
        usleep(100_000)
    }
    fail("another host holds \(runtime)/host.lock but published no reference")
}

// MARK: Certificates

let clients = state + "/clients.pem"
let certificate = state + "/host.pem"
let key = state + "/host.key"

guard let trusted = try? String(contentsOfFile: clients, encoding: .utf8),
      trusted.contains("BEGIN CERTIFICATE") else {
    fail("no trusted clients in \(clients); the editor's ssh bootstrap adds them")
}

if access(certificate, R_OK) != 0 || access(key, R_OK) != 0 {
    // Self-signed: the editor pins this certificate itself, so no
    // authority is involved.
    let openssl = Process()
    openssl.executableURL = URL(fileURLWithPath: "/usr/bin/env")
    openssl.arguments = ["openssl", "req", "-x509", "-newkey", "ec",
                         "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes", "-days", "3650",
                         "-subj", "/CN=\(HostCertificate.serverName)",
                         "-addext", "subjectAltName=DNS:\(HostCertificate.serverName)",
                         "-keyout", key, "-out", certificate]
    openssl.standardOutput = FileHandle.nullDevice
    openssl.standardError = FileHandle.nullDevice
    do {
        try openssl.run()
        openssl.waitUntilExit()
    } catch {
        fail("cannot run openssl to make the host's certificate: \(error)")
    }
    guard openssl.terminationStatus == 0 else { fail("openssl could not make the host's certificate") }
}

// MARK: Serving

/// A UDP port nothing is bound to now. Racy, as any such choice is; the
/// listener failing to bind is reported below.
func freePort() -> UInt16 {
    let fd = socket(AF_INET, Int32(SOCK_DGRAM.rawValue), 0)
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

let rpc: Rpc
let server: EditorHostServer
do {
    rpc = try RpcBuilder()
        .setLogLevel(.warn)
        .withHostname(hostname)
        .withQuic(port)
        .ssl(certFile: certificate, keyFile: key)
        .requireClientCertificates(caFile: clients)
        .build()
    try rpc.startThreadPool(8)
    server = try EditorHostServer(rpc: rpc, flags: .quic, version: version)
} catch {
    fail("cannot serve on UDP port \(port): \(error)")
}

let reference = server.reference.toString()
do {
    let temporary = referenceFile + ".new"
    try Data((reference + "\n").utf8).write(to: URL(fileURLWithPath: temporary))
    guard rename(temporary, referenceFile) == 0 else { throw POSIXError(.EIO) }
} catch {
    fail("cannot write \(referenceFile): \(error)")
}
FileHandle.standardOutput.write(Data((reference + "\n").utf8))

// Until told to stop. The lock goes with the process.
let stops = [SIGTERM, SIGINT, SIGHUP].map { signal in
    Glibc.signal(signal, SIG_IGN)
    let source = DispatchSource.makeSignalSource(signal: signal, queue: .main)
    source.setEventHandler {
        unlink(referenceFile)
        exit(0)
    }
    source.resume()
    return source
}
withExtendedLifetime((rpc, server, stops)) {
    dispatchMain()
}
