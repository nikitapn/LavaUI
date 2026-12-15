/// A script's setting, declared where it is used, which the editor draws
/// as a control and the scene saves:
///
/// ```swift
/// struct Glow: NodeScript {
///     @Param(0...10) var speed: Float = 1
///     @Param(1...10_000, logarithmic: true) var intensity: Float = 100
///     @Param(8...1024) var size = 128
///     @Param var axis: SIMD3<Float> = [0, 1, 0]
///     @Param(color: true) var tint: SIMD3<Float> = [1, 0.5, 0.2]
///     @Param var enabled = true
///     @Param(options: ["sine", "square"]) var wave = "sine"
///     @Param(node: true) var target = ""
/// }
/// ```
///
/// The value is in a box the wrapper shares with its copies. A script is
/// made with `init()`, its fields are then set from the binding's
/// parameters through `Mirror`, which can read a struct's fields but not
/// write them: the box is how a value gets in. A field a script changes
/// in `update` is its own state, like any other, and is gone on reload.
@propertyWrapper
public struct Param<Value: ParamValue>: AnyParam {
    final class Box: @unchecked Sendable {
        var value: Value
        init(_ value: Value) { self.value = value }
    }

    let box: Box
    let initial: Value
    let spec: FieldSpec

    public var wrappedValue: Value {
        get { box.value }
        nonmutating set { box.value = newValue }
    }

    /// - Parameters:
    ///   - range: The values allowed, and a slider's ends. Numbers only.
    ///   - logarithmic: A slider that gives each power of ten the same
    ///     travel, for values spanning orders of magnitude.
    ///   - color: A 3- or 4-number value is an sRGB colour (alpha last),
    ///     not a vector.
    ///   - options: A text value is one of these.
    ///   - node: A text value names a node in the scene.
    ///   - label: What the editor calls it; the property's name, spaced
    ///     out, by default.
    ///   - help: A line under the control.
    public init(
        wrappedValue: Value, _ range: ClosedRange<Double>? = nil, logarithmic: Bool = false,
        color: Bool = false, options: [String] = [], node: Bool = false,
        label: String? = nil, help: String? = nil
    ) {
        box = Box(wrappedValue)
        initial = wrappedValue
        spec = FieldSpec(
            range: range, logarithmic: logarithmic, color: color, options: options, node: node,
            label: label, help: help
        )
    }

    func set(_ text: String, name: String) throws {
        guard let value = Value(parameter: text) else {
            throw ParameterError("\(name): “\(text)” is not \(Value.kindName)")
        }
        try check(value, name: name)
        box.value = value
    }

    func check(_ value: Value, name: String) throws {
        if let range = spec.range, let number = value.number, !range.contains(number) {
            throw ParameterError("\(name) must be \(format(range.lowerBound))…\(format(range.upperBound)), not \(format(number))")
        }
        if !spec.options.isEmpty, let text = value as? String, !spec.options.contains(text) {
            throw ParameterError("\(name) is one of \(spec.options.joined(separator: ", ")), not “\(text)”")
        }
    }

    func describe(name: String) throws -> String {
        var kind = Value.kind
        if spec.color {
            guard kind == "vector" || kind == "vector4" else {
                throw ParameterError("\(name): color: true is for SIMD3<Float> or SIMD4<Float>")
            }
            kind = "color"
        } else if kind == "vector4" {
            kind = "vector"
        }
        if !spec.options.isEmpty || spec.node {
            guard kind == "text" else { throw ParameterError("\(name): options and node are for String") }
            kind = spec.node ? "node" : "choice"
        }
        if spec.range != nil, initial.number == nil {
            throw ParameterError("\(name): a range is for numbers")
        }
        if spec.logarithmic {
            guard let range = spec.range, range.lowerBound >= 0 else {
                throw ParameterError("\(name): a logarithmic slider needs a range from 0 or more")
            }
        }
        try check(initial, name: name)
        var json = "{\"name\":\(quote(name)),\"kind\":\(quote(kind)),\"default\":\(quote(initial.parameter))"
        json += ",\"integer\":\(Value.isInteger),\"components\":\(Value.components)"
        if let range = spec.range { json += ",\"min\":\(format(range.lowerBound)),\"max\":\(format(range.upperBound))" }
        if spec.logarithmic { json += ",\"logarithmic\":true" }
        if !spec.options.isEmpty { json += ",\"options\":[\(spec.options.map(quote).joined(separator: ","))]" }
        json += ",\"label\":\(quote(spec.label ?? Self.label(name)))"
        if let help = spec.help { json += ",\"help\":\(quote(help))" }
        return json + "}"
    }

    /// `hotWaxDrag` → “Hot wax drag”.
    static func label(_ name: String) -> String {
        var out = ""
        for ch in name {
            if ch.isUppercase, !out.isEmpty { out += " " + ch.lowercased() } else { out.append(ch) }
        }
        return out.prefix(1).uppercased() + out.dropFirst()
    }
}

struct FieldSpec: Sendable {
    var range: ClosedRange<Double>?
    var logarithmic: Bool
    var color: Bool
    var options: [String]
    var node: Bool
    var label: String?
    var help: String?
}

/// What `Mirror` finds of a `Param` without knowing its value type.
protocol AnyParam {
    func set(_ text: String, name: String) throws
    func describe(name: String) throws -> String
}

/// A type a `@Param` can hold: written to and read from the binding's text.
public protocol ParamValue: Sendable {
    /// Its value from a binding (`2.5`, `0 1 0`, `true`, `moon`); nil when
    /// the text is not one.
    init?(parameter text: String)
    /// Its value as a binding writes it.
    var parameter: String { get }
    /// "number", "bool", "vector", "vector4" or "text".
    static var kind: String { get }
    static var kindName: String { get }
    static var isInteger: Bool { get }
    static var components: Int { get }
    /// A number's value, to check against a range.
    var number: Double? { get }
}

extension ParamValue {
    public static var isInteger: Bool { false }
    public static var components: Int { 1 }
    public var number: Double? { nil }
}

extension Float: ParamValue {
    public init?(parameter text: String) {
        guard let value = numbers(text), value.count == 1 else { return nil }
        self = value[0]
    }
    public var parameter: String { format(Double(self)) }
    public static var kind: String { "number" }
    public static var kindName: String { "a number" }
    public var number: Double? { Double(self) }
}

extension Double: ParamValue {
    public init?(parameter text: String) {
        guard let value = numbers(text), value.count == 1 else { return nil }
        self = Double(value[0])
    }
    public var parameter: String { format(self) }
    public static var kind: String { "number" }
    public static var kindName: String { "a number" }
    public var number: Double? { self }
}

extension Int: ParamValue {
    public init?(parameter text: String) {
        guard let value = numbers(text), value.count == 1, value[0] == value[0].rounded(),
              abs(value[0]) < 1e9 else { return nil }
        self = Int(value[0])
    }
    public var parameter: String { String(self) }
    public static var kind: String { "number" }
    public static var kindName: String { "a whole number" }
    public static var isInteger: Bool { true }
    public var number: Double? { Double(self) }
}

extension Bool: ParamValue {
    public init?(parameter text: String) {
        switch text.lowercased() {
        case "true", "yes", "on", "1": self = true
        case "false", "no", "off", "0": self = false
        default: return nil
        }
    }
    public var parameter: String { self ? "true" : "false" }
    public static var kind: String { "bool" }
    public static var kindName: String { "true or false" }
}

extension String: ParamValue {
    public init?(parameter text: String) {
        // `;` ends a parameter, so a text cannot hold one.
        guard !text.contains(";") else { return nil }
        self = text
    }
    public var parameter: String { self }
    public static var kind: String { "text" }
    public static var kindName: String { "text" }
}

extension SIMD3: ParamValue where Scalar == Float {
    public init?(parameter text: String) {
        guard let value = numbers(text) else { return nil }
        switch value.count {
        // One number is the same on every axis: `scale = 2`.
        case 1: self.init(repeating: value[0])
        case 3: self.init(value[0], value[1], value[2])
        default: return nil
        }
    }
    public var parameter: String { "\(format(Double(x))) \(format(Double(y))) \(format(Double(z)))" }
    public static var kind: String { "vector" }
    public static var kindName: String { "1 or 3 numbers" }
    public static var components: Int { 3 }
}

extension SIMD4: ParamValue where Scalar == Float {
    public init?(parameter text: String) {
        guard let value = numbers(text), value.count == 4 else { return nil }
        self.init(value[0], value[1], value[2], value[3])
    }
    public var parameter: String {
        "\(format(Double(x))) \(format(Double(y))) \(format(Double(z))) \(format(Double(w)))"
    }
    public static var kind: String { "vector4" }
    public static var kindName: String { "4 numbers" }
    public static var components: Int { 4 }
}

/// Sets `script`'s fields from `parameters`, and checks every value.
/// Names the script has no field for are left alone: a scene can carry a
/// setting a script stopped using without failing to load.
func applyFields(_ parameters: Parameters, to script: Any) throws {
    for (name, field) in fields(of: script) {
        if let text = parameters.values[name] { try field.set(text, name: name) }
    }
}

/// The script's fields as a JSON array, in declaration order.
func describeFields(of script: Any) throws -> String {
    "[" + (try fields(of: script).map { try $0.1.describe(name: $0.0) }).joined(separator: ",") + "]"
}

private func fields(of script: Any) -> [(String, AnyParam)] {
    Mirror(reflecting: script).children.compactMap { child in
        guard let label = child.label, let field = child.value as? AnyParam else { return nil }
        // The compiler stores `@Param var speed` as `_speed`.
        return (label.hasPrefix("_") ? String(label.dropFirst()) : label, field)
    }
}

private func numbers(_ text: String) -> [Float]? {
    let words = text.split { $0 == " " || $0 == "," || $0 == "\t" }
    guard !words.isEmpty else { return nil }
    var out: [Float] = []
    for word in words {
        guard let value = Float(word), value.isFinite else { return nil }
        out.append(value)
    }
    return out
}

/// Short, and readable back by `Float(_:)`: `1`, `0.5`, `1e-05`.
func format(_ value: Double) -> String {
    if value == value.rounded(), abs(value) < 1e15 { return String(Int64(value)) }
    return String(Float(value))
}

private func quote(_ text: String) -> String {
    var out = "\""
    for scalar in text.unicodeScalars {
        switch scalar {
        case "\"": out += "\\\""
        case "\\": out += "\\\\"
        case "\n": out += "\\n"
        case "\t": out += "\\t"
        default:
            if scalar.value < 0x20 {
                let hex = String(scalar.value, radix: 16)
                out += "\\u" + String(repeating: "0", count: 4 - hex.count) + hex
            } else {
                out.unicodeScalars.append(scalar)
            }
        }
    }
    return out + "\""
}
