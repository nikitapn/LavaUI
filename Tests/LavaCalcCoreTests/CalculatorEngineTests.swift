import XCTest
@testable import LavaCalcCore

final class CalculatorEngineTests: XCTestCase {
    func testBasicAdditionAndDecimalExactness() {
        var calc = CalculatorEngine()
        calc.inputDigit(0)
        calc.inputDecimalPoint()
        calc.inputDigit(1)
        calc.inputOperator(.add)
        calc.inputDigit(0)
        calc.inputDecimalPoint()
        calc.inputDigit(2)
        calc.evaluate()
        XCTAssertEqual(calc.displayText, "0.3")
        XCTAssertEqual(calc.copyText, "0.3")
        XCTAssertEqual(calc.expressionText, "0.1 + 0.2 =")
    }

    func testChainedOperationsAndOperatorSwitch() {
        var calc = CalculatorEngine()
        calc.inputDigit(1)
        calc.inputDigit(2)
        calc.inputOperator(.add)
        XCTAssertEqual(calc.activeOperator, .add)
        calc.inputOperator(.multiply)
        XCTAssertEqual(calc.activeOperator, .multiply)
        calc.inputDigit(3)
        XCTAssertNil(calc.activeOperator)
        calc.inputOperator(.subtract)
        XCTAssertEqual(calc.displayText, "36")
        XCTAssertEqual(calc.expressionText, "36 −")
        calc.inputDigit(6)
        calc.evaluate()
        XCTAssertEqual(calc.displayText, "30")
    }

    func testRepeatedEquals() {
        var calc = CalculatorEngine()
        calc.inputDigit(5)
        calc.inputOperator(.add)
        calc.inputDigit(3)
        calc.evaluate()
        XCTAssertEqual(calc.displayText, "8")
        calc.evaluate()
        XCTAssertEqual(calc.displayText, "11")
        calc.evaluate()
        XCTAssertEqual(calc.displayText, "14")
    }

    func testPercentageContextAware() {
        var calc = CalculatorEngine()
        calc.inputDigit(2)
        calc.inputDigit(0)
        calc.inputDigit(0)
        calc.inputOperator(.add)
        calc.inputDigit(1)
        calc.inputDigit(0)
        calc.percent()
        XCTAssertEqual(calc.displayText, "20")
        calc.evaluate()
        XCTAssertEqual(calc.displayText, "220")

        calc.allClear()
        calc.inputDigit(5)
        calc.inputDigit(0)
        calc.percent()
        XCTAssertEqual(calc.displayText, "0.5")
    }

    func testClearEntryVsAllClearAndBackspace() {
        var calc = CalculatorEngine()
        calc.inputDigit(1)
        calc.inputDigit(0)
        calc.inputOperator(.add)
        calc.inputDigit(9)
        calc.inputDigit(9)
        XCTAssertEqual(calc.clearLabel, "C")
        calc.backspace()
        XCTAssertEqual(calc.displayText, "9")
        calc.clear()
        XCTAssertEqual(calc.displayText, "0")
        XCTAssertEqual(calc.clearLabel, "AC")
        XCTAssertEqual(calc.pendingOperator, .add)
        calc.inputDigit(5)
        calc.evaluate()
        XCTAssertEqual(calc.displayText, "15")
    }

    func testDivideByZeroAndRecovery() {
        var calc = CalculatorEngine()
        calc.inputDigit(8)
        calc.inputOperator(.divide)
        calc.inputDigit(0)
        calc.evaluate()
        XCTAssertTrue(calc.isError)
        XCTAssertEqual(calc.displayText, "Error")

        calc.inputDigit(4)
        XCTAssertFalse(calc.isError)
        XCTAssertEqual(calc.displayText, "4")
    }

    func testThousandsFormattingAndPaste() {
        var calc = CalculatorEngine()
        XCTAssertTrue(calc.paste("−1,234,567.5"))
        XCTAssertEqual(calc.displayText, "−1,234,567.5")
        XCTAssertEqual(calc.copyText, "-1234567.5")
        calc.toggleSign()
        XCTAssertEqual(calc.displayText, "1,234,567.5")
    }

    // MARK: - Scientific Mode Tests

    func testScientificTrigDegreesAndRadians() {
        var calc = CalculatorEngine()
        XCTAssertEqual(calc.angleUnit, .deg)

        calc.inputDigit(3)
        calc.inputDigit(0)
        calc.applyUnary(.sin)
        XCTAssertEqual(calc.displayText, "0.5")

        calc.applyUnary(.asin)
        XCTAssertEqual(calc.displayText, "30")

        // tan(90°) is undefined -> Error
        calc.allClear()
        calc.inputDigit(9)
        calc.inputDigit(0)
        calc.applyUnary(.tan)
        XCTAssertTrue(calc.isError)

        // sin(π) in radians -> exact 0
        calc.allClear()
        calc.toggleAngleUnit()
        XCTAssertEqual(calc.angleUnit, .rad)
        calc.inputConstant(.pi)
        calc.applyUnary(.sin)
        XCTAssertEqual(calc.displayText, "0")
    }

    func testScientificPowersLogsAndFactorial() {
        var calc = CalculatorEngine()
        calc.inputDigit(2)
        calc.inputOperator(.power)
        calc.inputDigit(1)
        calc.inputDigit(0)
        calc.evaluate()
        XCTAssertEqual(calc.displayText, "1,024")

        calc.applyUnary(.log2)
        XCTAssertEqual(calc.displayText, "10")

        calc.allClear()
        calc.inputDigit(5)
        calc.applyUnary(.factorial)
        XCTAssertEqual(calc.displayText, "120")

        // Factorial of negative number -> Error
        calc.toggleSign()
        calc.applyUnary(.factorial)
        XCTAssertTrue(calc.isError)

        // Modulo
        calc.allClear()
        calc.inputDigit(1)
        calc.inputDigit(0)
        calc.inputOperator(.modulo)
        calc.inputDigit(3)
        calc.evaluate()
        XCTAssertEqual(calc.displayText, "1")
    }

    func testScientificParenthesesAndAutoClose() {
        var calc = CalculatorEngine()
        // 2 × (3 + 4) = 14
        calc.inputDigit(2)
        calc.inputOperator(.multiply)
        calc.openParen()
        XCTAssertEqual(calc.openParenCount, 1)
        calc.inputDigit(3)
        calc.inputOperator(.add)
        calc.inputDigit(4)
        calc.closeParen()
        XCTAssertEqual(calc.openParenCount, 0)
        XCTAssertEqual(calc.displayText, "7")
        calc.evaluate()
        XCTAssertEqual(calc.displayText, "14")

        // Auto-close on =: 5 × (2 + 6 = -> 40
        calc.allClear()
        calc.inputDigit(5)
        calc.inputOperator(.multiply)
        calc.openParen()
        calc.inputDigit(2)
        calc.inputOperator(.add)
        calc.inputDigit(6)
        calc.evaluate()
        XCTAssertEqual(calc.openParenCount, 0)
        XCTAssertEqual(calc.displayText, "40")
    }

    // MARK: - Programmer Mode Tests

    func testProgrammerRadixConversionsAndFormatting() {
        var prog = ProgrammerEngine()
        prog.setRadix(.hex)
        XCTAssertTrue(prog.isDigitEnabled(0xF))
        prog.inputDigit(0xD)
        prog.inputDigit(0xE)
        prog.inputDigit(0xA)
        prog.inputDigit(0xD)
        prog.inputDigit(0xB)
        prog.inputDigit(0xE)
        prog.inputDigit(0xE)
        prog.inputDigit(0xF)

        XCTAssertEqual(prog.formattedValue(in: .hex), "DEAD BEEF")
        XCTAssertEqual(prog.copyText, "DEADBEEF")
        XCTAssertEqual(prog.formattedValue(in: .dec), "3,735,928,559")

        // Switching to DWORD signed interprets 0xDEADBEEF as negative two's complement.
        prog.setWordSize(.dword)
        XCTAssertEqual(prog.formattedValue(in: .dec), "−559,038,737")
        prog.toggleSigned()
        XCTAssertEqual(prog.formattedValue(in: .dec), "3,735,928,559")
    }

    func testProgrammerBitwiseOpsAndBitToggle() {
        var prog = ProgrammerEngine()
        prog.setWordSize(.byte)
        prog.setRadix(.bin)
        XCTAssertFalse(prog.isDigitEnabled(2))

        // 0b1010 AND 0b1100 = 0b1000 (8)
        prog.inputDigit(1)
        prog.inputDigit(0)
        prog.inputDigit(1)
        prog.inputDigit(0)
        prog.inputOperator(.and)
        prog.inputDigit(1)
        prog.inputDigit(1)
        prog.inputDigit(0)
        prog.inputDigit(0)
        prog.evaluate()
        XCTAssertEqual(prog.formattedValue(in: .bin), "1000")
        XCTAssertEqual(prog.formattedValue(in: .dec), "8")

        // Toggle bit 0 -> 9 (0b1001)
        prog.toggleBit(0)
        XCTAssertEqual(prog.formattedValue(in: .dec), "9")
        XCTAssertTrue(prog.bit(at: 0))
        XCTAssertTrue(prog.bit(at: 3))

        // NOT 0x09 in BYTE -> 0xF6
        prog.bitwiseNot()
        XCTAssertEqual(prog.formattedValue(in: .hex), "F6")

        // Left shift: 1 << 4 = 16
        prog.allClear()
        prog.setRadix(.dec)
        prog.inputDigit(1)
        prog.inputOperator(.lsh)
        prog.inputDigit(4)
        prog.evaluate()
        XCTAssertEqual(prog.formattedValue(in: .dec), "16")
    }

    func testProgrammerPastePrefixes() {
        var prog = ProgrammerEngine()
        XCTAssertTrue(prog.paste("0xFF"))
        XCTAssertEqual(prog.formattedValue(in: .dec), "255")
        XCTAssertTrue(prog.paste("0b1010_0101"))
        XCTAssertEqual(prog.formattedValue(in: .hex), "A5")
        XCTAssertTrue(prog.paste("0o377"))
        XCTAssertEqual(prog.formattedValue(in: .dec), "255")
    }
}
