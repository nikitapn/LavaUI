/// What was searched for in a folder or workspace — the query and the two
/// file filters, each its own list, newest first — and stepping through it
/// from a field with Ctrl+Up and Ctrl+Down.
public struct ProjectSearchHistory: Codable, Sendable, Equatable {
    /// The most folders and workspaces remembered; the ones searched in
    /// longest ago go first (`pruned`).
    public static let folderLimit = 20

    /// When it was last added to, for `pruned`. Seconds since 1970.
    public var lastUsed: Double?

    public enum Field: String, CaseIterable, Codable, Sendable {
        case query, include, exclude
    }

    /// The most kept per field.
    public static let limit = 50

    public var query: [String]
    public var include: [String]
    public var exclude: [String]

    public init(query: [String] = [], include: [String] = [], exclude: [String] = []) {
        self.query = query
        self.include = include
        self.exclude = exclude
    }

    public subscript(field: Field) -> [String] {
        get {
            switch field {
            case .query: query
            case .include: include
            case .exclude: exclude
            }
        }
        set {
            switch field {
            case .query: query = newValue
            case .include: include = newValue
            case .exclude: exclude = newValue
            }
        }
    }

    /// Puts `value` first, once. Blank values are not history.
    public mutating func record(_ value: String, in field: Field) {
        guard !value.allSatisfy(\.isWhitespace) else { return }
        var list = self[field]
        list.removeAll { $0 == value }
        list.insert(value, at: 0)
        if list.count > Self.limit { list.removeLast(list.count - Self.limit) }
        self[field] = list
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        query = try c.decodeIfPresent([String].self, forKey: .query) ?? []
        include = try c.decodeIfPresent([String].self, forKey: .include) ?? []
        exclude = try c.decodeIfPresent([String].self, forKey: .exclude) ?? []
        lastUsed = try c.decodeIfPresent(Double.self, forKey: .lastUsed)
    }

    private enum CodingKeys: String, CodingKey { case query, include, exclude, lastUsed }

    /// Every folder's history, keeping the `folderLimit` most recently used.
    /// One never stamped counts as oldest.
    public static func pruned(_ all: [String: ProjectSearchHistory]) -> [String: ProjectSearchHistory] {
        guard all.count > folderLimit else { return all }
        let kept = all.sorted { ($0.value.lastUsed ?? 0, $1.key) > ($1.value.lastUsed ?? 0, $0.key) }
            .prefix(folderLimit)
        return Dictionary(uniqueKeysWithValues: kept.map { ($0.key, $0.value) })
    }

    /// Where a field is in its history while Ctrl+Up and Ctrl+Down walk it,
    /// as a shell's history is walked: up goes back, down comes forward, and
    /// past the newest entry is what was typed before the walk began.
    public struct Cursor: Sendable, Equatable {
        /// Into the field's list; nil while the field shows its own text.
        public private(set) var index: Int?
        /// What the field held when the walk began.
        public private(set) var draft = ""

        public init() {}

        /// The text to show after one step `older` or newer, or nil when
        /// there is nowhere to go. `current` is the field's text now.
        public mutating func step(older: Bool, in list: [String], current: String) -> String? {
            if older {
                var next = (index ?? -1) + 1
                if index == nil {
                    draft = current
                    // The newest entry is often what is already there.
                    if list.first == current { next = 1 }
                }
                guard next < list.count else { return nil }
                index = next
                return list[next]
            }
            guard let index else { return nil }
            if index == 0 || (index == 1 && list.first == draft) {
                self.index = nil
                return draft
            }
            self.index = index - 1
            return list[index - 1]
        }

        /// The field was typed into: the next walk starts from its text.
        public mutating func reset() {
            index = nil
            draft = ""
        }
    }
}
