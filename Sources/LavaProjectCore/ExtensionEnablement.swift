import Foundation

/// Which installed extensions are on, globally and per workspace.
///
/// Kept in the editor's own settings folder (`editor-extensions.json`),
/// never in a folder's `.lava/settings.json`: a repository someone clones
/// must not be able to turn on code its user turned off — the trust rule
/// language-server commands follow too.
///
/// An extension is on when the window's workspace says so; otherwise as the
/// global choice says; otherwise on.
public struct ExtensionEnablement: Codable, Sendable, Equatable {
    /// What a window is, for remembering choices about it. A remote folder
    /// is keyed apart from the same path here: the host's copy is another
    /// checkout, and may want other extensions.
    public enum Workspace: Hashable, Sendable {
        case workspaceFile(String)
        case folder(String)
        case remote(host: String, path: String)

        public var key: String {
            switch self {
            case .workspaceFile(let path): "workspace:" + path
            case .folder(let path): "folder:" + path
            case .remote(let host, let path): "remote:\(host):\(path)"
            }
        }
    }

    /// Where an extension's state comes from, for the manager to say.
    public enum State: Equatable, Sendable {
        case on, off
        case onInWorkspace, offInWorkspace

        public var isOn: Bool { self == .on || self == .onInWorkspace }
        public var isWorkspaceChoice: Bool { self == .onInWorkspace || self == .offInWorkspace }
    }

    public struct Choices: Codable, Sendable, Equatable {
        public var enabled: [String]
        public var disabled: [String]

        public init(enabled: [String] = [], disabled: [String] = []) {
            self.enabled = enabled
            self.disabled = disabled
        }

        var isEmpty: Bool { enabled.isEmpty && disabled.isEmpty }

        public init(from decoder: Decoder) throws {
            let c = try decoder.container(keyedBy: CodingKeys.self)
            enabled = try c.decodeIfPresent([String].self, forKey: .enabled) ?? []
            disabled = try c.decodeIfPresent([String].self, forKey: .disabled) ?? []
        }

        /// Only what is there: the file is meant to be read.
        public func encode(to encoder: Encoder) throws {
            var c = encoder.container(keyedBy: CodingKeys.self)
            if !enabled.isEmpty { try c.encode(enabled, forKey: .enabled) }
            if !disabled.isEmpty { try c.encode(disabled, forKey: .disabled) }
        }

        private enum CodingKeys: String, CodingKey { case enabled, disabled }
    }

    /// Off everywhere unless a workspace turns them on.
    public var disabled: [String]
    /// By `Workspace.key`.
    public var workspaces: [String: Choices]

    public init(disabled: [String] = [], workspaces: [String: Choices] = [:]) {
        self.disabled = disabled
        self.workspaces = workspaces
    }

    public func state(of id: String, in workspace: Workspace?) -> State {
        if let workspace, let choices = workspaces[workspace.key] {
            if choices.enabled.contains(id) { return .onInWorkspace }
            if choices.disabled.contains(id) { return .offInWorkspace }
        }
        return disabled.contains(id) ? .off : .on
    }

    public func isEnabled(_ id: String, in workspace: Workspace?) -> Bool {
        state(of: id, in: workspace).isOn
    }

    /// Turns it on or off everywhere. A workspace's own choice still wins
    /// where there is one.
    public mutating func setGlobal(_ id: String, enabled: Bool) {
        disabled.removeAll { $0 == id }
        if !enabled { disabled.append(id) }
        disabled.sort()
    }

    /// Turns it on or off for one workspace, whatever the global choice.
    public mutating func setWorkspace(_ id: String, enabled: Bool, in workspace: Workspace) {
        var choices = workspaces[workspace.key] ?? Choices()
        choices.enabled.removeAll { $0 == id }
        choices.disabled.removeAll { $0 == id }
        if enabled { choices.enabled.append(id) } else { choices.disabled.append(id) }
        choices.enabled.sort()
        choices.disabled.sort()
        workspaces[workspace.key] = choices
    }

    /// Forgets the workspace's choice, so the global one applies there.
    public mutating func useGlobal(_ id: String, in workspace: Workspace) {
        guard var choices = workspaces[workspace.key] else { return }
        choices.enabled.removeAll { $0 == id }
        choices.disabled.removeAll { $0 == id }
        workspaces[workspace.key] = choices.isEmpty ? nil : choices
    }

    /// Forgets everything about an extension, once it is uninstalled: one
    /// installed again later under the same id starts on.
    public mutating func forget(_ id: String) {
        disabled.removeAll { $0 == id }
        for key in workspaces.keys {
            workspaces[key]?.enabled.removeAll { $0 == id }
            workspaces[key]?.disabled.removeAll { $0 == id }
            if workspaces[key]?.isEmpty == true { workspaces[key] = nil }
        }
    }

    // MARK: The file

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        disabled = try c.decodeIfPresent([String].self, forKey: .disabled) ?? []
        workspaces = try c.decodeIfPresent([String: Choices].self, forKey: .workspaces) ?? [:]
    }

    private enum CodingKeys: String, CodingKey { case disabled, workspaces }

    public func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        if !disabled.isEmpty { try c.encode(disabled, forKey: .disabled) }
        if !workspaces.isEmpty { try c.encode(workspaces, forKey: .workspaces) }
    }

    /// What `url` holds; everything on when there is no file. A file that
    /// cannot be read throws, rather than turning on what it turned off.
    public static func load(from url: URL) throws -> Self {
        let data: Data
        do { data = try Data(contentsOf: url) } catch CocoaError.fileReadNoSuchFile { return Self() }
        if data.allSatisfy({ $0 == 0x20 || $0 == 0x0A || $0 == 0x09 || $0 == 0x0D }) { return Self() }
        return try JSONDecoder().decode(Self.self, from: data)
    }

    /// Written whole, through a rename, so a window reading it never sees
    /// half a file.
    public func save(to url: URL) throws {
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]
        try FileManager.default.createDirectory(at: url.deletingLastPathComponent(),
                                                withIntermediateDirectories: true)
        try encoder.encode(self).write(to: url, options: .atomic)
    }
}
