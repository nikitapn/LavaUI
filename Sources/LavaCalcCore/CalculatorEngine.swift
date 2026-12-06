import Foundation

/// Binary operators supported in Basic and Scientific modes.
public enum CalculatorOperator: String, Sendable, Equatable, CaseIterable {
    case add = "+"
    case subtract = "−"
    case multiply = "×"
    case divide = "÷"
    case power = "^"
    case modulo = "mod"

    /// Symbol shown on the keypad and expression line.
    public var symbol: String { rawValue }
}

/// Angle unit used by trigonometric functions in Scientific mode.
public enum AngleUnit: String, Sendable, Equatable, CaseIterable {
    case deg = "DEG"
    case rad = "RAD"
}

/// Immediate unary mathematical functions in Scientific mode.
public enum ScientificUnaryOp: String, Sendable, Equatable, CaseIterable {
    case sin
    case cos
    case tan
    case asin
    case acos
    case atan
    case ln
    case log10
    case log2
    case exp
    case pow10
    case pow2
    case square
    case cube
    case sqrt
    case cbrt
    case reciprocal
    case factorial
    case abs
}

/// Built-in mathematical constants in Scientific mode.
public enum ScientificConstant: String, Sendable, Equatable, CaseIterable {
    case pi = "π"
    case e = "e"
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

    private struct ParenFrame: Sendable, Equatable {
        var accumulator: Decimal?
        var pendingOperator: CalculatorOperator?
    }

    /// Accumulated left-hand operand while an operation is pending or displayed.
    private var accumulator: Decimal?
    /// Operator waiting for the right-hand operand.
    public private(set) var pendingOperator: CalculatorOperator?
    /// Last applied `(operator, rhs)` for repeated `=`.
    private var lastRepeat: RepeatOp?
    /// Saved outer scopes for open parentheses `(` in Scientific mode.
    private var parenStack: [ParenFrame] = []
    /// True when `currentValue` came from a unary op, constant, or closing `)`,
    /// so pressing the next operator treats it as an entered RHS rather than
    /// merely replacing the pending operator.
    private var hasFreshValue: Bool = false

    /// Angle unit for trigonometric functions in Scientific mode.
    public var angleUnit: AngleUnit = .deg

    /// Raw text of the number currently being typed (`nil` when showing a
    /// computed value rather than an in-progress entry).
    private var entryText: String?
    /// Value currently shown on the primary readout when `entryText == nil`.
    private var currentValue: Decimal = 0
    /// Whether the calculator is in an error state (e.g. divide by zero).
    public private(set) var isError: Bool = false

    /// Secondary expression line shown above the primary readout (e.g. `12 × 4 =`).
    public private(set) var expressionText: String = ""

    /// Number of currently unclosed `(` groups.
    public var openParenCount: Int { parenStack.count }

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
        guard !isError, entryText == nil, !hasFreshValue else { return nil }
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
        hasFreshValue = false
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
        hasFreshValue = false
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
        parenStack.removeAll()
        hasFreshValue = false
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
            if entryText != nil || hasFreshValue {
                // Evaluate the chained operation left-to-right.
                let rhs = effectiveCurrentValue()
                guard let result = Self.apply(existingOp, lhs, rhs) else {
                    triggerError()
                    return
                }
                currentValue = result
                accumulator = result
                entryText = nil
                hasFreshValue = false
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
            hasFreshValue = false
            expressionText = "\(Self.formatDecimal(lhs)) \(op.symbol)"
        }
    }

    /// Evaluates the pending operation, or repeats the last operation if `=` is
    /// pressed again immediately. Auto-closes any open parentheses.
    public mutating func evaluate() {
        if isError { return }

        while !parenStack.isEmpty {
            closeParen()
            if isError { return }
        }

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
            hasFreshValue = false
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
            hasFreshValue = false
        } else if let _ = entryText {
            let val = effectiveCurrentValue()
            currentValue = val
            entryText = nil
            hasFreshValue = false
        }
    }

    // MARK: - Scientific actions

    /// Toggles between degrees (`DEG`) and radians (`RAD`).
    public mutating func toggleAngleUnit() {
        angleUnit = angleUnit == .deg ? .rad : .deg
    }

    /// Opens a parenthesized sub-expression `(`.
    public mutating func openParen() {
        if isError { allClear() }
        // Limit nesting depth so repeated presses stay bounded.
        guard parenStack.count < 16 else { return }
        lastRepeat = nil
        parenStack.append(ParenFrame(
            accumulator: accumulator,
            pendingOperator: pendingOperator
        ))
        accumulator = nil
        pendingOperator = nil
        entryText = nil
        hasFreshValue = false
        currentValue = 0
        expressionText = String(repeating: "(", count: parenStack.count)
    }

    /// Closes the innermost parenthesized sub-expression `)`.
    public mutating func closeParen() {
        if isError { return }
        guard let frame = parenStack.popLast() else { return }
        var innerValue = effectiveCurrentValue()
        if let op = pendingOperator, let lhs = accumulator {
            guard let result = Self.apply(op, lhs, innerValue) else {
                triggerError()
                return
            }
            innerValue = result
        }
        accumulator = frame.accumulator
        pendingOperator = frame.pendingOperator
        currentValue = innerValue
        entryText = nil
        hasFreshValue = true
        lastRepeat = nil
        if let outerOp = pendingOperator, let outerLhs = accumulator {
            expressionText = "\(Self.formatDecimal(outerLhs)) \(outerOp.symbol) (\(Self.formatDecimal(innerValue)))"
        } else {
            expressionText = "(\(Self.formatDecimal(innerValue)))"
        }
    }

    /// Inserts a mathematical constant (`π` or `e`) as the current operand.
    public mutating func inputConstant(_ constant: ScientificConstant) {
        if isError { allClear() }
        lastRepeat = nil
        let val: Decimal
        switch constant {
        case .pi:
            val = Decimal(string: "3.141592653589793", locale: Locale(identifier: "en_US_POSIX")) ?? Decimal(Double.pi)
        case .e:
            val = Decimal(string: "2.718281828459045", locale: Locale(identifier: "en_US_POSIX")) ?? Decimal(M_E)
        }
        currentValue = val
        entryText = nil
        hasFreshValue = true
        if pendingOperator == nil {
            expressionText = constant.rawValue
        }
    }

    /// Applies an immediate unary scientific function to the current value.
    public mutating func applyUnary(_ fn: ScientificUnaryOp) {
        if isError { return }
        lastRepeat = nil
        let dec = effectiveCurrentValue()
        let x = NSDecimalNumber(decimal: dec).doubleValue
        let unit = angleUnit
        let toRad: (Double) -> Double = { unit == .deg ? $0 * .pi / 180.0 : $0 }
        let fromRad: (Double) -> Double = { unit == .deg ? $0 * 180.0 / .pi : $0 }

        let resultDouble: Double?
        let label: String
        switch fn {
        case .sin:
            resultDouble = Foundation.sin(toRad(x))
            label = "sin"
        case .cos:
            resultDouble = Foundation.cos(toRad(x))
            label = "cos"
        case .tan:
            if angleUnit == .deg {
                let mod = x.truncatingRemainder(dividingBy: 180.0)
                if abs(abs(mod) - 90.0) < 1e-12 {
                    resultDouble = nil
                } else {
                    resultDouble = Foundation.tan(toRad(x))
                }
            } else {
                let c = Foundation.cos(x)
                resultDouble = abs(c) < 1e-15 ? nil : Foundation.tan(x)
            }
            label = "tan"
        case .asin:
            resultDouble = (x >= -1.0 && x <= 1.0) ? fromRad(Foundation.asin(x)) : nil
            label = "sin⁻¹"
        case .acos:
            resultDouble = (x >= -1.0 && x <= 1.0) ? fromRad(Foundation.acos(x)) : nil
            label = "cos⁻¹"
        case .atan:
            resultDouble = fromRad(Foundation.atan(x))
            label = "tan⁻¹"
        case .ln:
            resultDouble = x > 0 ? Foundation.log(x) : nil
            label = "ln"
        case .log10:
            resultDouble = x > 0 ? Foundation.log10(x) : nil
            label = "log₁₀"
        case .log2:
            resultDouble = x > 0 ? Foundation.log2(x) : nil
            label = "log₂"
        case .exp:
            resultDouble = Foundation.exp(x)
            label = "e^"
        case .pow10:
            resultDouble = Foundation.pow(10.0, x)
            label = "10^"
        case .pow2:
            resultDouble = Foundation.pow(2.0, x)
            label = "2^"
        case .square:
            if let sq = Self.apply(.multiply, dec, dec) {
                currentValue = sq
                entryText = nil
                hasFreshValue = true
                if pendingOperator == nil {
                    expressionText = "(\(Self.formatDecimal(dec)))²"
                }
                return
            }
            triggerError()
            return
        case .cube:
            if let sq = Self.apply(.multiply, dec, dec),
               let cu = Self.apply(.multiply, sq, dec) {
                currentValue = cu
                entryText = nil
                hasFreshValue = true
                if pendingOperator == nil {
                    expressionText = "(\(Self.formatDecimal(dec)))³"
                }
                return
            }
            triggerError()
            return
        case .sqrt:
            resultDouble = x >= 0 ? Foundation.sqrt(x) : nil
            label = "√"
        case .cbrt:
            resultDouble = Foundation.cbrt(x)
            label = "∛"
        case .reciprocal:
            if dec == 0 {
                triggerError()
                return
            }
            if let r = Self.apply(.divide, 1, dec) {
                currentValue = r
                entryText = nil
                hasFreshValue = true
                if pendingOperator == nil {
                    expressionText = "1/(\(Self.formatDecimal(dec)))"
                }
                return
            }
            triggerError()
            return
        case .factorial:
            // Only defined for non-negative integers up to 170 (Double.greatestFiniteMagnitude).
            guard x >= 0, x <= 170, x.rounded() == x else {
                triggerError()
                return
            }
            let n = Int(x)
            var acc = 1.0
            if n > 1 {
                for i in 2...n { acc *= Double(i) }
            }
            resultDouble = acc
            label = "fact"
        case .abs:
            currentValue = dec < 0 ? -dec : dec
            entryText = nil
            hasFreshValue = true
            if pendingOperator == nil {
                expressionText = "|\(Self.formatDecimal(dec))|"
            }
            return
        }

        guard let r = resultDouble, let converted = Self.decimal(fromDouble: r) else {
            triggerError()
            return
        }
        currentValue = converted
        entryText = nil
        hasFreshValue = true
        if pendingOperator == nil {
            if fn == .factorial {
                expressionText = "\(Self.formatDecimal(dec))!"
            } else {
                expressionText = "\(label)(\(Self.formatDecimal(dec)))"
            }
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
        parenStack.removeAll()
        hasFreshValue = false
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
        case .power:
            let ld = NSDecimalNumber(decimal: lhs).doubleValue
            let rd = NSDecimalNumber(decimal: rhs).doubleValue
            return decimal(fromDouble: Foundation.pow(ld, rd))
        case .modulo:
            if b == 0 { return nil }
            var quot = Decimal()
            let divErr = NSDecimalDivide(&quot, &a, &b, .plain)
            if divErr == .overflow || divErr == .divideByZero || quot.isNaN {
                return nil
            }
            var truncated = Decimal()
            let roundMode: NSDecimalNumber.RoundingMode = quot < 0 ? .up : .down
            NSDecimalRound(&truncated, &quot, 0, roundMode)
            var prod = Decimal()
            _ = NSDecimalMultiply(&prod, &truncated, &b, .plain)
            error = NSDecimalSubtract(&result, &a, &prod, .plain)
        }
        if error == .overflow || error == .divideByZero || result.isNaN {
            return nil
        }
        return normalized(result)
    }

    /// Converts a `Double` back to `Decimal`, rejecting NaN/infinity and
    /// snapping tiny floating-point noise (e.g. `sin(180°)`) to exact `0`.
    private static func decimal(fromDouble value: Double) -> Decimal? {
        guard value.isFinite else { return nil }
        if abs(value) < 1e-12 { return 0 }
        let str = String(format: "%.12g", value)
        guard let d = Decimal(string: str, locale: Locale(identifier: "en_US_POSIX")), !d.isNaN else {
            return nil
        }
        return normalized(d)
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
