import XCTest
import LavaTermCore
import LavaUI
@testable import LavaTerminal

final class TerminalGridColorsTests: XCTestCase {
    func testLightGridUsesDarkDefaultsAndReadableANSIColors() {
        let paper = Color(rgb24: 0xf9_f4_ed)
        let ink = Color(rgb24: 0x20_1e_1d)
        let palette = TerminalGridColors(background: paper, foreground: ink)
        XCTAssertEqual(palette.fill, paper)
        XCTAssertEqual(palette.foreground(of: .empty), ink)
        XCTAssertEqual(palette.background(of: .empty), paper)
        XCTAssertEqual(palette.cursor(over: .empty), ink.opacity(0.30))
        XCTAssertLessThan(TerminalGridColors(background: .white).foreground(of: .empty).luminance, 0.2)

        for index: UInt8 in 0..<16 {
            let cell = TerminalCell(scalar: "A", fg: .index(index))
            let foreground = palette.foreground(of: cell)
            XCTAssertLessThan(foreground.luminance, 0.45, "ANSI \(index) on paper")
            let inverse = TerminalCell(scalar: "A", fg: .index(index), inverse: true)
            XCTAssertEqual(palette.foreground(of: inverse), paper)
            XCTAssertEqual(palette.background(of: inverse), foreground)
        }
        let inverse = TerminalCell(scalar: "A", inverse: true)
        XCTAssertEqual(palette.foreground(of: inverse), paper)
        XCTAssertEqual(palette.background(of: inverse), ink)
    }

    func testDarkDefaultsAndExplicitColorsRetainTheirValues() {
        let dark = TerminalGridColors()
        let light = TerminalGridColors(background: .white)
        XCTAssertEqual(dark.foreground(of: .empty), TerminalPalette.color(TerminalPalette.defaultFg))
        let brightCyan = TerminalCell(scalar: "A", fg: .index(14))
        XCTAssertEqual(dark.foreground(of: brightCyan), TerminalPalette.color(TerminalPalette.ansi16[14]))

        let indexed = TerminalCell(scalar: "A", fg: .index(51))
        XCTAssertEqual(light.foreground(of: indexed), Color(rgb24: 0x00_ff_ff))
        let trueColor = TerminalCell(scalar: "A", fg: .rgb(250, 192, 5), bg: .rgb(11, 22, 33))
        XCTAssertEqual(light.foreground(of: trueColor), Color(rgb24: 0xfa_c0_05))
        XCTAssertEqual(light.background(of: trueColor), Color(rgb24: 0x0b_16_21))
    }
}
