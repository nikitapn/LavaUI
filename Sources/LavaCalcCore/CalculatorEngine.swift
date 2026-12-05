import Foundation

/// Binary operators supported in Basic mode.
public enum CalculatorOperator: String, Sendable, Equatable, CaseIterable {
    case add = "+"
    case subtract = "−"
    case multiply = "×"
    case divide = "÷"

    /// Symbol shown on the keypad and expression line.
    public var symbol: String { rawValue }
}

/// Pure, UI-free state machine for a Basic-mode pocket calculator.
///
/// Uses `Decimal` for exact base-10 arithmetic (so `0.1 + 0.2 == 0.3`), with
/// classic desktop-calculator semantics:
/// - Chained operations evaluate left-to-right (`2 + 3 +` → `5 +`).
/// - Pressing `=` repeatedly repeats the last operator and right-hand operand
///   (`5 + 3 = 8`, `= 11`, `= 14`).
/// - `%` is context-aware: `200 + 10 %` computes 10% of 200 (`20`), while
///   standalone `50 %` computes `0.5`.
/// - `C` clears the current entry without dropping the pending operation;
///   pressing it again (`AC`) resets everything.
public struct CalculatorEngine: Sendable, Equatable {
    private static let maxEntryDigits = 15

    private struct RepeatOp: Sendable, Equatable {
        var op: CalculatorOperator
        var rhs: Decimal
    }

    /// Accumulated left-hand operand while an operation is pending or displayed.
    private var accumulator: Decimal?
    /// Operator waiting for the right-hand operand.
    public private(set) var pendingOperator: CalculatorOperator?
    /// Last applied `(operator, rhs)` for repeated `=`.
    private var lastRepeat: RepeatOp?

    /// Raw text of the number currently being typed (`nil` when showing a
    /// computed value rather than an in-progress entry).
    private var entryText: String?
    /// Value currently shown on the primary readout when `entryText == nil`.
    private var currentValue: Decimal = 0
    /// Whether the calculator is in an error state (e.g. divide by zero).
    public private(set) var isError: Bool = false

    /// Secondary expression line shown above the primary readout (e.g. `12 × 4 =`).
    public private(set) var expressionText: String = ""

    public init() {}

    /// True when the clear button should read `"C"` (clears only the current
    /// entry) rather than `"AC"` (clears all state).
    public var canClearEntryOnly: Bool {
        if isError { return false }
        if let entryText, entryText != "0" { return true }
        return false
    }

    /// Label for the clear key (`"C"` or `"AC"`).
    public var clearLabel: String {
        canClearEntryOnly ? "C" : "AC"
    }

    /// Which operator key should highlight as actively armed.
    ///
    /// Highlights while an operator is pending and the user has not yet
    /// started typing the right-hand operand.
    public var activeOperator: CalculatorOperator? {
        guard !isError, entryText == nil else { return nil }
        return pendingOperator
    }

    /// Formatted string for the primary readout (with thousands separators and
    /// typographic minus `−`).
    public var displayText: String {
        if isError { return "Error" }
        if let entryText {
            return Self.formatEntry(entryText)
        }
        return Self.formatDecimal(currentValue)
    }

    /// Plain ASCII numeric string suitable for copying to the clipboard.
    public var copyText: String {
        if isError { return "" }
        if let entryText {
            if entryText.hasSuffix(".") {
                return String(entryText.dropLast())
            }
            return entryText
        }
        return Self.plainDecimalString(currentValue)
    }

    // MARK: - Input actions

    /// Appends a digit (`0`…`9`).
    public mutating func inputDigit(_ digit: Int) {
        guard (0...9).contains(digit) else { return }
        if isError {
            allClear()
        }
        lastRepeat = nil
        if pendingOperator == nil && entryText == nil {
            // Starting a fresh calculation clears the completed `a op b =` line.
            expressionText = ""
        }
        let d = String(digit)
        if var text = entryText {
            let digitCount = text.filter(\.isNumber).count
            if digitCount >= Self.maxEntryDigits { return }
            if text == "0" {
                text = d
            } else if text == "-0" {
                text = "-" + d
            } else {
                text.append(d)
            }
            entryText = text
        } else {
            entryText = d
        }
    }

    /// Appends a decimal point if the current entry does not already have one.
    public mutating func inputDecimalPoint() {
        if isError {
            allClear()
        }
        lastRepeat = nil
        if pendingOperator == nil && entryText == nil {
            expressionText = ""
        }
        if var text = entryText {
            if text.contains(".") { return }
            text.append(".")
            entryText = text
        } else {
            entryText = "0."
        }
    }

    /// Deletes the last typed character, returning to `0` when empty.
    public mutating func backspace() {
        if isError {
            allClear()
            return
        }
        guard var text = entryText else {
            // Deleting a computed result resets it to 0 for a fresh entry.
            currentValue = 0
            expressionText = ""
            lastRepeat = nil
            return
        }
        text.removeLast()
        if text.isEmpty || text == "-" || text == "-0" {
            entryText = "0"
        } else {
            entryText = text
        }
    }

    /// Clears either the current entry (`C`) or all state (`AC`).
    public mutating func clear() {
        if canClearEntryOnly {
            entryText = "0"
        } else {
            allClear()
        }
    }

    /// Resets the entire calculator state.
    public mutating func allClear() {
        accumulator = nil
        pendingOperator = nil
        lastRepeat = nil
        entryText = nil
        currentValue = 0
        isError = false
        expressionText = ""
    }

    /// Flips the sign of the displayed value.
    public mutating func toggleSign() {
        if isError { return }
        if var text = entryText {
            if text == "0" { return }
            if text.hasPrefix("-") {
                text.removeFirst()
            } else {
                text = "-" + text
            }
            entryText = text
        } else if currentValue != 0 {
            currentValue = -currentValue
        }
    }

    /// Applies percentage: for pending `+` or `−`, computes `accumulator * x / 100`;
    /// otherwise computes `x / 100`.
    public mutating func percent() {
        if isError { return }
        let value = effectiveCurrentValue()
        let result: Decimal
        if let lhs = accumulator, let op = pendingOperator, op == .add || op == .subtract {
            result = lhs * value / 100
        } else {
            result = value / 100
        }
        if result.isNaN {
            triggerError()
            return
        }
        currentValue = Self.normalized(result)
        entryText = nil
    }

    /// Arms a binary operator, evaluating any pending chained operation first.
    public mutating func inputOperator(_ op: CalculatorOperator) {
        if isError { return }
        lastRepeat = nil

        if let existingOp = pendingOperator, let lhs = accumulator {
            if let _ = entryText {
                // Evaluate the chained operation left-to-right.
                let rhs = effectiveCurrentValue()
                guard let result = Self.apply(existingOp, lhs, rhs) else {
                    triggerError()
                    return
                }
                currentValue = result
                accumulator = result
                entryText = nil
            }
            // If no RHS was typed yet, simply switch the pending operator.
            pendingOperator = op
            expressionText = "\(Self.formatDecimal(accumulator ?? currentValue)) \(op.symbol)"
        } else {
            let lhs = effectiveCurrentValue()
            currentValue = lhs
            accumulator = lhs
            pendingOperator = op
            entryText = nil
            expressionText = "\(Self.formatDecimal(lhs)) \(op.symbol)"
        }
    }

    /// Evaluates the pending operation, or repeats the last operation if `=` is
    /// pressed again immediately.
    public mutating func evaluate() {
        if isError { return }

        if let op = pendingOperator, let lhs = accumulator {
            let rhs = effectiveCurrentValue()
            guard let result = Self.apply(op, lhs, rhs) else {
                triggerError()
                return
            }
            expressionText = "\(Self.formatDecimal(lhs)) \(op.symbol) \(Self.formatDecimal(rhs)) ="
            currentValue = result
            accumulator = nil
            pendingOperator = nil
            entryText = nil
            lastRepeat = RepeatOp(op: op, rhs: rhs)
        } else if let repeatOp = lastRepeat {
            let lhs = effectiveCurrentValue()
            guard let result = Self.apply(repeatOp.op, lhs, repeatOp.rhs) else {
                triggerError()
                return
            }
            expressionText = "\(Self.formatDecimal(lhs)) \(repeatOp.op.symbol) \(Self.formatDecimal(repeatOp.rhs)) ="
            currentValue = result
            entryText = nil
        } else if let _ = entryText {
            let val = effectiveCurrentValue()
            currentValue = val
            entryText = nil
        }
    }

    /// Parses and adopts a pasted numeric string (accepts commas, spaces, and `−`).
    @discardableResult
    public mutating func paste(_ raw: String) -> Bool {
        let cleaned = raw
            .trimmingCharacters(in: .whitespacesAndNewlines)
            .replacingOccurrences(of: ",", with: "")
            .replacingOccurrences(of: " ", with: "")
            .replacingOccurrences(of: "−", with: "-")
        guard !cleaned.isEmpty, let parsed = Decimal(string: cleaned, locale: Locale(identifier: "en_US_POSIX")),
              !parsed.isNaN
        else { return false }
        if isError { allClear() }
        lastRepeat = nil
        if pendingOperator == nil {
            expressionText = ""
        }
        currentValue = Self.normalized(parsed)
        entryText = Self.plainDecimalString(currentValue)
        return true
    }

    // MARK: - Helpers

    private func effectiveCurrentValue() -> Decimal {
        if let entryText {
            let clean = entryText.hasSuffix(".") ? String(entryText.dropLast()) : entryText
            if let d = Decimal(string: clean, locale: Locale(identifier: "en_US_POSIX")), !d.isNaN {
                return Self.normalized(d)
            }
            return 0
        }
        return currentValue
    }

    private mutating func triggerError() {
        isError = true
        accumulator = nil
        pendingOperator = nil
        lastRepeat = nil
        entryText = nil
        currentValue = 0
        expressionText = ""
    }

    private static func apply(_ op: CalculatorOperator, _ lhs: Decimal, _ rhs: Decimal) -> Decimal? {
        var a = lhs
        var b = rhs
        var result = Decimal()
        let error: NSDecimalNumber.CalculationError
        switch op {
        case .add:
            error = NSDecimalAdd(&result, &a, &b, .plain)
        case .subtract:
            error = NSDecimalSubtract(&result, &a, &b, .plain)
        case .multiply:
            error = NSDecimalMultiply(&result, &a, &b, .plain)
        case .divide:
            if b == 0 { return nil }
            error = NSDecimalDivide(&result, &a, &b, .plain)
        }
        if error == .overflow || error == .divideByZero || result.isNaN {
            return nil
        }
        return normalized(result)
    }

    /// Eliminates `-0` and rounds tiny trailing decimal noise past 12 significant digits.
    private static func normalized(_ value: Decimal) -> Decimal {
        if value == 0 { return 0 }
        return value
    }

    private static func plainDecimalString(_ value: Decimal) -> String {
        if value == 0 { return "0" }
        var d = value
        let str = NSDecimalString(&d, Locale(identifier: "en_US_POSIX"))
        return trimTrailingZeros(str)
    }

    private static func trimTrailingZeros(_ s: String) -> String {
        guard s.contains(".") else { return s }
        var out = s
        while out.hasSuffix("0") { out.removeLast() }
        if out.hasSuffix(".") { out.removeLast() }
        return out == "-0" ? "0" : out
    }

    private static func formatEntry(_ raw: String) -> String {
        let negative = raw.hasPrefix("-")
        let body = negative ? String(raw.dropFirst()) : raw
        let parts = body.split(separator: ".", maxSplits: 1, omittingEmptySubsequences: false)
        let intPart = groupThousands(String(parts[0]))
        let fracPart = parts.count > 1 ? "." + String(parts[1]) : ""
        return (negative ? "−" : "") + intPart + fracPart
    }

    public static func formatDecimal(_ value: Decimal) -> String {
        if value == 0 { return "0" }
        let dbl = NSDecimalNumber(decimal: value).doubleValue
        let mag = abs(dbl)
        if mag >= 1e12 || (mag > 0 && mag < 1e-8) {
            let formatted = String(format: "%.6g", dbl)
                .replacingOccurrences(of: "-", with: "−")
            return formatted
        }
        // Round to at most 10 fractional digits for clean display (e.g. 1/3 -> 0.3333333333).
        var rounded = Decimal()
        var src = value
        NSDecimalRound(&rounded, &src, 10, .plain)
        let plain = plainDecimalString(rounded)
        return formatEntry(plain)
    }

    private static func groupThousands(_ digits: String) -> String {
        guard digits.count > 3 else { return digits }
        var result = ""
        result.reserveCapacity(digits.count + digits.count / 3)
        let count = digits.count
        for (i, ch) in digits.enumerated() {
            if i > 0 && (count - i) % 3 == 0 {
                result.append(",")
            }
            result.append(ch)
        }
        return result
    }
}
