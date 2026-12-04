import LavaModelGuest

// Two `sidebarSection`s: TODOs in the Explorer and Branches in Source
// Control. Both ask git, through `HostProcess`, so on a remote folder they
// run on the host beside the files. The editor draws the rows; this only
// says what they are.

/// Lucide glyphs (ISC), as SVG path data.
private enum Glyph {
    static let file = ["M15 2H6a2 2 0 0 0-2 2v16a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2V7Z", "M14 2v4a2 2 0 0 0 2 2h4"]
    static let branch = ["M6 3v12", "M18 9a3 3 0 1 0 0-6 3 3 0 0 0 0 6z", "M6 21a3 3 0 1 0 0-6 3 3 0 0 0 0 6z",
                         "M18 9a9 9 0 0 1-9 9"]
    static let info = ["M12 22a10 10 0 1 0 0-20 10 10 0 0 0 0 20z", "M12 16v-4", "M12 8h.01"]
}

/// `git` in the workspace, its output and status; stderr is dropped.
private func git(_ arguments: [String]) async -> (status: Int32, output: String) {
    guard let process = try? HostProcess.start(["git"] + arguments) else { return (-1, "") }
    var bytes: [UInt8] = []
    for await chunk in process.output where bytes.count < 4 << 20 { bytes += chunk }
    for await _ in process.errors {}
    return (await process.exitStatus, String(decoding: bytes, as: UTF8.self))
}

private func lines(_ text: String) -> [Substring] {
    text.split(separator: "\n", omittingEmptySubsequences: true)
}

// MARK: - TODOs

/// Files with a TODO or FIXME, each opening to its lines; a click on a
/// line opens the file there.
func todoSection(parent: String?) async -> InvocationResult {
    let root = ModelHost.workspaceRoot
    if let parent {
        // A file's own lines, asked for when it is opened.
        let (status, output) = await git(["grep", "-n", "-I", "-E", "TODO|FIXME", "--", parent])
        guard status == 0 else { return InvocationResult(sectionItems: []) }
        let items = lines(output).prefix(200).compactMap { line -> SectionItem? in
            // `path:line:text`, the path being `parent`.
            let rest = line.dropFirst(parent.utf8.count + 1)
            guard let colon = rest.firstIndex(of: ":"), let number = Int(rest[..<colon]) else { return nil }
            let text = rest[rest.index(after: colon)...].trimmingPrefix(while: { $0 == " " || $0 == "\t" })
            return SectionItem(id: "\(parent):\(number)", label: String(text.prefix(160)),
                               description: "line \(number)", tone: text.contains("FIXME") ? .warning : .normal,
                               openPath: root + "/" + parent, openLine: number)
        }
        return InvocationResult(sectionItems: items)
    }
    // git grep is 1 when nothing matched, and above that when it failed —
    // not a repository, or no git at all.
    let (status, output) = await git(["grep", "-c", "-I", "-E", "TODO|FIXME"])
    if status > 1 || status < 0 { return InvocationResult(error: "TODOs are found with git grep, in a git repository.") }
    let items = lines(output).prefix(300).compactMap { line -> SectionItem? in
        guard let colon = line.lastIndex(of: ":"), let count = Int(line[line.index(after: colon)...]) else { return nil }
        let path = String(line[..<colon])
        let slash = path.lastIndex(of: "/")
        let name = slash.map { String(path[path.index(after: $0)...]) } ?? path
        let folder = slash.map { String(path[..<$0]) } ?? ""
        return SectionItem(id: path, label: name, description: folder, tooltip: path, icon: Glyph.file,
                           badge: String(count), hasChildren: true)
    }
    return InvocationResult(sectionItems: items)
}

extension Substring {
    fileprivate func trimmingPrefix(while predicate: (Character) -> Bool) -> Substring {
        var start = startIndex
        while start < endIndex, predicate(self[start]) { start = index(after: start) }
        return self[start...]
    }
}

// MARK: - Branches

/// Local branches, newest commit first; the checked-out one marked.
func branchSection() async -> InvocationResult {
    let (status, output) = await git([
        "for-each-ref", "--sort=-committerdate", "--count=100",
        "--format=%(HEAD)%00%(refname:short)%00%(subject)%00%(committerdate:relative)", "refs/heads",
    ])
    guard status == 0 else { return InvocationResult(error: "Not a git repository.") }
    let items = lines(output).map { line -> SectionItem in
        let fields = line.split(separator: "\0", omittingEmptySubsequences: false).map(String.init)
        let current = fields.first == "*"
        let name = fields.count > 1 ? fields[1] : String(line)
        let when = fields.count > 3 ? fields[3] : ""
        return SectionItem(id: name, label: name, description: when,
                           tooltip: fields.count > 2 ? fields[2] : "", icon: Glyph.branch,
                           tone: current ? .added : .normal, badge: current ? "HEAD" : "",
                           actions: [SectionAction(id: "last-commit", title: "Show Last Commit", icon: Glyph.info)])
    }
    return InvocationResult(sectionItems: items)
}

func branchAction(_ branch: String, _ action: String) async -> InvocationResult {
    guard action == "last-commit" else { return InvocationResult(error: "No action \(action).") }
    let (status, output) = await git(["log", "-1", "--format=%h %s — %an, %cr", branch, "--"])
    guard status == 0 else { return InvocationResult(error: "Could not read \(branch).") }
    return InvocationResult(message: "\(branch): " + output.trimmingSuffixNewlines())
}

extension String {
    fileprivate func trimmingSuffixNewlines() -> String {
        var text = self
        while text.last == "\n" { text.removeLast() }
        return text
    }
}

// MARK: - TODO marks

/// Files with a FIXME in the warning colour and files with only TODOs in
/// the info colour, each with its count; folders take the loudest beneath.
func todoDecorations() async -> InvocationResult {
    func counts(_ word: String) async -> [String: Int] {
        let (status, output) = await git(["grep", "-c", "-I", "-w", "--untracked", word])
        guard status == 0 else { return [:] }
        var out: [String: Int] = [:]
        for line in lines(output) {
            guard let colon = line.lastIndex(of: ":"), let n = Int(line[line.index(after: colon)...]) else { continue }
            out[String(line[..<colon])] = n
        }
        return out
    }
    let fixmes = await counts("FIXME"), todos = await counts("TODO")
    let marks = Set(fixmes.keys).union(todos.keys).sorted().map { path -> FileDecoration in
        let fixme = fixmes[path] ?? 0, todo = todos[path] ?? 0
        let total = fixme + todo
        let parts = [fixme > 0 ? "\(fixme) FIXME" : nil, todo > 0 ? "\(todo) TODO" : nil].compactMap { $0 }
        return FileDecoration(path: path, tone: fixme > 0 ? .warning : .info,
                              badge: total > 9 ? "9+" : String(total),
                              tooltip: parts.joined(separator: ", "))
    }
    return InvocationResult(fileDecorations: marks)
}
