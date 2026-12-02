import Foundation
import LavaEditorSettings
import LavaUI

struct EditorProfileDraft {
    let original: EditorProfile?
    var name: String
    var folder: String
    var error: String?

    init(_ profile: EditorProfile? = nil) {
        original = profile
        name = profile?.name ?? ""
        folder = profile?.folder ?? ""
    }
}

extension EditorSession {
    var profilesFile: URL { AppSettings.directoryURL.appendingPathComponent("profiles.json") }

    func reloadProfiles() throws {
        let next: EditorProfiles
        do {
            next = try EditorProfiles(data: Data(contentsOf: profilesFile), home: FindFile.homeDirectory)
        } catch let error as CocoaError where error.code == .fileReadNoSuchFile {
            next = .defaults
        }
        guard next != profiles else { return }
        if orgNotes != nil { closeNotes() }
        profiles = next
        profile = next.initial(workspace: nil, rememberedName: profile.name)
    }

    func selectProfile(_ name: String) {
        guard let profile = profiles.entries.first(where: { $0.name == name }) else { return }
        if orgNotes != nil { closeNotes() }
        self.profile = profile
        AppSettings.set(name, forKey: "editorProfileName")
    }

    func configureProfiles() {
        FocusManager.clear()
        profileDraft = EditorProfileDraft(profile)
    }

    func finishProfileDialog() {
        profileDraft = nil
        controller.focus()
    }

    func saveProfileDraft() {
        guard let draft = profileDraft else { return }
        do {
            profiles = try EditorProfiles.save(name: draft.name, notesFolder: draft.folder, replacing: draft.original,
                                               at: profilesFile, home: FindFile.homeDirectory)
            selectProfile(draft.name.trimmingCharacters(in: .whitespacesAndNewlines))
            finishProfileDialog()
        } catch { profileDraft?.error = error.localizedDescription }
    }
}
