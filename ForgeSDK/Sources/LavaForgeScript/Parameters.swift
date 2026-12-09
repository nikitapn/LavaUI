/// How a binding configures its script: `name=value` pairs separated by `;`.
///
///     axis = 0 1 0; speed = 0.5; label = moon
///
/// A value is numbers, separated by spaces or commas, or a word. Unknown
/// names are left alone — a scene can carry a setting a script stopped using
/// without failing to load — but a value that is there and malformed is an
/// error, because silently taking the default hides the typo.
public struct Parameters: Sendable, Equatable {
    public private(set) var values: [String: String]

    public init(_ values: [String: String] = [:]) {
        self.values = values
    }

    /// Parses the text a binding carries.
    public init(parsing text: String) throws {
        var values: [String: String] = [:]
        for item in text.split(separator: ";") {
            let trimmed = item.trimmed
            if trimmed.isEmpty { continue }
            guard let equals = trimmed.firstIndex(of: "=") else {
                throw ParameterError("“\(trimmed)” is not name=value")
            }
            let name = trimmed[..<equals].trimmed
            guard !name.isEmpty else { throw ParameterError("“\(trimmed)” has no name") }
            guard values[name] == nil else { throw ParameterError("\(name) is given twice") }
            values[name] = trimmed[trimmed.index(after: equals)...].trimmed
        }
        self.values = values
    }

    public func has(_ name: String) -> Bool { values[name] != nil }

    public func text(_ name: String, default fallback: String) -> String {
        values[name] ?? fallback
    }

    public func number(_ name: String, default fallback: Float) throws -> Float {
        guard values[name] != nil else { return fallback }
        let numbers = try self.numbers(name)
        guard numbers.count == 1 else {
            throw ParameterError("\(name) wants one number, not \(numbers.count)")
        }
        return numbers[0]
    }

    public func vector(_ name: String, default fallback: SIMD3<Float>) throws -> SIMD3<Float> {
        guard values[name] != nil else { return fallback }
        let numbers = try self.numbers(name)
        switch numbers.count {
        // One number is the same on every axis: `scale = 2`.
        case 1: return SIMD3(repeating: numbers[0])
        case 3: return SIMD3(numbers[0], numbers[1], numbers[2])
        default: throw ParameterError("\(name) wants 1 or 3 numbers, not \(numbers.count)")
        }
    }

    public func numbers(_ name: String) throws -> [Float] {
        guard let raw = values[name] else { return [] }
        let words = raw.split { $0 == " " || $0 == "," || $0 == "\t" }
        return try words.map { word in
            guard let value = Float(word), value.isFinite else {
                throw ParameterError("\(name): “\(word)” is not a number")
            }
            return value
        }
    }
}

public struct ParameterError: Error, CustomStringConvertible, Sendable {
    public var description: String

    public init(_ description: String) {
        self.description = description
    }
}

extension StringProtocol {
    fileprivate var trimmed: String {
        let isSpace: (Character) -> Bool = { $0 == " " || $0 == "\t" || $0 == "\n" }
        guard let first = firstIndex(where: { !isSpace($0) }),
              let last = lastIndex(where: { !isSpace($0) }) else { return "" }
        return String(self[first...last])
    }
}
