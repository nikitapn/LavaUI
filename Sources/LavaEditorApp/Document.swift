import Foundation
import LavaEditorSyntax
import LavaProjectCore
import LavaText
import LavaUI
import LavaViewCore

/// One open file.
///
/// A struct in an array, so mutating one is an observable change to
/// `EditorSession.documents` and the window rebuilds. `text` is a `String`,
/// which is a reference underneath — moving a document around costs a retain
/// rather than a copy of the file.
struct EditorDocument: EditorTab {
    let id: Int
    /// Where it came from, and where `Save` writes. Nil for a file that has
    /// never been saved, which is what makes `Save` fall back to `Save As`.
    var url: URL?
    var text: String
    /// The parse of `text`, shared by whatever reads syntax. A reference in a
    /// value: copies of this document are the same document, and the tree
    /// follows whichever buffer asks by revision, so sharing it is safe.
    let syntax = SyntaxDocument()
    var preview: DocumentPreview?
    var diff: DiffModel?
    var tabState: EditorTabState = .open
    private(set) var picture: EditorPicture?
    private(set) var rasterInfo: WorkspaceFileInfo?
    var showsSVGSource = false

    var isSVG: Bool {
        preview == nil && diff == nil && url.map { ImageFormats.isVector(path: $0.path) } == true
    }

    var isRasterImage: Bool {
        preview == nil && diff == nil && !isSVG && url.map { ImageFormats.isImage(path: $0.path) } == true
    }

    var showsPicture: Bool { picture != nil && !showsSVGSource }

    /// Whether the buffer differs from what is on disk.
    ///
    /// A flag rather than a comparison against a kept copy of the saved text.
    /// The comparison is the obvious implementation and it is wrong twice
    /// over: it doubles the memory a large file costs, and it runs on every
    /// keystroke over the whole buffer to answer a question the keystroke
    /// already knew the answer to.
    var isModified = false

    /// Where the editor was left. Restored when this document comes back to
    /// the front — see `EditorController.restore`.
    var position: EditorPosition?

    /// False when `url` is set but the bytes have not been read yet. Opening
    /// eight files must not read eight files: only the one in front is read,
    /// and the rest when they are first selected.
    var isLoaded = true
    /// Why the last read failed. Kept so the tab can say so instead of showing
    /// an empty buffer, which looks exactly like an empty file.
    var loadError: String?
    /// Invalid UTF-8 was replaced for display, so this buffer cannot round-trip.
    private(set) var hasInvalidUTF8 = false
    /// The file this tab was loaded from is gone on disk. Saving treats it as
    /// a new file (Save As) until it is written somewhere.
    var isDeletedOnDisk = false
    /// The file as this buffer last matched it on disk: read from it, or
    /// written to it. What a save checks first, so a file another program
    /// wrote since is not silently overwritten. Nil for a buffer that never
    /// matched a file: untitled, or not read yet.
    private(set) var disk: DiskVersion?
    /// The file's own indentation, read when the file is. Not refreshed as
    /// the buffer changes: what the user types is following it, not evidence.
    private(set) var detectedIndentation: DetectedIndentation?

    /// make reads a recipe only after a tab, so spaces there are a syntax
    /// error rather than a style — whatever the file has so far.
    var requiresTabs: Bool {
        guard let url else { return false }
        let name = url.lastPathComponent.lowercased()
        return name == "makefile" || name == "gnumakefile" || url.pathExtension.lowercased() == "mk"
    }

    var saveUnavailable: String? {
        if preview != nil { return "Preview tabs are read-only." }
        if let diff { return diff.isEditable ? nil : "Comparison tabs are read-only." }
        if isRasterImage { return "Image tabs are read-only." }
        guard isLoaded else { return loadError ?? "The file has not been loaded." }
        return hasInvalidUTF8 ? "This file is read-only because it contains invalid UTF-8." : nil
    }

    /// What the tab and the title bar call it.
    var name: String { diff?.tabTitle ?? preview?.tabTitle ?? url?.lastPathComponent ?? "Untitled \(id)" }

    /// Filename used to resolve the file-type icon in the tab strip.
    var iconName: String { diff?.url?.lastPathComponent ?? url?.lastPathComponent ?? name }

    /// Directory, for telling two files of the same name apart.
    var detail: String? {
        (diff?.url ?? url)?.deletingLastPathComponent().path
    }

    var language: Language { Language.of(diff?.url ?? url) }

    var indentation: EditorIndentation {
        language.indentation(using: syntax, url: url)
    }

    /// Colours from the syntax tree, for a language with a highlight query;
    /// the lexer stands in for lines it has not answered for yet.
    var highlightSource: HighlightSource? {
        guard let language = language.syntaxLanguage(for: url), SyntaxDocument.highlights(language) else { return nil }
        return syntax
    }

    /// What the editor showing this document calls after its edits, so the
    /// tree is parsed in the background from the moment the file is shown
    /// rather than on the first Enter. Nil for a language with no grammar.
    var followBuffer: ((TextEditingState) -> Void)? {
        guard let language = language.syntaxLanguage(for: url) else { return nil }
        let syntax = syntax
        return { syntax.follow($0, language: language) }
    }

    /// Reads the file into `text`. Returns false and fills `loadError` on
    /// failure, leaving the buffer alone.
    ///
    /// Invalid UTF-8 is displayed with replacement characters in read-only mode.
    mutating func load(from files: any WorkspaceFiles) -> Bool {
        guard let url else { return true }
        if isRasterImage {
            return loadRaster(info: files.info(url, followingLinks: true))
        }
        do {
            // Stat before reading: a write between the two then looks like a
            // change to the next save, which reads and finds the same bytes,
            // rather than a recorded date that hides a newer file.
            let info = files.info(url, followingLinks: true)
            let data = try files.read(url)
            disk = DiskVersion(data, info: info)
            let decoded = String(data: data, encoding: .utf8)
            hasInvalidUTF8 = decoded == nil
            text = decoded ?? String(decoding: data, as: UTF8.self)
            detectedIndentation = DetectedIndentation.detect(in: text)
            isLoaded = true
            isModified = false
            isDeletedOnDisk = false
            loadError = nil
            picture = isSVG ? EditorPicture() : nil
            return true
        } catch {
            loadError = error.localizedDescription
            isLoaded = false
            return false
        }
    }

    @discardableResult
    mutating func loadRaster(info: WorkspaceFileInfo?) -> Bool {
        rasterInfo = info
        picture = nil
        guard info?.kind == .file else {
            isLoaded = false
            loadError = "Could not read image file."
            return false
        }
        text = ""
        picture = EditorPicture()
        isLoaded = true
        isModified = false
        loadError = nil
        return true
    }

    /// Writes `text` to `target`, adopting it as this document's file.
    ///
    /// All or nothing (`WorkspaceFiles.write`), so a failed write leaves the
    /// previous contents rather than a truncated file: the failure mode of a
    /// plain write is losing the version that was already safe on disk.
    mutating func save(to target: URL, files: any WorkspaceFiles) -> String? {
        if let saveUnavailable { return saveUnavailable }
        do {
            let data = Data(text.utf8)
            try files.write(data, to: target)
            disk = DiskVersion(data, info: files.info(target, followingLinks: true))
            if isModified { picture?.invalidate() }
            url = target
            isModified = false
            isDeletedOnDisk = false
            loadError = nil
            return nil
        } catch {
            return error.localizedDescription
        }
    }
}

extension EditorDocument {
    /// What the file is now, against what this buffer last matched — read
    /// only when its size or date moved, so asking costs a `stat` almost
    /// always. A file whose date moved and whose bytes did not (a `touch`,
    /// a checkout writing the same text) is not a change, and its new date
    /// is kept so the next question is a `stat` again.
    mutating func diskChange(files: any WorkspaceFiles) -> DiskChange {
        guard let url, let disk else { return .unknown }
        guard let info = files.info(url, followingLinks: true) else { return .gone }
        if info.size == disk.size, info.modified == disk.modified { return .same }
        guard let data = try? files.read(url) else { return .unknown }
        let now = DiskVersion(data, info: info)
        guard now.digest != disk.digest else {
            self.disk = now
            return .same
        }
        return .changed(now.digest)
    }

    /// The buffer now holds exactly `data`, which is what is on disk — after
    /// putting the disk's text back into the buffer as an edit.
    mutating func adoptDisk(_ data: Data, files: any WorkspaceFiles) {
        guard let url else { return }
        disk = DiskVersion(data, info: files.info(url, followingLinks: true))
        isDeletedOnDisk = false
    }
}

/// A file's bytes as a digest, with the size and date they were seen at.
struct DiskVersion: Equatable {
    let size: Int64
    let modified: Date?
    /// Never leaves the process, so the standard library's seeded hash will
    /// do: it is compared only with digests this process made.
    let digest: Int

    init(_ data: Data, info: WorkspaceFileInfo?) {
        size = info?.size ?? Int64(data.count)
        modified = info?.modified
        var hasher = Hasher()
        data.withUnsafeBytes { hasher.combine(bytes: $0) }
        digest = hasher.finalize()
    }
}

/// What `EditorDocument.diskChange` found.
enum DiskChange: Equatable {
    /// The bytes this buffer last matched.
    case same
    /// Other bytes — another program wrote the file. The digest says which,
    /// so one write is reported once.
    case changed(Int)
    /// Nothing is there: deleted, or moved away. Saving treats it as a new file.
    case gone
    /// Nothing to compare: the buffer never matched the file, or the file
    /// could not be read.
    case unknown
}
