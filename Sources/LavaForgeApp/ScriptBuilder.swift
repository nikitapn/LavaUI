import Foundation
import LavaUI

/// Builds the project's scripts whenever their sources change.
///
/// A project is a folder with a SwiftPM package in `Scripts/`, whose dynamic
/// library product is also called `Scripts` (Examples/ForgeDemo is one). This
/// side builds it and hands the result to the engine — the engine never runs
/// the compiler, so a build that hangs or fails costs it nothing, and it is
/// never asked to load a library halfway through being linked.
///
/// The sources are polled, once a second, for the newest modification time:
/// a scripts package is a handful of files, and the stat calls cost less than
/// keeping an inotify watch on every folder of a tree that can change shape.
/// Whatever saved the file — LavaEditor, a terminal, a `git checkout` — a
/// build follows.
final class ScriptBuilder: @unchecked Sendable {
    enum Event {
        case building
        /// The library, freshly built (or already up to date).
        case built(library: String)
        /// The compiler's output, errors first.
        case failed(log: String)
    }

    let package: String
    /// Main thread.
    var onEvent: ((Event) -> Void)?

    private let queue = DispatchQueue(label: "lava-forge-build")
    private var timer: DispatchSourceTimer?
    /// Touched on `queue` only.
    private var lastSeen: Date?
    private var library: String?

    init(project: String) {
        package = (project as NSString).appendingPathComponent("Scripts")
    }

    var exists: Bool {
        FileManager.default.fileExists(atPath: (package as NSString).appendingPathComponent("Package.swift"))
    }

    /// Builds now, then again on every change.
    func start() {
        let timer = DispatchSource.makeTimerSource(queue: queue)
        timer.schedule(deadline: .now(), repeating: 1.0)
        timer.setEventHandler { [weak self] in self?.poll() }
        timer.resume()
        self.timer = timer
    }

    /// Builds now whether or not anything changed.
    func buildNow() {
        queue.async { [self] in
            lastSeen = newestSource()
            build()
        }
    }

    private func poll() {
        let newest = newestSource()
        guard newest != lastSeen else { return }
        // Saved a moment ago: an editor that writes a file in two steps, or a
        // checkout touching several, settles first.
        if let newest, Date().timeIntervalSince(newest) < 0.3 { return }
        lastSeen = newest
        build()
    }

    /// On `queue`, so builds never overlap and one asked for during another
    /// waits for it.
    private func build() {
        post(.building)
        let result = run(["build", "--package-path", package, "--product", "Scripts"])
        guard result.status == 0 else {
            // Paths as the package names them, not from the root of the disk.
            let log = Self.errorsFirst(result.output).replacingOccurrences(of: package + "/", with: "")
            post(.failed(log: log))
            return
        }
        if library == nil {
            let bin = run(["build", "--package-path", package, "--show-bin-path"])
            if bin.status == 0 {
                let path = bin.output.split(separator: "\n").last.map(String.init) ?? ""
                library = (path.trimmingCharacters(in: .whitespaces) as NSString)
                    .appendingPathComponent("libScripts.so")
            }
        }
        guard let library, FileManager.default.fileExists(atPath: library) else {
            post(.failed(log: "The build finished but left no libScripts.so. The package's dynamic "
                + "library product must be named Scripts.\n\n\(result.output)"))
            return
        }
        post(.built(library: library))
    }

    private func newestSource() -> Date? {
        let fm = FileManager.default
        var newest: Date?
        func see(_ path: String) {
            guard let date = (try? fm.attributesOfItem(atPath: path))?[.modificationDate] as? Date else { return }
            if newest == nil || date > newest! { newest = date }
        }
        see((package as NSString).appendingPathComponent("Package.swift"))
        let sources = (package as NSString).appendingPathComponent("Sources")
        see(sources)
        if let walk = fm.enumerator(atPath: sources) {
            for case let relative as String in walk {
                see((sources as NSString).appendingPathComponent(relative))
            }
        }
        return newest
    }

    private func run(_ arguments: [String]) -> (status: Int32, output: String) {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/usr/bin/env")
        process.arguments = ["swift"] + arguments
        let pipe = Pipe()
        process.standardOutput = pipe
        process.standardError = pipe
        do {
            try process.run()
        } catch {
            return (-1, "Could not run swift: \(error.localizedDescription)")
        }
        let data = pipe.fileHandleForReading.readDataToEndOfFile()
        process.waitUntilExit()
        return (process.terminationStatus, String(decoding: data, as: UTF8.self))
    }

    /// The compiler's own diagnostics first — `file:line:col: error: …`,
    /// each once — then the whole log for context. SwiftPM repeats every
    /// diagnostic inside a line about the command that failed, which leads
    /// with `error:` too and says nothing a reader wants first.
    static func errorsFirst(_ output: String) -> String {
        let plain = withoutEscapes(output)
        let lines = plain.split(separator: "\n", omittingEmptySubsequences: false).map(String.init)
        var seen = Set<String>()
        let diagnostics = lines.filter { $0.contains(": error: ") && seen.insert($0).inserted }
        let errors = diagnostics.isEmpty ? lines.filter { $0.contains("error:") } : diagnostics
        guard !errors.isEmpty else { return plain }
        return errors.joined(separator: "\n") + "\n\n— full output —\n" + plain
    }

    /// Without terminal colour sequences (`ESC [ … m`), which the compiler
    /// writes even into a pipe.
    static func withoutEscapes(_ text: String) -> String {
        var out = ""
        var inEscape = false
        var sawBracket = false
        for scalar in text.unicodeScalars {
            if inEscape {
                if !sawBracket {
                    sawBracket = scalar == "["
                    if !sawBracket { inEscape = false }
                } else if (0x40...0x7e).contains(scalar.value) {
                    inEscape = false
                }
                continue
            }
            if scalar == "\u{1b}" {
                inEscape = true
                sawBracket = false
                continue
            }
            out.unicodeScalars.append(scalar)
        }
        return out
    }

    private func post(_ event: Event) {
        MainQueue.async { [self] in onEvent?(event) }
    }
}
