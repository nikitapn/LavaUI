import Foundation

/// The certificates remote workspaces make for themselves: a laptop's, which
/// a host lists in `clients.pem`, and a host's, which a laptop pins in
/// `hosts.pem`. Self-signed, since each is trusted by being handed over
/// through ssh rather than by who signed it.
///
/// **Every one has a subject of its own.** A bundle of self-signed trust
/// anchors is searched by subject name, and OpenSSL tries only the first
/// anchor with a matching name: two laptops both called `laptop`, or two
/// hosts both `lava-editor-host`, and only the first of each could ever
/// connect (`openssl verify -CAfile both.pem second.pem` fails). So the
/// subject carries a random `serialNumber` beside the name; a host is still
/// checked by its `subjectAltName`.
public enum SelfSignedCertificate {
    /// Makes `certificate` and `key` unless a usable pair is there — one
    /// whose subject is unique, as above. `alternativeName`: a DNS name for
    /// the certificate to be checked against.
    public static func ensure(certificate: URL, key: URL, name: String,
                              alternativeName: String? = nil) throws {
        let manager = FileManager.default
        if manager.fileExists(atPath: key.path), let subject = subject(of: certificate),
           subject.contains("serialNumber") {
            return
        }
        let safe = String(name.map { $0.isLetter || $0.isNumber || "-_. ".contains($0) ? $0 : "_" })
        let serial = String(UInt64.random(in: 0...UInt64.max), radix: 16)
        var arguments = ["openssl", "req", "-x509", "-newkey", "ec",
                         "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes", "-days", "3650",
                         "-subj", "/CN=\(safe.isEmpty ? "lava" : safe)/serialNumber=\(serial)",
                         "-keyout", key.path, "-out", certificate.path]
        if let alternativeName {
            arguments += ["-addext", "subjectAltName=DNS:\(alternativeName)"]
        }
        guard run(arguments) != nil else {
            throw HostUnreachable(message: "openssl could not make \(certificate.path)")
        }
        chmod(key.path, 0o600)
    }

    /// `openssl x509 -subject`'s line for the certificate at `url`.
    static func subject(of url: URL) -> String? {
        run(["openssl", "x509", "-noout", "-subject", "-in", url.path])
    }

    private static func run(_ arguments: [String]) -> String? {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/usr/bin/env")
        process.arguments = arguments
        let output = Pipe()
        process.standardOutput = output
        process.standardError = FileHandle.nullDevice
        guard (try? process.run()) != nil else { return nil }
        let data = output.fileHandleForReading.readDataToEndOfFile()
        process.waitUntilExit()
        return process.terminationStatus == 0 ? String(decoding: data, as: UTF8.self) : nil
    }
}
