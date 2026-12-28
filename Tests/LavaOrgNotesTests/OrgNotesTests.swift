import Foundation
import Testing
import LavaOrgNotes
import LavaEditorSettings

/// Under the temporary folder's real name: macOS has it behind a link, and
/// lists a folder's files by the real one.
private func scratchFolder() throws -> URL {
    let made = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
    try FileManager.default.createDirectory(at: made, withIntermediateDirectories: true)
    guard let real = realpath(made.path, nil) else { return made }
    defer { free(real) }
    return URL(fileURLWithPath: String(cString: real), isDirectory: true)
}

@Test func fileGraphSurvivesRenamesAndCacheRebuilds() throws {
    let tmp = try scratchFolder()
    defer { try? FileManager.default.removeItem(at: tmp) }
    let root = tmp.appendingPathComponent("notes")
    let cache = tmp.appendingPathComponent("cache/test.sqlite")
    let db = try OrgIndex(root: root, cache: cache)
    let dest = try db.create(title: "Destination")
    let source = try db.create(title: "Original")
    let body = ":PROPERTIES:\n:ID: \(source.id)\n:END:\n#+title: Original\n😀 [[id:\(dest.id)][target]]\n#+begin_src\n[[id:example]]\n#+end_src"
    try body.write(to: source.url, atomically: true, encoding: .utf8)
    try db.refresh()
    #expect(try db.search(.backlinks(dest.id)).first?.line == 5)
    #expect(try db.search(.backlinks("example")).isEmpty)
    #expect(try db.search(.body("😀")).first?.url == source.url)
    #expect(OrgFile.linkID(in: "😀 [[id:abc][target]]", at: 15) == "abc")
    #expect(OrgFile("* Heading\n:PROPERTIES:\n:ID: heading\n:END:").id == nil)
    let renamed = root.appendingPathComponent("renamed.org")
    try FileManager.default.moveItem(at: dest.url, to: renamed)
    try db.refresh()
    #expect(try db.search(.target(dest.id)).map(\.url) == [renamed])
    let rebuilt = try OrgIndex(root: root, cache: tmp.appendingPathComponent("fresh.sqlite"))
    try rebuilt.refresh()
    #expect(try rebuilt.search(.backlinks(dest.id)).first?.url == source.url)
    try FileManager.default.removeItem(at: source.url)
    try db.refresh()
    #expect(try db.search(.backlinks(dest.id)).isEmpty)
}

@Test func unicodeSearchAndConflictingIDs() throws {
    let tmp = try scratchFolder()
    defer { try? FileManager.default.removeItem(at: tmp) }
    let root = tmp.appendingPathComponent("notes")
    let db = try OrgIndex(root: root, cache: tmp.appendingPathComponent("cache/test.sqlite"))
    let note = try db.create(title: "Заметка")
    try FileManager.default.copyItem(at: note.url, to: root.appendingPathComponent("copy.org"))
    let plain = root.appendingPathComponent("plain.org")
    try "Straße 100%_\n* Section\n:PROPERTIES:\n:ID: other\n:END:".write(to: plain, atomically: true, encoding: .utf8)
    try db.refresh()
    #expect(try db.search(.titles("ЗАМЕТКА")).count == 2)
    #expect(try db.search(.target(note.id)).count == 2)
    #expect(try db.search(.target("other")).isEmpty)
    #expect(try db.search(.body("STRASSE 100%_")).first?.url == plain)
}

@Test func profileStartupOwnershipAndSeparateCaches() throws {
    let home = try scratchFolder()
    defer { try? FileManager.default.removeItem(at: home) }
    let profiles = EditorProfiles.defaults
    let personal = profiles.initial(workspace: nil, rememberedName: nil)
    let work = profiles.initial(workspace: "  wOrK ", rememberedName: personal.name)
    #expect(profiles.initial(workspace: " Home ", rememberedName: "Work").name == "Home")
    #expect(profiles.initial(workspace: "gAmE", rememberedName: "Work").name == "Game")
    #expect(work.name == "Work")
    #expect(profiles.initial(workspace: "Other", rememberedName: work.name) == work)
    #expect(profiles.initial(workspace: nil, rememberedName: "removed") == personal)
    for profile in [personal, work] {
        let root = profile.notesRoot(home: home)
        try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
        let url = root.appendingPathComponent("example.org")
        try ":PROPERTIES:\n:ID: same\n:END:\n#+title: \(profile.name)\n[[id:same]]".write(to: url, atomically: true, encoding: .utf8)
        #expect(profiles.notesOwner(of: url, home: home) == profile)
        try OrgIndex(root: root, cache: profile.notesCache(in: home)).refresh()
    }
    for profile in [personal, work] {
        let db = try OrgIndex(root: profile.notesRoot(home: home), cache: profile.notesCache(in: home))
        #expect(try db.search(.target("same")).map(\.title) == [profile.name])
        #expect(try db.search(.backlinks("same")).map(\.title) == [profile.name])
    }
    let alias = home.appendingPathComponent("shortcut")
    try FileManager.default.createSymbolicLink(at: alias, withDestinationURL: personal.notesRoot(home: home))
    #expect(profiles.notesOwner(of: alias.appendingPathComponent("example.org"), home: home) == personal)
    #expect(profiles.notesOwner(of: home.appendingPathComponent("orgnotes-extra/x.org"), home: home) == nil)
    let overlap = Data("""
    [{"name":"A","notesFolder":"~/orgnotes"},{"name":"B","notesFolder":"~/shortcut"}]
    """.utf8)
    #expect(throws: (any Error).self) { try EditorProfiles(data: overlap, home: home) }
}
