#if !os(WASI)
import Foundation
#if os(macOS)
import AppKit
import UniformTypeIdentifiers
#endif

/// Native "open"/"save" file picker.
///
/// The picker is LavaExplorer, run as `LavaExplorer --choose=…` — the same
/// file manager, with a bar along the bottom for the name and the answer, so
/// Open… in any Lava app looks like the desktop it is on. It is found at
/// `LAVA_FILE_CHOOSER` (a path to the binary), next to the running app's own
/// binary (every app in this package builds into one directory), or on
/// `PATH`, in that order. Without one, `zenity` — GTK's chooser — as before;
/// `LAVA_FILE_CHOOSER=zenity` asks for it outright.
///
/// It is a subprocess either way, for the reason zenity was: a picker is a
/// window, and a client has one surface. The chosen paths come back through
/// a file named on the command line rather than stdout, which an app is free
/// to fill with anything.
///
/// Blocks the calling thread until the user picks or cancels, same as any
/// native modal dialog; call it from the main loop between frames, not from
/// a paint closure. Returns `nil` on cancel, on a platform with no backend,
/// or with no picker installed (macOS uses the system's panel, unless
/// `LAVA_FILE_CHOOSER` names another) — callers should treat all three the same way
/// ("no file chosen"), not surface them as distinct errors.
public enum FileDialog {
    /// A named group of file types the picker can restrict itself to, such as
    /// "Images" with `["png", "jpg"]`.
    public struct Filter: Sendable {
        /// The group's name as the picker shows it.
        public var name: String
        /// Extensions without the dot, such as `"png"`.
        public var extensions: [String]

        /// Creates a filter.
        public init(name: String, extensions: [String]) {
            self.name = name
            self.extensions = extensions
        }
    }

    /// Asks for one existing file. `nil` when cancelled or no picker is available.
    public static func openFile(
        title: String = "Open File", filters: [Filter] = []
    ) -> URL? {
        run(Request(mode: .open, title: title, filters: filters)).first
    }

    /// Asks for any number of existing files. Empty when cancelled or no picker is available.
    public static func openFiles(
        title: String = "Open Files", filters: [Filter] = []
    ) -> [URL] {
        run(Request(mode: .openMultiple, title: title, filters: filters))
    }

    /// Asks for one existing folder. `nil` when cancelled or no picker is
    /// available.
    public static func openFolder(title: String = "Choose Folder") -> URL? {
        run(Request(mode: .folder, title: title, filters: [])).first
    }

    /// Asks where to save a file, suggesting `defaultName`. `nil` when cancelled
    /// or no picker is available. `directory` is where it opens — the
    /// project the file belongs to — when it is a folder on this machine;
    /// otherwise wherever the last dialog left off, or the home folder.
    public static func saveFile(
        title: String = "Save File", filters: [Filter] = [], defaultName: String? = nil,
        directory: URL? = nil
    ) -> URL? {
        run(Request(mode: .save, title: title, filters: filters, defaultName: defaultName,
                    directory: directory)).first
    }

    /// The calling window's compositor surface, set by `LavaClient`: the
    /// picker opens as a dialog of it, centred over it and kept above it.
    /// Nil in a windowed app, whose picker is a dialog of nothing.
    nonisolated(unsafe) public static var parentSurface: (() -> UInt32?)?

    /// Where the next dialog opens: wherever the last one chose from, so a
    /// second Open… lands where the first left off. The process's working
    /// directory is `/` for anything a launcher started, which is nowhere.
    nonisolated(unsafe) private static var lastDirectory: String?

    struct Request: Sendable {
        enum Mode: String, Sendable { case open, openMultiple = "open-multiple", save, folder }
        var mode: Mode
        var title: String
        var filters: [Filter]
        var defaultName: String? = nil
        var directory: URL? = nil

        /// Where the dialog opens: the folder asked for if it is one here,
        /// else where the last one left off, else home.
        func start(last: String?) -> String {
            var isFolder: ObjCBool = false
            if let path = directory?.standardizedFileURL.path,
               FileManager.default.fileExists(atPath: path, isDirectory: &isFolder), isFolder.boolValue {
                return path
            }
            return last ?? NSHomeDirectory()
        }
    }

    private static func run(_ request: Request) -> [URL] {
        #if os(Linux)
        let chosen: [URL]
        if let explorer = explorerBinary() {
            chosen = runExplorer(explorer, request)
        } else {
            chosen = runZenity(request)
        }
        if let first = chosen.first {
            // A chosen folder is itself where the next dialog should start.
            lastDirectory = request.mode == .folder
                ? first.path : first.deletingLastPathComponent().path
        }
        return chosen
        #elseif os(macOS)
        if ProcessInfo.processInfo.environment["LAVA_FILE_CHOOSER"]?.isEmpty == false,
           let explorer = explorerBinary() {
            return runExplorer(explorer, request)
        }
        return MainActor.assumeIsolated { runPanel(request) }
        #else
        return []
        #endif
    }

    #if os(macOS)
    /// The system's own panel, modal to the app. The frame loop is on the main
    /// thread, which is where AppKit wants it.
    @MainActor
    private static func runPanel(_ request: Request) -> [URL] {
        let panel: NSSavePanel
        if request.mode == .save {
            panel = NSSavePanel()
            if let name = request.defaultName { panel.nameFieldStringValue = name }
        } else {
            let open = NSOpenPanel()
            open.canChooseFiles = request.mode != .folder
            open.canChooseDirectories = request.mode == .folder
            open.allowsMultipleSelection = request.mode == .openMultiple
            panel = open
        }
        panel.message = request.title
        panel.directoryURL = request.directory
        panel.allowedContentTypes = request.filters.flatMap(\.extensions)
            .compactMap { UTType(filenameExtension: $0) }
        // The filters are a suggestion, as they are with the other pickers.
        panel.allowsOtherFileTypes = true
        guard panel.runModal() == .OK else { return [] }
        if let open = panel as? NSOpenPanel { return open.urls }
        return panel.url.map { [$0] } ?? []
    }
    #endif

    // MARK: LavaExplorer

    static func explorerArguments(
        _ request: Request, output: String, start: String, parent: UInt32? = nil
    ) -> [String] {
        var args = [
            "--choose=\(request.mode.rawValue)",
            "--title=\(request.title)",
            "--output=\(output)",
        ]
        if let parent { args.append("--parent=\(parent)") }
        args += request.filters.map {
            "--filter=\($0.name)|" + $0.extensions.joined(separator: ",")
        }
        // An app that narrows the list still leaves a way to see everything.
        if !request.filters.isEmpty {
            args.append("--filter=All files|")
        }
        if let name = request.defaultName { args.append("--filename=\(name)") }
        args.append(start)
        return args
    }

    private static func runExplorer(_ binary: String, _ request: Request) -> [URL] {
        let output = NSTemporaryDirectory() + "lava-choice-\(UUID().uuidString)"
        defer { try? FileManager.default.removeItem(atPath: output) }
        let start = request.start(last: lastDirectory)
        let process = Process()
        process.executableURL = URL(fileURLWithPath: binary)
        process.arguments = explorerArguments(
            request, output: output, start: start, parent: parentSurface?()
        )
        // The explorer's own chatter is not the caller's business.
        process.standardOutput = FileHandle.nullDevice
        process.standardError = FileHandle.nullDevice
        do {
            try process.run()
        } catch {
            FileHandle.standardError.write(
                Data("FileDialog: could not start \(binary): \(error)\n".utf8)
            )
            return runZenity(request)
        }
        process.waitUntilExit()
        // The answer is the file, whatever the exit status says: a client
        // whose surface closes leaves through a watchdog with status 0.
        guard let text = try? String(contentsOfFile: output, encoding: .utf8) else { return [] }
        return text
            .split(separator: "\n", omittingEmptySubsequences: true)
            .map { URL(fileURLWithPath: String($0)) }
    }

    /// `LAVA_FILE_CHOOSER`, then beside this binary, then `PATH`.
    static func explorerBinary() -> String? {
        let env = ProcessInfo.processInfo.environment
        if let chosen = env["LAVA_FILE_CHOOSER"], !chosen.isEmpty {
            if chosen == "zenity" { return nil }
            return FileManager.default.isExecutableFile(atPath: chosen) ? chosen : nil
        }
        if let own = Bundle.main.executableURL?.resolvingSymlinksInPath() {
            let sibling = own.deletingLastPathComponent().appendingPathComponent("LavaExplorer").path
            // Not the explorer asking itself: it would open a picker inside a
            // picker, forever, if it ever called this.
            if sibling != own.path, FileManager.default.isExecutableFile(atPath: sibling) {
                return sibling
            }
        }
        return which("LavaExplorer")
    }

    // MARK: zenity

    private static func runZenity(_ request: Request) -> [URL] {
        var args = ["--file-selection", "--title=\(request.title)"]
        switch request.mode {
        case .open: break
        case .openMultiple: args += ["--multiple", "--separator=\n"]
        case .save:
            args += ["--save", "--confirm-overwrite"]
            // zenity takes the folder as the start of the name.
            let folder = request.start(last: lastDirectory)
            args.append("--filename=\(folder)/\(request.defaultName ?? "")")
        case .folder:
            args.append("--directory")
        }
        args += request.filters.map {
            "--file-filter=\($0.name) | " + $0.extensions.map { "*.\($0)" }.joined(separator: " ")
        }
        guard let zenity = which("zenity") else {
            FileHandle.standardError.write(
                Data("FileDialog: neither LavaExplorer nor zenity found\n".utf8)
            )
            return []
        }
        let process = Process()
        process.executableURL = URL(fileURLWithPath: zenity)
        process.arguments = args
        let stdout = Pipe()
        process.standardOutput = stdout
        process.standardError = Pipe()  // discard GTK theme/module warnings
        do {
            try process.run()
            process.waitUntilExit()
            // Non-zero: cancelled, or the dialog window was closed. Not an
            // error worth distinguishing from "chose nothing".
            guard process.terminationStatus == 0 else { return [] }
            let data = stdout.fileHandleForReading.readDataToEndOfFile()
            guard let text = String(data: data, encoding: .utf8) else { return [] }
            return text
                .split(separator: "\n", omittingEmptySubsequences: true)
                .map { URL(fileURLWithPath: String($0)) }
        } catch {
            FileHandle.standardError.write(
                Data("FileDialog: failed to launch zenity: \(error)\n".utf8)
            )
            return []
        }
    }

    private static func which(_ binary: String) -> String? {
        for dir in (ProcessInfo.processInfo.environment["PATH"] ?? "").split(separator: ":") {
            let candidate = "\(dir)/\(binary)"
            if FileManager.default.isExecutableFile(atPath: candidate) { return candidate }
        }
        return nil
    }
}
#endif
