import Foundation

/// Active numeric base in Programmer mode.
public enum ProgrammerRadix: Int, Sendable, Equatable, CaseIterable {
    case hex = 16
    case dec = 10
    case oct = 8
    case bin = 2

    public var label: String {
        switch self {
        case .hex: return "HEX"
        case .dec: return "DEC"
        case .oct: return "OCT"
        case .bin: return "BIN"
        }
    }
}

/// Integer word width in Programmer mode.
public enum ProgrammerWordSize: Int, Sendable, Equatable, CaseIterable {
    case qword = 64
    case dword = 32
    case word = 16
    case byte = 8

    public var label: String {
        switch self {
        case .qword: return "QWORD"
        case .dword: return "DWORD"
        case .word: return "WORD"
        case .byte: return "BYTE"
        }
    }

    public var bitCount: Int { rawValue }

    public var mask: UInt64 {
        switch self {
        case .qword: return UInt64.max
        case .dword: return 0xFFFF_FFFF
        case .word: return 0xFFFF
        case .byte: return 0xFF
        }
    }

    public var signBit: UInt64 {
        UInt64(1) << UInt64(rawValue - 1)
    }

    /// Next word size when cycling QWORD → DWORD → WORD → BYTE → QWORD.
    public var next: ProgrammerWordSize {
        switch self {
        case .qword: return .dword
        case .dword: return .word
        case .word: return .byte
        case .byte: return .qword
        }
    }
}

/// Binary arithmetic and bitwise operators in Programmer mode.
public enum ProgrammerOperator: String, Sendable, Equatable, CaseIterable {
    case add = "+"
    case subtract = "−"
    case multiply = "×"
    case divide = "÷"
    case modulo = "%"
    case and = "AND"
    case or = "OR"
    case xor = "XOR"
    case lsh = "<<"
    case rsh = ">>"

    public var symbol: String { rawValue }
}

/// Pure, UI-free integer & bitwise calculator engine for Programmer mode.
///
/// Stores values as masked `UInt64` bit patterns at the active `wordSize`
/// (64 / 32 / 16 / 8 bits). `isSigned` controls two's-complement decimal
/// formatting, signed division/modulo, and arithmetic right shift (`>>`).
public struct ProgrammerEngine: Sendable, Equatable {
    private struct RepeatOp: Sendable, Equatable {
        var op: ProgrammerOperator
        var rhs: UInt64
    }

    public private(set) var radix: ProgrammerRadix = .dec
    public private(set) var wordSize: ProgrammerWordSize = .qword
    public private(set) var isSigned: Bool = true

    /// Bit pattern currently displayed (always masked to `wordSize.mask`).
    public private(set) var currentBits: UInt64 = 0
    /// True while the user is actively typing digits into `currentBits`.
    private var isTyping: Bool = false

    private var accumulator: UInt64?
    public private(set) var pendingOperator: ProgrammerOperator?
    private var lastRepeat: RepeatOp?

    public private(set) var isError: Bool = false
    public private(set) var expressionText: String = ""

    public init() {}

    public var canClearEntryOnly: Bool {
        if isError { return false }
        return isTyping && currentBits != 0
    }

    public var clearLabel: String {
        canClearEntryOnly ? "C" : "AC"
    }

    public var activeOperator: ProgrammerOperator? {
        guard !isError, !isTyping else { return nil }
        return pendingOperator
    }

    public var displayText: String {
        if isError { return "Error" }
        return formattedValue(in: radix)
    }

    public var copyText: String {
        if isError { return "" }
        return plainValue(in: radix)
    }

    /// Returns whether `digit` (0…15) is valid in the active radix.
    public func isDigitEnabled(_ digit: Int) -> Bool {
        digit >= 0 && digit < radix.rawValue
    }

    /// Reads bit `index` (0 = LSB) of `currentBits`.
    public func bit(at index: Int) -> Bool {
        guard index >= 0 && index < wordSize.bitCount else { return false }
        return ((currentBits >> UInt64(index)) & 1) != 0
    }

    // MARK: - Mode configuration

    public mutating func setRadix(_ newRadix: ProgrammerRadix) {
        radix = newRadix
        // Refresh expression text in the newly selected radix if an op is pending.
        if let op = pendingOperator, let lhs = accumulator {
            expressionText = "\(formatted(lhs, in: radix)) \(op.symbol)"
        }
    }

    public mutating func setWordSize(_ newSize: ProgrammerWordSize) {
        wordSize = newSize
        currentBits &= wordSize.mask
        if let acc = accumulator {
            accumulator = acc & wordSize.mask
        }
        if let op = pendingOperator, let lhs = accumulator {
            expressionText = "\(formatted(lhs, in: radix)) \(op.symbol)"
        }
    }

    public mutating func cycleWordSize() {
        setWordSize(wordSize.next)
    }

    public mutating func toggleSigned() {
        isSigned.toggle()
        if let op = pendingOperator, let lhs = accumulator {
            expressionText = "\(formatted(lhs, in: radix)) \(op.symbol)"
        }
    }

    // MARK: - Input actions

    /// Appends a digit (`0`…`15`) in the current radix.
    public mutating func inputDigit(_ digit: Int) {
        guard isDigitEnabled(digit) else { return }
        if isError { allClear() }
        lastRepeat = nil
        if pendingOperator == nil && !isTyping {
            expressionText = ""
        }

        let base = UInt64(radix.rawValue)
        let d = UInt64(digit)
        let prev = isTyping ? currentBits : 0

        if radix == .dec && isSigned {
            // Build signed decimal entry without overflowing the signed range.
            let signedPrev = toSigned(prev)
            let isNeg = signedPrev < 0
            let mag = prev == wordSize.signBit
                ? wordSize.signBit
                : UInt64(signedPrev < 0 ? -signedPrev : signedPrev)
            let (mul, o1) = mag.multipliedReportingOverflow(by: base)
            let (nextMag, o2) = mul.addingReportingOverflow(d)
            if o1 || o2 { return }
            let maxMag = isNeg ? wordSize.signBit : (wordSize.signBit - 1)
            if nextMag > maxMag { return }
            if isNeg {
                currentBits = (0 &- nextMag) & wordSize.mask
            } else {
                currentBits = nextMag & wordSize.mask
            }
        } else {
            let (mul, o1) = prev.multipliedReportingOverflow(by: base)
            let (next, o2) = mul.addingReportingOverflow(d)
            if o1 || o2 || next > wordSize.mask { return }
            currentBits = next & wordSize.mask
        }
        isTyping = true
    }

    /// Removes the least-significant digit in the current radix.
    public mutating func backspace() {
        if isError {
            allClear()
            return
        }
        guard isTyping else {
            currentBits = 0
            expressionText = ""
            lastRepeat = nil
            return
        }
        let base = UInt64(radix.rawValue)
        if radix == .dec && isSigned {
            let s = toSigned(currentBits)
            let next = s / Int64(base)
            currentBits = UInt64(bitPattern: next) & wordSize.mask
        } else {
            currentBits = (currentBits / base) & wordSize.mask
        }
    }

    public mutating func clear() {
        if canClearEntryOnly {
            currentBits = 0
        } else {
            allClear()
        }
    }

    public mutating func allClear() {
        currentBits = 0
        isTyping = false
        accumulator = nil
        pendingOperator = nil
        lastRepeat = nil
        isError = false
        expressionText = ""
    }

    /// Two's-complement negation (`~x + 1`), masked to `wordSize`.
    public mutating func toggleSign() {
        if isError { return }
        currentBits = (0 &- currentBits) & wordSize.mask
    }

    /// Bitwise NOT (`~x`), masked to `wordSize`.
    public mutating func bitwiseNot() {
        if isError { return }
        let before = currentBits
        currentBits = (~currentBits) & wordSize.mask
        isTyping = false
        if pendingOperator == nil {
            expressionText = "NOT(\(formatted(before, in: radix)))"
        }
    }

    /// Flips a single bit at `index` (0 = LSB).
    public mutating func toggleBit(_ index: Int) {
        if isError { allClear() }
        guard index >= 0 && index < wordSize.bitCount else { return }
        currentBits = (currentBits ^ (UInt64(1) << UInt64(index))) & wordSize.mask
        isTyping = true
        lastRepeat = nil
    }

    public mutating func inputOperator(_ op: ProgrammerOperator) {
        if isError { return }
        lastRepeat = nil

        if let existingOp = pendingOperator, let lhs = accumulator {
            if isTyping {
                guard let result = apply(existingOp, lhs, currentBits) else {
                    triggerError()
                    return
                }
                currentBits = result
                accumulator = result
                isTyping = false
            }
            pendingOperator = op
            expressionText = "\(formatted(accumulator ?? currentBits, in: radix)) \(op.symbol)"
        } else {
            let lhs = currentBits
            accumulator = lhs
            pendingOperator = op
            isTyping = false
            expressionText = "\(formatted(lhs, in: radix)) \(op.symbol)"
        }
    }

    public mutating func evaluate() {
        if isError { return }

        if let op = pendingOperator, let lhs = accumulator {
            let rhs = currentBits
            guard let result = apply(op, lhs, rhs) else {
                triggerError()
                return
            }
            expressionText = "\(formatted(lhs, in: radix)) \(op.symbol) \(formatted(rhs, in: radix)) ="
            currentBits = result
            accumulator = nil
            pendingOperator = nil
            isTyping = false
            lastRepeat = RepeatOp(op: op, rhs: rhs)
        } else if let rep = lastRepeat {
            let lhs = currentBits
            guard let result = apply(rep.op, lhs, rep.rhs) else {
                triggerError()
                return
            }
            expressionText = "\(formatted(lhs, in: radix)) \(rep.op.symbol) \(formatted(rep.rhs, in: radix)) ="
            currentBits = result
            isTyping = false
        } else {
            isTyping = false
        }
    }

    /// Parses a pasted string (`0x…`, `0b…`, `0o…`, or active radix).
    @discardableResult
    public mutating func paste(_ raw: String) -> Bool {
        var s = raw
            .trimmingCharacters(in: .whitespacesAndNewlines)
            .replacingOccurrences(of: "_", with: "")
            .replacingOccurrences(of: ",", with: "")
            .replacingOccurrences(of: " ", with: "")
            .replacingOccurrences(of: "−", with: "-")
        guard !s.isEmpty else { return false }

        var parseRadix = radix.rawValue
        let lower = s.lowercased()
        if lower.hasPrefix("0x") {
            parseRadix = 16
            s = String(s.dropFirst(2))
        } else if lower.hasPrefix("0b") {
            parseRadix = 2
            s = String(s.dropFirst(2))
        } else if lower.hasPrefix("0o") {
            parseRadix = 8
            s = String(s.dropFirst(2))
        }

        let parsedBits: UInt64
        if s.hasPrefix("-"), parseRadix == 10, let signed = Int64(s, radix: 10) {
            parsedBits = UInt64(bitPattern: signed) & wordSize.mask
        } else if let u = UInt64(s, radix: parseRadix) {
            parsedBits = u & wordSize.mask
        } else {
            return false
        }

        if isError { allClear() }
        lastRepeat = nil
        if pendingOperator == nil {
            expressionText = ""
        }
        currentBits = parsedBits
        isTyping = true
        return true
    }

    // MARK: - Formatting

    public func formattedValue(in targetRadix: ProgrammerRadix) -> String {
        formatted(currentBits, in: targetRadix)
    }

    public func plainValue(in targetRadix: ProgrammerRadix) -> String {
        let masked = currentBits & wordSize.mask
        switch targetRadix {
        case .hex:
            return String(masked, radix: 16, uppercase: true)
        case .dec:
            if isSigned {
                return String(toSigned(masked))
            }
            return String(masked)
        case .oct:
            return String(masked, radix: 8)
        case .bin:
            return String(masked, radix: 2)
        }
    }

    private func formatted(_ bits: UInt64, in targetRadix: ProgrammerRadix) -> String {
        let masked = bits & wordSize.mask
        switch targetRadix {
        case .hex:
            return Self.group(String(masked, radix: 16, uppercase: true), every: 4, separator: " ")
        case .dec:
            if isSigned {
                let s = toSigned(masked)
                if s < 0 {
                    // Handle Int64.min safely without overflow on `-s`.
                    let magStr = s == Int64.min ? "9223372036854775808" : String(-s)
                    return "−" + Self.group(magStr, every: 3, separator: ",")
                }
                return Self.group(String(s), every: 3, separator: ",")
            }
            return Self.group(String(masked), every: 3, separator: ",")
        case .oct:
            return Self.group(String(masked, radix: 8), every: 3, separator: " ")
        case .bin:
            return Self.group(String(masked, radix: 2), every: 4, separator: " ")
        }
    }

    private static func group(_ s: String, every stride: Int, separator: Character) -> String {
        guard s.count > stride else { return s }
        var out = ""
        out.reserveCapacity(s.count + s.count / stride)
        let n = s.count
        for (i, ch) in s.enumerated() {
            if i > 0 && (n - i) % stride == 0 {
                out.append(separator)
            }
            out.append(ch)
        }
        return out
    }

    // MARK: - Arithmetic / Bitwise Helpers

    private func toSigned(_ bits: UInt64) -> Int64 {
        let masked = bits & wordSize.mask
        if wordSize == .qword {
            return Int64(bitPattern: masked)
        }
        if (masked & wordSize.signBit) != 0 {
            let extended = masked | ~wordSize.mask
            return Int64(bitPattern: extended)
        }
        return Int64(bitPattern: masked)
    }

    private func apply(_ op: ProgrammerOperator, _ lhs: UInt64, _ rhs: UInt64) -> UInt64? {
        let a = lhs & wordSize.mask
        let b = rhs & wordSize.mask
        switch op {
        case .add:
            return (a &+ b) & wordSize.mask
        case .subtract:
            return (a &- b) & wordSize.mask
        case .multiply:
            return (a &* b) & wordSize.mask
        case .divide:
            if b == 0 { return nil }
            if isSigned {
                let sa = toSigned(a)
                let sb = toSigned(b)
                if sa == Int64.min && sb == -1 {
                    return UInt64(bitPattern: sa) & wordSize.mask
                }
                return UInt64(bitPattern: sa / sb) & wordSize.mask
            }
            return (a / b) & wordSize.mask
        case .modulo:
            if b == 0 { return nil }
            if isSigned {
                let sa = toSigned(a)
                let sb = toSigned(b)
                if sa == Int64.min && sb == -1 { return 0 }
                return UInt64(bitPattern: sa % sb) & wordSize.mask
            }
            return (a % b) & wordSize.mask
        case .and:
            return (a & b) & wordSize.mask
        case .or:
            return (a | b) & wordSize.mask
        case .xor:
            return (a ^ b) & wordSize.mask
        case .lsh:
            if b >= UInt64(wordSize.bitCount) { return 0 }
            return (a << b) & wordSize.mask
        case .rsh:
            if b >= UInt64(wordSize.bitCount) {
                if isSigned && (a & wordSize.signBit) != 0 {
                    return wordSize.mask
                }
                return 0
            }
            if isSigned {
                let sa = toSigned(a)
                return UInt64(bitPattern: sa >> Int64(b)) & wordSize.mask
            }
            return (a >> b) & wordSize.mask
        }
    }

    private mutating func triggerError() {
        isError = true
        accumulator = nil
        pendingOperator = nil
        lastRepeat = nil
        isTyping = false
        currentBits = 0
        expressionText = ""
    }
}
