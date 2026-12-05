// A model asking the user something through the editor's palette
// (`ModelEditor.pick`, `ModelEditor.input`), and the answer coming back as
// `EditorInvocation.promptAnswer`. Stdlib only; compiled into WASI guests.

/// One row to pick.
public struct PickItem: Codable, Equatable, Sendable {
    /// What the answer is: unique among the rows.
    public var id: String
    /// What is matched against what the user types.
    public var label: String
    /// Quieter text after the label: a path, a kind, a count.
    public var description: String?

    public init(id: String, label: String, description: String? = nil) {
        self.id = id
        self.label = label
        self.description = description
    }
}

/// What the model asks. The editor answers every request it receives, with
/// nil when the user dismissed it or the editor would not show it.
public struct PromptRequest: Codable, Equatable, Sendable {
    public enum Kind: UInt8, Codable, Sendable {
        /// One of `items`; answered with its `id`.
        case pick = 0
        /// A line of text, starting as `value`; answered with the text.
        case input = 1
    }

    /// The model's own number for it, which the answer carries back.
    public var id: Int32
    public var kind: Kind
    /// The prompt before the field: "Configuration".
    public var title: String
    /// Grey text in the empty field.
    public var placeholder: String
    /// What an `input` field starts with.
    public var value: String
    public var items: [PickItem]

    public init(id: Int32, kind: Kind, title: String = "", placeholder: String = "", value: String = "",
                items: [PickItem] = []) {
        self.id = id
        self.kind = kind
        self.title = title
        self.placeholder = placeholder
        self.value = value
        self.items = items
    }

    /// The most rows one pick may offer.
    public static let maximumItems = 100_000
}
