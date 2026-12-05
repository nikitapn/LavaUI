// A `sidebarSection`: rows a model describes and the editor draws, in a
// section of the Explorer or Source Control, as it draws its own lists —
// same fonts, hover, folding and keyboard. A section is data, not a view:
// anything that needs drawing of its own belongs in a `viewSurface`.
// Stdlib only; compiled into WASI guests.

/// What the editor knows when it asks for rows: enough for a section about
/// "what is selected" or "what is open" to answer without a round trip back.
/// Paths are absolute, on the model's machine.
public struct SectionContext: Codable, Equatable, Sendable {
    public var projectRoot: String
    /// The Explorer's selected row, or Source Control's selected changes.
    public var selectedPaths: [String]
    /// The document in front; empty for a preview, a terminal, an unsaved tab.
    public var activePath: String

    public init(projectRoot: String, selectedPaths: [String] = [], activePath: String = "") {
        self.projectRoot = projectRoot
        self.selectedPaths = selectedPaths
        self.activePath = activePath
    }
}

/// How a row's label and icon are coloured: names, not colours, so the
/// editor picks the theme's shade — the same ones its own git marks use.
public enum SectionTone: UInt8, Codable, Equatable, Sendable {
    case normal = 0, dim, added, modified, deleted, conflicted, error, warning, info

    /// How loudly a folder reports it from beneath, as git's marks do: an
    /// error anywhere below outranks any number of edits. `normal` and
    /// `dim` say nothing about a folder at all.
    public var loudness: Int {
        switch self {
        case .normal, .dim: return 0
        case .info: return 1
        case .added: return 2
        case .modified: return 3
        case .warning: return 4
        case .deleted: return 5
        case .conflicted: return 6
        case .error: return 7
        }
    }
}

/// How a `fileDecorations` extension marks a file or folder in the
/// Explorer: its name's colour, a short badge, a tooltip.
public struct FileDecoration: Codable, Equatable, Sendable {
    /// Absolute, or relative to the project root; a folder's path marks the
    /// folder itself.
    public var path: String
    public var tone: SectionTone
    /// One or two characters — "3", "E", "!" — drawn before git's letter.
    /// Longer is cut.
    public var badge: String
    public var tooltip: String
    /// Whether the folders above take the tone too, as they do git's.
    public var propagates: Bool

    public init(path: String, tone: SectionTone = .normal, badge: String = "", tooltip: String = "",
                propagates: Bool = true) {
        self.path = path
        self.tone = tone
        self.badge = badge
        self.tooltip = tooltip
        self.propagates = propagates
    }
}

/// Something a row can have done to it: a button on the row under the
/// pointer when it has an icon, and an entry in its right-click menu always.
public struct SectionAction: Codable, Equatable, Sendable {
    /// Handed back in `sectionAction`.
    public var id: String
    public var title: String
    /// SVG path data in a 24-unit box, stroked as Lucide's are. Without one
    /// the action is in the menu only.
    public var icon: [String]?

    public init(id: String, title: String, icon: [String]? = nil) {
        self.id = id
        self.title = title
        self.icon = icon
    }
}

/// One row.
public struct SectionItem: Codable, Equatable, Sendable {
    /// Unique within the section, and stable: it is what keeps a row folded
    /// open, selected and scrolled to across a refresh.
    public var id: String
    public var label: String
    /// Quieter text after the label: a folder, a count, a date.
    public var description: String
    public var tooltip: String
    /// SVG path data in a 24-unit box; nil for none.
    public var icon: [String]?
    public var tone: SectionTone
    /// A short label in a pill at the row's end: "3", "M", "!".
    public var badge: String
    /// Whether it opens to rows of its own — asked for with its `id` as the
    /// parent when the user opens it.
    public var hasChildren: Bool
    /// Open the first time it is shown.
    public var startsExpanded: Bool
    /// A file to open when the row is clicked, on the model's machine;
    /// `line` and `column` one-based, 0 for wherever the tab was.
    public var openPath: String
    public var openLine: Int
    public var openColumn: Int
    public var actions: [SectionAction]

    public init(id: String, label: String, description: String = "", tooltip: String = "",
                icon: [String]? = nil, tone: SectionTone = .normal, badge: String = "",
                hasChildren: Bool = false, startsExpanded: Bool = false,
                openPath: String = "", openLine: Int = 0, openColumn: Int = 0,
                actions: [SectionAction] = []) {
        self.id = id
        self.label = label
        self.description = description
        self.tooltip = tooltip
        self.icon = icon
        self.tone = tone
        self.badge = badge
        self.hasChildren = hasChildren
        self.startsExpanded = startsExpanded
        self.openPath = openPath
        self.openLine = openLine
        self.openColumn = openColumn
        self.actions = actions
    }
}

/// What a model may tell the editor unasked, on its channel
/// (`EditorCommands.sectionChanged` in the guest SDK).
public enum ModelNotice: Codable, Equatable, Sendable {
    /// Ask again for `itemID`'s rows — nil for the whole section, every
    /// opened row included.
    case sectionChanged(commandID: String, itemID: String?)
    /// Ask again for a `fileDecorations` extension's marks.
    case decorationsChanged(commandID: String)
    /// Bytes a language server this model runs wrote for the editor's
    /// client: part of a `Content-Length`-framed stream, in order.
    case languageServerOutput(session: Int32, bytes: [UInt8])
    /// That server ended — it was told `exit` — and reads nothing more.
    case languageServerExited(session: Int32)
    /// Text for the extension's output channel `channel` in the editor's
    /// Output panel: `clear` first empties it, then `text` is added; `show`
    /// asks for the panel on that channel, which the editor grants only
    /// while the user has just asked the extension for something.
    case output(channel: String, text: String, clear: Bool, show: Bool)
}
