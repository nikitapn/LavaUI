import Foundation
import LavaProjectCore
import LavaUI

/// Files that change on disk while they are open — another editor saved
/// one, an agent rewrote it, a checkout replaced it.
///
/// Two halves. Every open file's folder is watched, so a clean tab reloads
/// on its own (`rereadChangedDocuments`) and a tab with unsaved edits is
/// told about it once. The project's own watch covers only the folders
/// expanded in its tree, so a file opened from elsewhere, or in a window
/// with no folder, was never re-read: it kept showing what was there when
/// it opened. And a save first checks that the file is still what the
/// buffer last matched (`EditorDocument.disk`), and asks rather than writes
/// over another program's change — the watch alone cannot promise that,
/// since an edit made the moment after a write can lose the race to it.
///
/// Watching is local only, as the project's rereads are; a remote window
/// still gets the check before a save.
final class DocumentWatch {
    var watcher: (any WorkspaceWatcher)?
    var folders: Set<String> = []
    /// The disk version each modified tab was last told about, by document
    /// id, so a build writing beside the file does not repeat the notice.
    var reported: [Int: Int] = [:]

    deinit { watcher?.stop() }
}

extension EditorSession {
    /// Watches exactly the folders open files are in. Runs on every change
    /// to `documents` — every keystroke — so it is a walk of the tabs and a
    /// set comparison until a file opens or closes.
    func rewatchDocumentFolders() {
        guard !isRemote else { return }
        let folders = Set(documents.compactMap { document in
            (document.diff?.url ?? document.url)?.standardizedFileURL.deletingLastPathComponent().path
        })
        let watch = documentWatch
        guard folders != watch.folders else { return }
        watch.folders = folders
        if watch.watcher == nil {
            let owner = DiskSessionRef(self)
            watch.watcher = files.watcher(quiet: 0.15, patience: 1.0) { changed in
                MainQueue.async { owner.session?.documentFoldersChanged(changed) }
            }
        }
        watch.watcher?.watch(folders)
    }

    /// Clean tabs in `folders` take the disk's text; a tab with unsaved
    /// edits keeps them, and is told the file changed under it.
    func documentFoldersChanged(_ folders: Set<String>) {
        rereadChangedDocuments(inFolders: folders)
        let watch = documentWatch
        let open = Set(documents.map(\.id))
        for id in watch.reported.keys where !open.contains(id) { watch.reported[id] = nil }
        for index in documents.indices where documents[index].isModified && documents[index].diff == nil {
            guard let dir = documents[index].url?.standardizedFileURL.deletingLastPathComponent().path,
                  folders.contains(dir) else { continue }
            let id = documents[index].id
            switch documents[index].diskChange(files: files) {
            case .changed(let digest):
                guard watch.reported[id] != digest else { continue }
                watch.reported[id] = digest
                notice = "\(documents[index].name) changed on disk. Your unsaved edits are kept; saving will ask first."
            case .same:
                watch.reported[id] = nil
            case .gone, .unknown:
                continue
            }
        }
    }

    /// True, with the question up, when saving `index` would overwrite
    /// another program's change to its file.
    func refuseOverwritingChangedFile(_ index: Int) -> Bool {
        guard documents[index].url != nil,
              case .changed = documents[index].diskChange(files: files) else { return false }
        if index != activeIndex { activate(index) }
        saveConflict = documents[index].id
        return true
    }

    var conflictDocument: EditorDocument? {
        documents.first { $0.id == saveConflict }
    }

    /// Writes the buffer over the file anyway.
    func overwriteChangedFile() {
        guard let id = saveConflict, let index = documents.firstIndex(where: { $0.id == id }) else {
            saveConflict = nil
            return
        }
        saveConflict = nil
        documentWatch.reported[id] = nil
        _ = saveDocument(index, overwrite: true)
    }

    /// Puts the file as it now is into the buffer, as one edit: Ctrl+Z
    /// brings back what was about to be saved.
    func takeChangedFile() {
        guard let id = saveConflict, let index = documents.firstIndex(where: { $0.id == id }) else {
            saveConflict = nil
            return
        }
        saveConflict = nil
        documentWatch.reported[id] = nil
        if index != activeIndex { activate(index) }
        revertFile()
    }

    func cancelSaveConflict() {
        saveConflict = nil
    }
}

/// Only dereferenced on the main thread. The watch must not keep the
/// session alive.
private final class DiskSessionRef: @unchecked Sendable {
    weak var session: EditorSession?
    init(_ session: EditorSession) { self.session = session }
}
