import Foundation

#if canImport(Glibc)
import Glibc
#elseif canImport(Darwin)
import Darwin
#endif

/// Files dropped on a folder, sorted into what happens to each — before
/// anything is touched.
///
/// Planning and doing are separate on purpose. Whether a name is already
/// taken is a question the user has to answer before a byte moves; a copy
/// that discovered it halfway through would have to stop with half a drop on
/// the disk. So the plan finds every clash first, the window asks once, and
/// only then does `FileCopier` run.
public struct CopyPlan: Equatable, Sendable {
    public struct Item: Equatable, Sendable {
        public var source: String
        public var name: String
        public var isDirectory: Bool
        /// Something by this name is already in the destination — or an
        /// earlier item in the same drop will have put it there.
        public var clashes: Bool
        /// Moved rather than copied: it is on the same filesystem as the
        /// folder it was dropped on, which is when Explorer moves too. A move
        /// there is a rename — instant, and nothing is left behind twice.
        public var moves: Bool = false
        /// Must end up moved even where a rename cannot do it: Cut and Paste,
        /// or Move Here, to another disk. Copied, then the original removed.
        public var mustMove: Bool = false
        /// Copied into the folder it is already in — Copy and Paste in place.
        /// Always under a free name; there is nothing to ask about.
        public var duplicates: Bool = false
    }

    /// What a plan does with each item.
    public enum Mode: Equatable, Sendable {
        /// Copied, always.
        case copy
        /// Moved, always — across disks too.
        case move
        /// Explorer's rule for a plain drop: moved on the same filesystem as
        /// the target, copied otherwise.
        case byDevice
    }

    public enum Refusal: Equatable, Sendable {
        /// Already in the folder it was dropped on. Nothing to do, and not an
        /// error: a file let go of where it was picked up.
        case alreadyThere(String)
        /// A folder dropped on itself or on something inside it — a copy that
        /// would keep finding its own output.
        case intoItself(String)
        case missing(String)
    }

    public var directory: String
    public var items: [Item]
    public var refused: [Refusal]

    public var clashes: [Item] { items.filter(\.clashes) }
    public var moveCount: Int { items.filter(\.moves).count }

    /// With `moveWithinDevice`, an item on the target's filesystem is moved
    /// and anything else copied — Explorer's rule for a drop. `deviceOf` is
    /// injectable for the same reason it is in `TrashCan`.
    public static func make(
        sources: [String], into directory: String, source files: any FileSource,
        moveWithinDevice: Bool = false,
        deviceOf: (String) -> UInt64? = TrashCan.device(of:)
    ) -> CopyPlan {
        make(
            sources: sources, into: directory, source: files,
            mode: moveWithinDevice ? .byDevice : .copy, deviceOf: deviceOf
        )
    }

    /// `duplicateInPlace`: a `.copy` into the folder an item is already in
    /// makes a second one under a free name — Paste, and Copy Here — rather
    /// than being refused as a drop let go of where it was picked up.
    public static func make(
        sources: [String], into directory: String, source files: any FileSource,
        mode: Mode, duplicateInPlace: Bool = false,
        deviceOf: (String) -> UInt64? = TrashCan.device(of:)
    ) -> CopyPlan {
        let target = CopyPaths.normalize(directory)
        let targetDevice = mode == .byDevice ? deviceOf(target) : nil
        var plan = CopyPlan(directory: target, items: [], refused: [])
        var seen = Set<String>()
        var names = Set<String>()
        for raw in sources {
            let path = CopyPaths.normalize(raw)
            guard seen.insert(path).inserted else { continue }
            guard let entry = try? files.entry(at: path) else {
                plan.refused.append(.missing(path))
                continue
            }
            let inPlace =
                CopyPaths.normalize((path as NSString).deletingLastPathComponent) == target
            if inPlace, !(mode == .copy && duplicateInPlace) {
                plan.refused.append(.alreadyThere(path))
                continue
            }
            if entry.isDirectory, CopyPaths.contains(path, target) {
                plan.refused.append(.intoItself(path))
                continue
            }
            let name = (path as NSString).lastPathComponent
            if inPlace {
                // Its own name is taken by itself; that is not a clash to ask
                // about, just a copy that needs a name of its own.
                plan.items.append(
                    Item(
                        source: path, name: name, isDirectory: entry.isDirectory,
                        clashes: false, duplicates: true
                    )
                )
                continue
            }
            let taken = files.exists(CopyPaths.join(target, name)) || names.contains(name)
            names.insert(name)
            let moves = mode == .move
                || (targetDevice != nil && deviceOf(path) == targetDevice)
            plan.items.append(
                Item(
                    source: path, name: name, isDirectory: entry.isDirectory,
                    clashes: taken, moves: moves, mustMove: mode == .move
                )
            )
        }
        return plan
    }
}

/// What to do with every name that is already taken.
///
/// One answer for the whole drop. Asking per file is what a copy dialog does
/// when it has a progress bar to hang the question from; this window has a
/// bar across the top, and a drop of twenty photos into a folder holding
/// three of them wants one answer, not three.
public enum ClashChoice: Equatable, Sendable {
    /// A file is replaced; a folder is merged into. See `FileCopier.replace`.
    case replace
    /// Copied under a free name — "report (2).pdf".
    case keepBoth
    case skip
}

public struct CopyOutcome: Equatable, Sendable {
    public var copied = 0
    public var skipped = 0
    public var failures: [FileAccessError] = []
    /// What the copy made that was not there before — what Undo can take away
    /// again. A replaced file or a merged folder is not in it: the old one is
    /// gone, and taking the new one away would not bring it back.
    public var created: [String] = []
    /// How many items were moved; `copied` counts copies only.
    public var moved = 0
    /// Moves Undo can take back: each to a name that was free. A move that
    /// replaced something is counted but not here, like a replacing copy.
    public var moves: [FileMove] = []

    public init() {}
}

/// Free names for a copy that must not overwrite.
public enum CopyNaming {
    /// "report.pdf" → "report (2).pdf", then "(3)" and on, until `exists`
    /// says the name is free. A folder has no extension, and neither does a
    /// dotfile whose only dot is the leading one.
    public static func keepBoth(
        _ name: String, isDirectory: Bool, in directory: String,
        exists: (String) -> Bool
    ) -> String {
        let (stem, ext) = split(name, isDirectory: isDirectory)
        for n in 2...9_999 {
            let candidate = ext.isEmpty ? "\(stem) (\(n))" : "\(stem) (\(n)).\(ext)"
            if !exists(CopyPaths.join(directory, candidate)) { return candidate }
        }
        // Ten thousand copies of one name is not a folder anyone browses;
        // a unique suffix still beats refusing.
        return "\(stem) (\(UUID().uuidString.prefix(8)))" + (ext.isEmpty ? "" : ".\(ext)")
    }

    static func split(_ name: String, isDirectory: Bool) -> (String, String) {
        guard !isDirectory,
              let dot = name.lastIndex(of: "."),
              dot != name.startIndex
        else { return (name, "") }
        let ext = name[name.index(after: dot)...]
        guard !ext.isEmpty else { return (name, "") }
        return (String(name[..<dot]), String(ext))
    }
}

/// Carries out a `CopyPlan`.
///
/// Blocking, and meant for a worker thread: a folder of photos takes as long
/// as the disk takes, and a frame loop waiting on it is a window that stops
/// answering.
public enum FileCopier {
    public static func run(
        _ plan: CopyPlan, clashes choice: ClashChoice,
        fileManager: FileManager = .default
    ) -> CopyOutcome {
        var outcome = CopyOutcome()
        for item in plan.items {
            let destination = CopyPaths.join(plan.directory, item.name)
            if item.moves, move(item, to: destination, clashes: choice, plan: plan,
                                outcome: &outcome, fileManager: fileManager)
            {
                continue
            }
            do {
                guard let written = try copy(
                    item, to: destination, clashes: choice, plan: plan,
                    fileManager: fileManager
                ) else {
                    outcome.skipped += 1
                    continue
                }
                guard item.mustMove else {
                    outcome.copied += 1
                    if written.isNew { outcome.created.append(written.path) }
                    continue
                }
                // A move to another disk: the copy is whole, so the original
                // can go. If it will not, the copy stays and says why.
                do {
                    try fileManager.removeItem(atPath: item.source)
                } catch {
                    outcome.copied += 1
                    if written.isNew { outcome.created.append(written.path) }
                    throw error
                }
                outcome.moved += 1
                if written.isNew {
                    outcome.moves.append(FileMove(from: item.source, to: written.path))
                }
            } catch let error as FileAccessError {
                outcome.failures.append(error)
            } catch {
                outcome.failures.append(
                    FileAccessError(path: item.source, message: error.localizedDescription)
                )
            }
        }
        return outcome
    }

    /// Copies one item; nil when it was skipped. `isNew` is false for a
    /// replacement, which Undo cannot take back.
    private static func copy(
        _ item: CopyPlan.Item, to destination: String, clashes choice: ClashChoice,
        plan: CopyPlan, fileManager: FileManager
    ) throws -> (path: String, isNew: Bool)? {
        // Asked again rather than read off the plan: the disk may have
        // changed since, and an earlier item in this drop can have taken the
        // name.
        let taken = item.duplicates || fileManager.fileExists(atPath: destination)
        guard taken else {
            try fileManager.copyItem(atPath: item.source, toPath: destination)
            return (destination, true)
        }
        switch item.duplicates ? .keepBoth : choice {
        case .skip:
            return nil
        case .keepBoth:
            let name = CopyNaming.keepBoth(
                item.name, isDirectory: item.isDirectory, in: plan.directory,
                exists: { fileManager.fileExists(atPath: $0) }
            )
            let copy = CopyPaths.join(plan.directory, name)
            try fileManager.copyItem(atPath: item.source, toPath: copy)
            return (copy, true)
        case .replace:
            try replace(source: item.source, destination: destination, fileManager: fileManager)
            return (destination, false)
        }
    }

    /// Moves one item. False when it turned out not to be movable after all —
    /// a rename across filesystems the device check did not see, a bind mount
    /// say — and the caller copies it instead, leaving the original.
    private static func move(
        _ item: CopyPlan.Item, to destination: String, clashes choice: ClashChoice,
        plan: CopyPlan, outcome: inout CopyOutcome, fileManager: FileManager
    ) -> Bool {
        do {
            guard TrashCan.lexists(destination) else {
                guard try moveByRename(item.source, destination) else { return false }
                outcome.moved += 1
                outcome.moves.append(FileMove(from: item.source, to: destination))
                return true
            }
            switch choice {
            case .skip:
                outcome.skipped += 1
            case .keepBoth:
                let name = CopyNaming.keepBoth(
                    item.name, isDirectory: item.isDirectory, in: plan.directory,
                    exists: { TrashCan.lexists($0) }
                )
                let free = CopyPaths.join(plan.directory, name)
                guard try moveByRename(item.source, free) else { return false }
                outcome.moved += 1
                outcome.moves.append(FileMove(from: item.source, to: free))
            case .replace:
                guard try moveReplacing(item.source, destination, fileManager: fileManager)
                else { return false }
                outcome.moved += 1
            }
        } catch let error as FileAccessError {
            outcome.failures.append(error)
        } catch {
            outcome.failures.append(
                FileAccessError(path: item.source, message: error.localizedDescription)
            )
        }
        return true
    }

    /// `rename(2)`, false on EXDEV so the caller can fall back to a copy.
    static func moveByRename(_ from: String, _ to: String) throws -> Bool {
        if Foundation.rename(from, to) == 0 { return true }
        if errno == EXDEV { return false }
        throw FileAccessError(path: from, message: String(cString: strerror(errno)))
    }

    /// The move form of `replace`: a file over a file is one atomic rename; a
    /// folder over a folder is merged into, child by child, and the emptied
    /// source removed.
    static func moveReplacing(
        _ source: String, _ destination: String, fileManager: FileManager
    ) throws -> Bool {
        let sourceIsDir = TrashCan.isDirectory(source)
        let destinationIsDir = TrashCan.isDirectory(destination)
        guard sourceIsDir == destinationIsDir else {
            throw FileAccessError(
                path: destination,
                message: destinationIsDir
                    ? "A folder with that name is in the way"
                    : "A file with that name is in the way"
            )
        }
        guard sourceIsDir else { return try moveByRename(source, destination) }
        for child in try fileManager.contentsOfDirectory(atPath: source) {
            let from = CopyPaths.join(source, child)
            let to = CopyPaths.join(destination, child)
            let done = TrashCan.lexists(to)
                ? try moveReplacing(from, to, fileManager: fileManager)
                : try moveByRename(from, to)
            guard done else { return false }
        }
        try fileManager.removeItem(atPath: source)
        return true
    }

    /// Replaces `destination` with a copy of `source`.
    ///
    /// A file is replaced only once its copy is whole: copied beside the
    /// original under a hidden temporary name, then renamed over it, which is
    /// atomic. A copy that fails halfway leaves the original as it was.
    ///
    /// A folder is **merged** into rather than replaced. Replacing it
    /// wholesale deletes everything in the destination the drop did not
    /// bring, and nobody answering "replace?" about a name means that — it is
    /// also what Windows Explorer does. Clashing files inside are replaced by
    /// the same rule, all the way down.
    static func replace(
        source: String, destination: String, fileManager: FileManager
    ) throws {
        var sourceIsDir: ObjCBool = false
        var destinationIsDir: ObjCBool = false
        _ = fileManager.fileExists(atPath: source, isDirectory: &sourceIsDir)
        _ = fileManager.fileExists(atPath: destination, isDirectory: &destinationIsDir)

        if sourceIsDir.boolValue, destinationIsDir.boolValue {
            for child in try fileManager.contentsOfDirectory(atPath: source) {
                let from = CopyPaths.join(source, child)
                let to = CopyPaths.join(destination, child)
                if fileManager.fileExists(atPath: to) {
                    try replace(source: from, destination: to, fileManager: fileManager)
                } else {
                    try fileManager.copyItem(atPath: from, toPath: to)
                }
            }
            return
        }
        guard sourceIsDir.boolValue == destinationIsDir.boolValue else {
            // A folder over a file or a file over a folder is not a
            // replacement anybody asked for by name.
            throw FileAccessError(
                path: destination,
                message: destinationIsDir.boolValue
                    ? "A folder with that name is in the way"
                    : "A file with that name is in the way"
            )
        }

        let directory = (destination as NSString).deletingLastPathComponent
        let name = (destination as NSString).lastPathComponent
        let temporary = CopyPaths.join(
            directory, ".\(name).lava-copy-\(UUID().uuidString.prefix(8))"
        )
        try fileManager.copyItem(atPath: source, toPath: temporary)
        guard rename(temporary, destination) == 0 else {
            let message = String(cString: strerror(errno))
            try? fileManager.removeItem(atPath: temporary)
            throw FileAccessError(path: destination, message: message)
        }
    }
}

enum CopyPaths {
    static func normalize(_ path: String) -> String {
        let standard = URL(fileURLWithPath: path).standardizedFileURL.path
        return standard.isEmpty ? "/" : standard
    }

    static func join(_ directory: String, _ name: String) -> String {
        (directory as NSString).appendingPathComponent(name)
    }

    /// Whether `inner` is `outer` or somewhere beneath it.
    static func contains(_ outer: String, _ inner: String) -> Bool {
        if outer == "/" { return true }
        return inner == outer || inner.hasPrefix(outer + "/")
    }
}
