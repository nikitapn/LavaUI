import Foundation
import LavaEditorSettings
import LavaOrgNotes
import LavaUI
import Observation

enum OrgAction: String {
    static let leaderCommands = [
        " ri": "notes.insert", " rf": "notes.find", " rc": "notes.capture",
        " rb": "notes.backlinks", " rr": "notes.random", " rv": "notes.visit", " r/": "notes.search",
    ]

    case capture = "Capture to Note"
    case visit = "Visit Note"
    case random = "Open Random Note"
    case find = "Find or Create Note"
    case search = "Search Note Text"
    case insert = "Insert Note Link"
    case follow = "Follow Note Link"
    case backlinks = "Show Backlinks"
}

@Observable
final class OrgNotesPicker: @unchecked Sendable {
    let profile: EditorProfile
    let action: OrgAction
    let document: Int
    let revision: Int
    let selectionRange: Range<Int>
    let target: String
    var query = ""
    var focused = true
    @ObservationIgnored var closeChord = ""
    var selection = 0
    var hits: [NoteHit] = []
    var message = ""
    var ready = false
    var canCreate: Bool {
        ready && (action == .find || action == .insert || action == .capture) && !query.trimmingCharacters(in: .whitespaces).isEmpty
            && !hits.contains { $0.title.caseInsensitiveCompare(query) == .orderedSame }
    }
    var count: Int { hits.count + (canCreate ? 1 : 0) }

    @ObservationIgnored private let worker = DispatchQueue(label: "lavaeditor.orgnotes", qos: .userInitiated)
    // Only the worker accesses the connection. The picker state above belongs to the UI.
    @ObservationIgnored private var index: OrgIndex?
    @ObservationIgnored private var request: DispatchWorkItem?

    init(profile: EditorProfile, action: OrgAction, document: Int, revision: Int, selection: Range<Int>, target: String) {
        self.profile = profile
        self.action = action
        self.document = document
        self.revision = revision
        selectionRange = selection
        self.target = target
    }

    func load(session: EditorSession) {
        let owner = SessionRef(session: session)
        let text = query
        request?.cancel()
        ready = false
        hits = []
        selection = 0
        message = "Searching…"
        let work = DispatchWorkItem { [weak self] in
            guard let self else { return }
            let result = Result { () throws -> [NoteHit] in
                let index = try connection()
                switch action {
                case .random: return try index.randomNote().map { [$0] } ?? []
                case .find, .insert, .visit, .capture: return try index.search(.titles(text))
                case .search: return try index.search(.body(text))
                case .follow: return try index.search(.target(target))
                case .backlinks:
                    guard try index.search(.target(target)).count <= 1 else { throw OrgError("Multiple files have this ID.") }
                    return try index.search(.backlinks(target))
                }
            }
            MainQueue.async {
                let session = owner.session
                guard session.orgNotes === self, self.query == text else { return }
                switch result {
                case .failure(let error): self.message = error.localizedDescription
                case .success(let hits):
                    self.hits = hits
                    self.ready = true
                    if self.count > 0 {
                        self.message = ""
                    } else {
                        self.message = self.action == .search && text.isEmpty ? "Enter text to search saved notes." : "No matches."
                    }
                    if self.action == .random {
                        if let hit = hits.first { session.openNote(hit) }
                        else { session.closeNotes(); session.notice = "No notes with a file-level ID." }
                    } else if self.action == .follow {
                        if hits.count == 1 { session.openNote(hits[0]) }
                        else {
                            session.closeNotes()
                            session.notice = hits.isEmpty ? "No note has this ID." : "Multiple files have this ID."
                        }
                    }
                }
            }
        }
        request = work
        worker.async(execute: work)
    }

    private func connection() throws -> OrgIndex {
        if let index { return index }
        let home = FindFile.homeDirectory
        let cache = ProcessInfo.processInfo.environment["XDG_CACHE_HOME"].flatMap {
            $0.hasPrefix("/") ? URL(fileURLWithPath: $0) : nil
        } ?? home.appendingPathComponent(".cache")
        let db = try OrgIndex(root: profile.notesRoot(home: home), cache: profile.notesCache(in: cache))
        try db.refresh()
        index = db
        return db
    }

    func choose(_ row: Int, session: EditorSession) {
        guard ready, (0..<count).contains(row) else { return }
        let hit = hits.indices.contains(row) ? hits[row] : nil
        if let hit, action != .insert { session.openNote(hit, capture: action == .capture); return }
        let owner = SessionRef(session: session)
        let title = query
        ready = false
        message = ""
        worker.async {
            let result = Result { () throws -> NoteHit in
                let db = try self.connection()
                if let hit {
                    guard !hit.id.isEmpty else { throw OrgError("This note needs a file-level ID before you can link to it.") }
                    guard try db.search(.target(hit.id)).count == 1 else { throw OrgError("Multiple notes have this ID.") }
                    return hit
                }
                return try db.create(title: title)
            }
            MainQueue.async {
                let session = owner.session
                guard session.orgNotes === self else { return }
                switch result {
                case .failure(let error):
                    self.ready = true
                    self.message = error.localizedDescription
                case .success(let hit):
                    if self.action == .insert {
                        session.closeNotes()
                        guard session.active.id == self.document, session.revision == self.revision,
                              session.active.saveUnavailable == nil else { session.notice = "The source document changed."; return }
                        let link = hit.title.contains(where: { $0 == "[" || $0 == "]" }) ? "[[id:\(hit.id)]]" : "[[id:\(hit.id)][\(hit.title)]]"
                        if !session.controller.insert(link, replacing: self.selectionRange) { session.notice = "Could not insert the note link." }
                    } else { session.openNote(hit, capture: self.action == .capture) }
                }
            }
        }
    }
}

extension EditorSession {
    func showNotes(_ action: OrgAction, linkID: String? = nil) {
        guard !isRemote else { return }
        let pos = controller.position() ?? .start
        var target = ""
        switch action {
        case .follow:
            guard let id = linkID ?? OrgFile.linkID(in: active.text, at: pos.focus) else { notice = "Place the cursor on an Org ID link."; return }
            target = id
        case .backlinks:
            guard let id = OrgFile(active.text).id else { notice = "This document has no file-level Org ID."; return }
            target = id
        default: break
        }
        let profile: EditorProfile
        switch action {
        case .follow, .insert, .backlinks:
            profile = active.url.flatMap { profiles.notesOwner(of: $0, home: FindFile.homeDirectory) } ?? self.profile
        default:
            profile = self.profile
        }
        let picker = OrgNotesPicker(profile: profile, action: action, document: active.id, revision: revision,
                                    selection: min(pos.anchor, pos.focus)..<max(pos.anchor, pos.focus), target: target)
        orgNotes = picker
        picker.load(session: self)
    }

    func closeNotes() {
        orgNotes = nil
        controller.focus()
    }

    func openNote(_ hit: NoteHit, capture: Bool = false) {
        closeNotes()
        open([hit.url], mode: .normal) {
            guard active.isLoaded else { return }
            if capture {
                let end = active.text.count
                select(end..<end)
                return
            }
            guard hit.line > 0 else { return }
            let text = active.text
            let lines = text.split(omittingEmptySubsequences: false, whereSeparator: \.isNewline)
            guard lines.indices.contains(hit.line - 1), lines[hit.line - 1] == hit.excerpt else {
                notice = "The matching line has changed."
                return
            }
            let offset = text.distance(from: text.startIndex, to: lines[hit.line - 1].startIndex)
            select(offset..<offset)
        }
    }
}
