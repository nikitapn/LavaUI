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
}
