import Foundation

/// One `@Param` of a project script, as the script library describes it
/// (`LFScriptLibrary.fields`), for the editor to draw a control for.
///
/// The values themselves stay text, the binding's `name = value; …`: that
/// is what the scene saves and the script parses, so the editor reads and
/// writes the same text a person would type.
public struct ScriptField: Codable, Equatable, Sendable {
    public enum Kind: String, Codable, Sendable {
        case number, bool, vector, color, text, choice, node
    }

    public var name: String
    public var kind: Kind
    /// As a binding writes it: `1`, `0 1 0`, `true`, `sine`.
    public var `default`: String
    public var label: String
    /// A whole number (`Int`).
    public var integer: Bool
    /// Numbers a value has: 1, or 3 or 4 for a vector or colour.
    public var components: Int
    public var min: Double?
    public var max: Double?
    public var logarithmic: Bool?
    public var options: [String]?
    public var help: String?

    public init(
        name: String, kind: Kind, default: String, label: String, integer: Bool = false,
        components: Int = 1, min: Double? = nil, max: Double? = nil, logarithmic: Bool? = nil,
        options: [String]? = nil, help: String? = nil
    ) {
        self.name = name
        self.kind = kind
        self.default = `default`
        self.label = label
        self.integer = integer
        self.components = components
        self.min = min
        self.max = max
        self.logarithmic = logarithmic
        self.options = options
        self.help = help
    }

    /// The fields of one script, from the library's JSON; empty when it is
    /// not readable, which draws no controls rather than wrong ones.
    public static func decode(_ json: String) -> [ScriptField] {
        (try? JSONDecoder().decode([ScriptField].self, from: Data(json.utf8))) ?? []
    }
}

/// A binding's parameter text as name and value pairs, in order.
///
/// Parsed the way `Parameters` in ForgeSDK does it, so what the editor
/// writes the script reads. Pairs it cannot read are kept as they are,
/// rather than dropped by an edit to another field.
public struct ScriptParameters: Equatable, Sendable {
    public private(set) var pairs: [(name: String, value: String)]

    public init(parsing text: String) {
        pairs = []
        for item in text.split(separator: ";") {
            let trimmed = item.trimmingCharacters(in: .whitespaces)
            guard !trimmed.isEmpty else { continue }
            guard let equals = trimmed.firstIndex(of: "=") else {
                pairs.append((trimmed, ""))
                continue
            }
            let name = trimmed[..<equals].trimmingCharacters(in: .whitespaces)
            let value = trimmed[trimmed.index(after: equals)...].trimmingCharacters(in: .whitespaces)
            pairs.append((name, value))
        }
    }

    public subscript(name: String) -> String? {
        get { pairs.first { $0.name == name }?.value }
        set {
            if let i = pairs.firstIndex(where: { $0.name == name }) {
                if let newValue { pairs[i].value = newValue } else { pairs.remove(at: i) }
            } else if let newValue {
                pairs.append((name, newValue))
            }
        }
    }

    /// Sets `field` to `value`, or leaves it out at its default, so a
    /// scene carries only what was changed and a script's new default
    /// reaches nodes that never set it.
    public mutating func set(_ field: ScriptField, _ value: String) {
        self[field.name] = value == field.default ? nil : value
    }

    /// The value `field` has: the binding's, or its default.
    public func value(of field: ScriptField) -> String {
        self[field.name] ?? field.default
    }

    public var text: String {
        pairs.map { $0.value.isEmpty && !$0.name.isEmpty ? $0.name : "\($0.name) = \($0.value)" }
            .joined(separator: "; ")
    }

    public static func == (a: Self, b: Self) -> Bool {
        a.pairs.map(\.name) == b.pairs.map(\.name) && a.pairs.map(\.value) == b.pairs.map(\.value)
    }

    /// Numbers in a value (`0 1 0`, `1, 2, 3`), or nil if any is not one.
    public static func numbers(_ value: String) -> [Float]? {
        let words = value.split { $0 == " " || $0 == "," || $0 == "\t" }
        var out: [Float] = []
        for word in words {
            guard let n = Float(word), n.isFinite else { return nil }
            out.append(n)
        }
        return out.isEmpty ? nil : out
    }

    /// A number as a binding writes it: short, and readable back.
    public static func format(_ value: Float, integer: Bool = false) -> String {
        if integer || value == value.rounded(), abs(value) < 1e9 { return String(Int(value.rounded())) }
        // Four significant decimals is what a slider can mean.
        var text = String(format: "%.4g", value)
        if text.contains("e") { text = String(value) }
        return text
    }
}
