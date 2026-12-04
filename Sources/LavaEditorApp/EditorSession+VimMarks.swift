import Foundation
import LavaText
import LavaUI

struct EditorVimMark {
    var documentID: Int?
    var file: URL?
    var position: VimMark
}

extension EditorSession {
    func vimMarkTarget(_ name: Character, in documentID: Int?) -> VimEditing.MarkTarget? {
        guard let mark = vimMarks[name] else { return nil }
        if let documentID, mark.documentID == documentID { return .here(mark.position) }
        return .otherDocument
    }

    func rebaseVimMarks(in documentID: Int, file: URL?, state: TextEditingState) {
        guard !vimMarks.isEmpty else { return }
        for (name, var mark) in vimMarks {
            if mark.documentID == nil, let file, mark.file == file {
                mark.documentID = documentID
                mark.file = nil
            }
            guard mark.documentID == documentID else { continue }
            mark.position = mark.position.rebased(in: state)
            vimMarks[name] = mark
        }
    }

    /// Keep a file mark after its tab closes without retaining the buffer.
    func archiveVimMarks(in document: EditorDocument) {
        for (name, var mark) in vimMarks where mark.documentID == document.id {
            guard let file = vimMarkFile(document) else {
                vimMarks[name] = nil
                continue
            }
            mark.position = editorStates.rebaseVimMark(mark.position, in: document.id)
            mark.documentID = nil
            mark.file = file
            vimMarks[name] = mark
        }
    }

    func jumpToVimMark(_ name: Character, linewise: Bool) {
        guard let mark = vimMarks[name] else { return }
        if let index = documents.firstIndex(where: { $0.id == mark.documentID }) {
            activate(index)
        } else if let file = mark.file {
            open([file])
        } else {
            vimMessage = "The marked buffer is closed."
            return
        }

        guard active.isLoaded, active.loadError == nil else {
            vimMessage = "Could not open the marked file."
            return
        }
        if active.isSVG, !active.showsSVGSource { toggleSVGSource() }
        vimMessage = nil
        let destination = active.id
        FrameTasks.after { [weak self] in
            guard let self, active.id == destination else { return }
            (visibleDiff?.newController ?? controller).revealVimMark(mark.position, linewise: linewise)
        }
    }

    private func vimMarkFile(_ document: EditorDocument) -> URL? {
        (document.url ?? document.diff.flatMap { $0.isEditable ? $0.url : nil })?.standardizedFileURL
    }
}
