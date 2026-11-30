import Foundation
import NPRPC

/// Gets a host running on a machine reachable by `ssh`, and what this laptop
/// needs to talk to it (docs/lavaeditor-remote.md → Connecting). `ssh` is the
/// trust anchor: it runs with the user's own config, keys and agent, and what
/// comes back over it — the host's certificate — is pinned without asking.
///
/// 1. `uname -sm`, and whether this build's host binary is there already.
/// 2. If not, this build's `lava-editor-host` is copied into
///    `~/.cache/lava-editor-host/<hash>/` — only to a machine of the same
///    system, since the editor carries one binary.
/// 3. This laptop's certificate goes into the host's `clients.pem`, the host is
///    started or found (`--detach`), and its reference and `host.pem` come back.
/// 4. The reference is pointed at the address this laptop has for the
///    machine (`ssh -G`), whatever the host called itself.
///
/// The remote side runs only plain commands and `sh -s` scripts on stdin, so a
/// login shell that is not POSIX (fish) never parses anything that matters.
public struct SSHBootstrap: Sendable {
    /// `[user@]host`, or a `Host` alias of the user's ssh config.
    public let destination: String
    public let identity: RemoteIdentity
    /// The host binary this editor carries.
    public let hostBinary: URL
    /// `ssh`, or a stand-in (`LAVA_EDITOR_SSH`).
    public let ssh: String

    public init(destination: String, identity: RemoteIdentity = RemoteIdentity(),
                hostBinary: URL = SSHBootstrap.bundledHostBinary,
                ssh: String = ProcessInfo.processInfo.environment["LAVA_EDITOR_SSH"] ?? "ssh") {
        self.destination = destination
        self.identity = identity
        self.hostBinary = hostBinary
        self.ssh = ssh
    }

    /// `lava-editor-host` beside the running executable, unless
    /// `LAVA_EDITOR_HOST_BINARY` names another.
    public static var bundledHostBinary: URL {
        if let path = ProcessInfo.processInfo.environment["LAVA_EDITOR_HOST_BINARY"], !path.isEmpty {
            return URL(fileURLWithPath: path)
        }
        let executable = (try? FileManager.default.destinationOfSymbolicLink(atPath: "/proc/self/exe"))
            ?? CommandLine.arguments[0]
        return URL(fileURLWithPath: executable).deletingLastPathComponent()
            .appendingPathComponent("lava-editor-host")
    }

    public struct Started: Sendable {
        /// The host's reference, pointed at `address`.
        public let reference: String
        /// The address this laptop reaches the machine at.
        public let address: String
    }

    /// Runs the steps above. `replace`: stop a host already running there
    /// first — one that speaks another protocol. `progress` hears each step.
    public func start(replace: Bool = false,
                      progress: (String) -> Void = { _ in }) throws -> Started {
        guard FileManager.default.isExecutableFile(atPath: hostBinary.path) else {
            throw BootstrapError("This editor has no host binary at \(hostBinary.path).")
        }
        let hash = try Self.digest(of: hostBinary)
        let folder = ".cache/lava-editor-host/\(hash)"

        progress("Checking \(destination)…")
        let probe = try run(command: "sh -s", input: Data("""
            uname -sm
            if [ -x "$HOME/\(folder)/lava-editor-host" ]; then echo present; else echo absent; fi

            """.utf8))
        let lines = probe.split(separator: "\n").map(String.init)
        guard lines.count >= 2 else { throw BootstrapError("\(destination) answered: \(probe)") }
        if lines[1] == "absent" {
            let local = try Self.localSystem()
            guard lines[0] == local else {
                throw BootstrapError("\(destination) is \(lines[0]); this editor carries a host for \(local) only.")
            }
            progress("Copying the host to \(destination)…")
            _ = try run(command: "mkdir -p \(folder)")
            _ = try run(command: "cat > \(folder)/lava-editor-host.part",
                        input: try Data(contentsOf: hostBinary))
        }

        progress("Starting the host on \(destination)…")
        try identity.ensureCertificate(named: ProcessInfo.processInfo.hostName)
        let certificate = try String(contentsOf: identity.certificate, encoding: .utf8)
        let answer = try run(command: "sh -s", input: Data(Self.startScript(
            folder: folder, certificate: certificate, replace: replace).utf8))
        guard let referenceLine = answer.split(separator: "\n").first(where: { $0.hasPrefix("LAVA-REFERENCE ") }),
              let pemStart = answer.range(of: "LAVA-HOST-PEM\n") else {
            throw BootstrapError("The host on \(destination) did not start: \(answer.suffix(300))")
        }
        let hostCertificate = String(answer[pemStart.upperBound...])
        guard hostCertificate.contains("BEGIN CERTIFICATE") else {
            throw BootstrapError("The host on \(destination) has no certificate.")
        }
        try identity.pin(hostCertificate, for: destination)

        let address = try self.address()
        let reference = try Self.pointing(String(referenceLine.dropFirst("LAVA-REFERENCE ".count)), at: address)
        return Started(reference: reference, address: address)
    }

    /// Stops the host there, if one runs.
    public func stop() throws {
        _ = try run(command: "sh -s", input: Data("""
            for b in "$HOME"/.cache/lava-editor-host/*/lava-editor-host; do
              [ -x "$b" ] && exec "$b" --stop
            done

            """.utf8))
    }

    // MARK: -

    static func startScript(folder: String, certificate: String, replace: Bool) -> String {
        """
        set -e
        umask 077
        dir="$HOME/\(folder)"
        if [ -f "$dir/lava-editor-host.part" ]; then
          chmod 700 "$dir/lava-editor-host.part"
          mv "$dir/lava-editor-host.part" "$dir/lava-editor-host"
        fi
        state="${XDG_CONFIG_HOME:-$HOME/.config}/lava-editor-host"
        mkdir -p "$state"
        chmod 700 "$state"
        client=$(mktemp)
        cat > "$client" <<'LAVA_CLIENT_PEM'
        \(certificate.trimmingCharacters(in: .whitespacesAndNewlines))
        LAVA_CLIENT_PEM
        line=$(sed -n 2p "$client")
        if ! grep -qxF -- "$line" "$state/clients.pem" 2>/dev/null; then
          cat "$client" >> "$state/clients.pem"
        fi
        rm -f "$client"
        reference=$("$dir/lava-editor-host" --detach\(replace ? " --replace" : ""))
        echo "LAVA-REFERENCE $reference"
        echo "LAVA-HOST-PEM"
        cat "$state/host.pem"

        """
    }

    /// `ssh -G`: the address the user's config resolves the destination to.
    func address() throws -> String {
        let config = try run(arguments: ["-G", destination], input: nil)
        for line in config.split(separator: "\n") where line.hasPrefix("hostname ") {
            return String(line.dropFirst("hostname ".count)).trimmingCharacters(in: .whitespaces)
        }
        throw BootstrapError("ssh -G \(destination) named no host.")
    }

    /// `reference` with its QUIC address's host replaced by `address`.
    static func pointing(_ reference: String, at address: String) throws -> String {
        guard let object = NPRPCObject.fromString(reference) else {
            throw BootstrapError("The host printed something that is not a reference.")
        }
        var id = object.data
        let urls = id.urls.split(separator: ";").map { url -> String in
            guard url.hasPrefix("quic://"), let colon = url.lastIndex(of: ":") else { return String(url) }
            let host = address.contains(":") ? "[\(address)]" : address
            return "quic://\(host)\(url[colon...])"
        }
        id.urls = urls.joined(separator: ";") + ";"
        guard let pointed = NPRPCObject.fromObjectId(id) else {
            throw BootstrapError("No reference to \(address).")
        }
        return pointed.toString()
    }

    func run(command: String, input: Data? = nil) throws -> String {
        try run(arguments: ["-o", "BatchMode=yes", "-T", destination, command], input: input)
    }

    /// `ssh` with `arguments`; stdout, or an error with what it said on stderr.
    /// `BatchMode`, because nothing here can answer a password prompt: the
    /// user's keys or agent have to let it in.
    func run(arguments: [String], input: Data?) throws -> String {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/usr/bin/env")
        process.arguments = [ssh] + arguments
        let stdin = Pipe(), stdout = Pipe(), stderr = Pipe()
        process.standardInput = stdin
        process.standardOutput = stdout
        process.standardError = stderr
        try process.run()
        // Fed from its own thread: a large binary would fill the pipe while
        // this one is not yet reading the answer.
        let writer = stdin.fileHandleForWriting
        let feeding = Thread {
            if let input { try? writer.write(contentsOf: input) }
            try? writer.close()
        }
        feeding.start()
        let errors = Errors()
        let readErrors = DispatchSemaphore(value: 0)
        Thread {
            errors.data = stderr.fileHandleForReading.readDataToEndOfFile()
            readErrors.signal()
        }.start()
        let output = stdout.fileHandleForReading.readDataToEndOfFile()
        process.waitUntilExit()
        readErrors.wait()
        guard process.terminationStatus == 0 else {
            let said = String(decoding: errors.data, as: UTF8.self)
                .split(separator: "\n").last.map(String.init) ?? "exit status \(process.terminationStatus)"
            throw BootstrapError("ssh \(destination): \(said)")
        }
        return String(decoding: output, as: UTF8.self)
    }

    private final class Errors: @unchecked Sendable { var data = Data() }

    /// The first 16 hex digits of the binary's SHA-256: a host binary is
    /// copied again exactly when it differs.
    static func digest(of file: URL) throws -> String {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/usr/bin/env")
        process.arguments = ["openssl", "dgst", "-sha256", "-r", file.path]
        let output = Pipe()
        process.standardOutput = output
        process.standardError = FileHandle.nullDevice
        try process.run()
        let data = output.fileHandleForReading.readDataToEndOfFile()
        process.waitUntilExit()
        let hex = String(decoding: data, as: UTF8.self).prefix { $0.isHexDigit }
        guard process.terminationStatus == 0, hex.count == 64 else {
            throw BootstrapError("openssl could not hash \(file.path)")
        }
        return String(hex.prefix(16))
    }

    /// `uname -sm` of this machine.
    static func localSystem() throws -> String {
        var name = utsname()
        guard uname(&name) == 0 else { throw BootstrapError("uname failed") }
        func field<T>(_ value: T) -> String {
            withUnsafeBytes(of: value) { String(decoding: $0.prefix { $0 != 0 }, as: UTF8.self) }
        }
        return "\(field(name.sysname)) \(field(name.machine))"
    }
}

public struct BootstrapError: Error, CustomStringConvertible, LocalizedError {
    public let message: String
    init(_ message: String) { self.message = message }
    public var description: String { message }
    public var errorDescription: String? { message }
}
