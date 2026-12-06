import Foundation
import LavaCalcCore
import LavaUI

/// Root view of LavaCalc supporting Basic, Scientific, and Programmer modes.
struct CalcView: View {
    var session: CalcSession
    var editor: Editor

    var body: some View {
        let palette = CalcPalette.current
        let fonts = CalcFonts.shared

        return VStack(flexGrow: 1, padding: 0, spacing: 0) {
            // Draggable window header with controls and segmented mode switcher.
            header(palette: palette, fonts: fonts)

            switch session.mode {
            case .basic:
                decimalDisplay(
                    engine: session.engine,
                    wide: false,
                    showSciBadges: false,
                    palette: palette,
                    fonts: fonts
                )
                divider(palette: palette)
                basicKeypad(engine: session.engine, palette: palette, fonts: fonts)

            case .scientific:
                decimalDisplay(
                    engine: session.engine,
                    wide: true,
                    showSciBadges: true,
                    palette: palette,
                    fonts: fonts
                )
                divider(palette: palette)
                scientificKeypad(engine: session.engine, palette: palette, fonts: fonts)

            case .programmer:
                programmerDisplay(
                    prog: session.programmer,
                    palette: palette,
                    fonts: fonts
                )
                radixStrip(prog: session.programmer, palette: palette, fonts: fonts)
                divider(palette: palette)
                programmerKeypad(prog: session.programmer, palette: palette, fonts: fonts)
            }
        }
        .background(palette.windowWash)
        .border(palette.windowBorder)
        .cornerRadius(WindowBridge.desktopCornerRadius)
        .backdropBlur(radius: 22, adaptation: 1, saturation: 1.7)
    }

    private func divider(palette: CalcPalette) -> some View {
        HStack(padding: 0, spacing: 0) {}
            .frame(height: .pt(1))
            .background(palette.divider)
            .padding(EdgeInsets(top: 0, leading: 16, bottom: 0, trailing: 16))
    }

    // MARK: - Header & Mode Switcher

    private func header(palette: CalcPalette, fonts: CalcFonts?) -> some View {
        HStack(padding: 0, alignment: .center, spacing: 8) {
            if WindowBridge.drawsOwnChrome {
                WindowControls([.close, .minimize])
            }
            Spacer()
            modeSwitcher(palette: palette, fonts: fonts)
        }
        .padding(EdgeInsets(top: 12, leading: 16, bottom: 4, trailing: 16))
        .windowDrag(doubleClickMaximizes: false)
    }

    private func modeSwitcher(palette: CalcPalette, fonts: CalcFonts?) -> some View {
        HStack(padding: 3, alignment: .center, spacing: 2) {
            modeTab(.basic, palette: palette, fonts: fonts)
            modeTab(.scientific, palette: palette, fonts: fonts)
            modeTab(.programmer, palette: palette, fonts: fonts)
        }
        .background(palette.segTrackFill)
        .border(palette.segTrackBorder)
        .cornerRadius(999)
    }

    private func modeTab(
        _ mode: CalcMode, palette: CalcPalette, fonts: CalcFonts?
    ) -> some View {
        let selected = session.mode == mode
        return HStack(
            padding: 0, alignment: .center, spacing: 0,
            onClick: { [session, editor] in
                session.selectMode(mode, editor: editor)
            }
        ) {
            Text(
                mode.title.uppercased(),
                color: selected ? palette.segActiveText : palette.segInactiveText,
                font: fonts?.badge,
                lineLimit: 1
            )
        }
        .padding(EdgeInsets(top: 4, leading: 9, bottom: 4, trailing: 9))
        .background(selected ? palette.segActiveFill : Color(r: 0, g: 0, b: 0, a: 0))
        .hoverBackground(selected ? palette.segActiveFill : palette.radixHoverFill)
        .border(selected ? palette.segActiveBorder : Color(r: 0, g: 0, b: 0, a: 0))
        .cornerRadius(999)
    }

    // MARK: - Decimal Display (Basic & Scientific)

    private func decimalDisplay(
        engine: CalculatorEngine,
        wide: Bool,
        showSciBadges: Bool,
        palette: CalcPalette,
        fonts: CalcFonts?
    ) -> some View {
        let readout = engine.displayText
        let readoutFont = fonts?.displayFont(for: readout, wide: wide)
        let copied = session.showCopiedBadge

        return VStack(flexGrow: 1, padding: 0, spacing: 6) {
            Spacer()

            // Secondary row: optional DEG/RAD & paren badges on left, expression or COPIED on right.
            HStack(padding: 0, alignment: .center, spacing: 6) {
                if showSciBadges {
                    HStack(
                        padding: 0, alignment: .center, spacing: 0,
                        onClick: { [session] in session.toggleAngleUnit() }
                    ) {
                        Text(engine.angleUnit.rawValue, color: palette.badgeText, font: fonts?.badge, lineLimit: 1)
                    }
                    .padding(EdgeInsets(top: 3, leading: 7, bottom: 3, trailing: 7))
                    .background(palette.badgeFill)
                    .hoverBackground(palette.sciHover)
                    .border(palette.badgeBorder)
                    .cornerRadius(999)

                    if engine.openParenCount > 0 {
                        Text(
                            "(×\(engine.openParenCount)",
                            color: palette.opText,
                            font: fonts?.badge,
                            lineLimit: 1
                        )
                        .padding(EdgeInsets(top: 3, leading: 7, bottom: 3, trailing: 7))
                        .background(palette.opFill)
                        .border(palette.opBorder)
                        .cornerRadius(999)
                    }
                }

                Spacer()

                if copied {
                    Text("COPIED", color: palette.opText, font: fonts?.badge, lineLimit: 1)
                        .padding(EdgeInsets(top: 3, leading: 8, bottom: 3, trailing: 8))
                        .background(palette.opFill)
                        .border(palette.opBorder)
                        .cornerRadius(999)
                } else {
                    Text(
                        engine.expressionText.isEmpty ? " " : engine.expressionText,
                        color: palette.textSecondary,
                        font: fonts?.expression,
                        lineLimit: 1,
                        align: .trailing
                    )
                }
            }
            .frame(height: .pt(22))

            // Primary numeric readout — click to copy.
            HStack(
                padding: 0, alignment: .end, spacing: 0,
                onClick: { [session, editor] in
                    session.copyResult(to: editor)
                }
            ) {
                Spacer()
                Text(
                    readout,
                    color: engine.isError ? palette.textError : palette.textPrimary,
                    font: readoutFont,
                    lineLimit: 1,
                    align: .trailing
                )
            }
            .frame(height: .pt(64))
        }
        .padding(EdgeInsets(top: 4, leading: 22, bottom: 16, trailing: 22))
    }

    // MARK: - Basic Keypad (5 × 4)

    private func basicKeypad(
        engine: CalculatorEngine, palette: CalcPalette, fonts: CalcFonts?
    ) -> some View {
        let activeOp = engine.activeOperator
        let gap: Float = 10

        return VStack(padding: 16, spacing: gap) {
            HStack(padding: 0, spacing: gap) {
                CalcKey(label: engine.clearLabel, role: .utility, palette: palette, fonts: fonts) { session.clear() }
                CalcKey(label: "±", role: .utility, palette: palette, fonts: fonts) { session.toggleSign() }
                CalcKey(label: "%", role: .utility, palette: palette, fonts: fonts) { session.percent() }
                CalcKey(label: "÷", role: activeOp == .divide ? .opActive : .op, palette: palette, fonts: fonts) {
                    session.op(.divide)
                }
            }
            HStack(padding: 0, spacing: gap) {
                CalcKey(label: "7", role: .digit, palette: palette, fonts: fonts) { session.digit(7) }
                CalcKey(label: "8", role: .digit, palette: palette, fonts: fonts) { session.digit(8) }
                CalcKey(label: "9", role: .digit, palette: palette, fonts: fonts) { session.digit(9) }
                CalcKey(label: "×", role: activeOp == .multiply ? .opActive : .op, palette: palette, fonts: fonts) {
                    session.op(.multiply)
                }
            }
            HStack(padding: 0, spacing: gap) {
                CalcKey(label: "4", role: .digit, palette: palette, fonts: fonts) { session.digit(4) }
                CalcKey(label: "5", role: .digit, palette: palette, fonts: fonts) { session.digit(5) }
                CalcKey(label: "6", role: .digit, palette: palette, fonts: fonts) { session.digit(6) }
                CalcKey(label: "−", role: activeOp == .subtract ? .opActive : .op, palette: palette, fonts: fonts) {
                    session.op(.subtract)
                }
            }
            HStack(padding: 0, spacing: gap) {
                CalcKey(label: "1", role: .digit, palette: palette, fonts: fonts) { session.digit(1) }
                CalcKey(label: "2", role: .digit, palette: palette, fonts: fonts) { session.digit(2) }
                CalcKey(label: "3", role: .digit, palette: palette, fonts: fonts) { session.digit(3) }
                CalcKey(label: "+", role: activeOp == .add ? .opActive : .op, palette: palette, fonts: fonts) {
                    session.op(.add)
                }
            }
            HStack(padding: 0, spacing: gap) {
                CalcKey(label: "", role: .digit, isBackspace: true, palette: palette, fonts: fonts) {
                    session.backspace()
                }
                CalcKey(label: "0", role: .digit, palette: palette, fonts: fonts) { session.digit(0) }
                CalcKey(label: ".", role: .digit, palette: palette, fonts: fonts) { session.decimalPoint() }
                CalcKey(label: "=", role: .equals, palette: palette, fonts: fonts) { session.evaluate() }
            }
        }
    }

    // MARK: - Scientific Keypad (5 × 8)

    private func scientificKeypad(
        engine: CalculatorEngine, palette: CalcPalette, fonts: CalcFonts?
    ) -> some View {
        let activeOp = engine.activeOperator
        let inv = session.secondFn
        let gap: Float = 8

        return VStack(padding: 16, spacing: 10) {
            // Row 1: 2nd, DEG/RAD, (, )  |  AC/C, ±, %, ÷
            HStack(padding: 0, spacing: gap) {
                CalcKey(label: "2nd", role: inv ? .opActive : .sci, palette: palette, fonts: fonts) {
                    session.secondFn.toggle()
                }
                CalcKey(label: engine.angleUnit.rawValue, role: .sci, palette: palette, fonts: fonts) {
                    session.toggleAngleUnit()
                }
                CalcKey(label: "(", role: .sci, palette: palette, fonts: fonts) { session.openParen() }
                CalcKey(label: ")", role: .sci, palette: palette, fonts: fonts) { session.closeParen() }

                CalcKey(label: engine.clearLabel, role: .utility, palette: palette, fonts: fonts) { session.clear() }
                CalcKey(label: "±", role: .utility, palette: palette, fonts: fonts) { session.toggleSign() }
                CalcKey(label: "%", role: .utility, palette: palette, fonts: fonts) { session.percent() }
                CalcKey(label: "÷", role: activeOp == .divide ? .opActive : .op, palette: palette, fonts: fonts) {
                    session.op(.divide)
                }
            }

            // Row 2: x²/x³, xʸ, eˣ/2ˣ, 10ˣ/log₂  |  7, 8, 9, ×
            HStack(padding: 0, spacing: gap) {
                CalcKey(label: inv ? "x³" : "x²", role: .sci, palette: palette, fonts: fonts) {
                    session.unary(inv ? .cube : .square)
                }
                CalcKey(label: "xʸ", role: activeOp == .power ? .opActive : .sci, palette: palette, fonts: fonts) {
                    session.op(.power)
                }
                CalcKey(label: inv ? "2ˣ" : "eˣ", role: .sci, palette: palette, fonts: fonts) {
                    session.unary(inv ? .pow2 : .exp)
                }
                CalcKey(label: inv ? "log₂" : "10ˣ", role: .sci, palette: palette, fonts: fonts) {
                    session.unary(inv ? .log2 : .pow10)
                }

                CalcKey(label: "7", role: .digit, palette: palette, fonts: fonts) { session.digit(7) }
                CalcKey(label: "8", role: .digit, palette: palette, fonts: fonts) { session.digit(8) }
                CalcKey(label: "9", role: .digit, palette: palette, fonts: fonts) { session.digit(9) }
                CalcKey(label: "×", role: activeOp == .multiply ? .opActive : .op, palette: palette, fonts: fonts) {
                    session.op(.multiply)
                }
            }

            // Row 3: 1/x, √x/∛x, ln, log₁₀  |  4, 5, 6, −
            HStack(padding: 0, spacing: gap) {
                CalcKey(label: "1/x", role: .sci, palette: palette, fonts: fonts) { session.unary(.reciprocal) }
                CalcKey(label: inv ? "∛x" : "√x", role: .sci, palette: palette, fonts: fonts) {
                    session.unary(inv ? .cbrt : .sqrt)
                }
                CalcKey(label: "ln", role: .sci, palette: palette, fonts: fonts) { session.unary(.ln) }
                CalcKey(label: "log₁₀", role: .sci, palette: palette, fonts: fonts) { session.unary(.log10) }

                CalcKey(label: "4", role: .digit, palette: palette, fonts: fonts) { session.digit(4) }
                CalcKey(label: "5", role: .digit, palette: palette, fonts: fonts) { session.digit(5) }
                CalcKey(label: "6", role: .digit, palette: palette, fonts: fonts) { session.digit(6) }
                CalcKey(label: "−", role: activeOp == .subtract ? .opActive : .op, palette: palette, fonts: fonts) {
                    session.op(.subtract)
                }
            }

            // Row 4: n!, sin/sin⁻¹, cos/cos⁻¹, tan/tan⁻¹  |  1, 2, 3, +
            HStack(padding: 0, spacing: gap) {
                CalcKey(label: "n!", role: .sci, palette: palette, fonts: fonts) { session.unary(.factorial) }
                CalcKey(label: inv ? "sin⁻¹" : "sin", role: .sci, palette: palette, fonts: fonts) {
                    session.unary(inv ? .asin : .sin)
                }
                CalcKey(label: inv ? "cos⁻¹" : "cos", role: .sci, palette: palette, fonts: fonts) {
                    session.unary(inv ? .acos : .cos)
                }
                CalcKey(label: inv ? "tan⁻¹" : "tan", role: .sci, palette: palette, fonts: fonts) {
                    session.unary(inv ? .atan : .tan)
                }

                CalcKey(label: "1", role: .digit, palette: palette, fonts: fonts) { session.digit(1) }
                CalcKey(label: "2", role: .digit, palette: palette, fonts: fonts) { session.digit(2) }
                CalcKey(label: "3", role: .digit, palette: palette, fonts: fonts) { session.digit(3) }
                CalcKey(label: "+", role: activeOp == .add ? .opActive : .op, palette: palette, fonts: fonts) {
                    session.op(.add)
                }
            }

            // Row 5: π, e, mod, |x|  |  ⌫, 0, ., =
            HStack(padding: 0, spacing: gap) {
                CalcKey(label: "π", role: .sci, palette: palette, fonts: fonts) { session.constant(.pi) }
                CalcKey(label: "e", role: .sci, palette: palette, fonts: fonts) { session.constant(.e) }
                CalcKey(label: "mod", role: activeOp == .modulo ? .opActive : .sci, palette: palette, fonts: fonts) {
                    session.op(.modulo)
                }
                CalcKey(label: "|x|", role: .sci, palette: palette, fonts: fonts) { session.unary(.abs) }

                CalcKey(label: "", role: .digit, isBackspace: true, palette: palette, fonts: fonts) {
                    session.backspace()
                }
                CalcKey(label: "0", role: .digit, palette: palette, fonts: fonts) { session.digit(0) }
                CalcKey(label: ".", role: .digit, palette: palette, fonts: fonts) { session.decimalPoint() }
                CalcKey(label: "=", role: .equals, palette: palette, fonts: fonts) { session.evaluate() }
            }
        }
    }

    // MARK: - Programmer Display & Live Base Strip

    private func programmerDisplay(
        prog: ProgrammerEngine, palette: CalcPalette, fonts: CalcFonts?
    ) -> some View {
        let readout = prog.displayText
        let readoutFont = fonts?.displayFont(for: readout, wide: false)
        let copied = session.showCopiedBadge

        return VStack(flexGrow: 1, padding: 0, spacing: 4) {
            // Toolbar row: word size & signedness pills on left, expression or COPIED on right.
            HStack(padding: 0, alignment: .center, spacing: 6) {
                HStack(
                    padding: 0, alignment: .center, spacing: 0,
                    onClick: { [session] in session.progCycleWordSize() }
                ) {
                    Text(prog.wordSize.label, color: palette.badgeText, font: fonts?.badge, lineLimit: 1)
                }
                .padding(EdgeInsets(top: 3, leading: 8, bottom: 3, trailing: 8))
                .background(palette.badgeFill)
                .hoverBackground(palette.sciHover)
                .border(palette.badgeBorder)
                .cornerRadius(999)

                HStack(
                    padding: 0, alignment: .center, spacing: 0,
                    onClick: { [session] in session.progToggleSigned() }
                ) {
                    Text(prog.isSigned ? "SGN" : "UNS", color: palette.badgeText, font: fonts?.badge, lineLimit: 1)
                }
                .padding(EdgeInsets(top: 3, leading: 7, bottom: 3, trailing: 7))
                .background(palette.badgeFill)
                .hoverBackground(palette.sciHover)
                .border(palette.badgeBorder)
                .cornerRadius(999)

                Spacer()

                if copied {
                    Text("COPIED", color: palette.opText, font: fonts?.badge, lineLimit: 1)
                        .padding(EdgeInsets(top: 3, leading: 8, bottom: 3, trailing: 8))
                        .background(palette.opFill)
                        .border(palette.opBorder)
                        .cornerRadius(999)
                } else {
                    Text(
                        prog.expressionText.isEmpty ? " " : prog.expressionText,
                        color: palette.textSecondary,
                        font: fonts?.expression,
                        lineLimit: 1,
                        align: .trailing
                    )
                }
            }
            .frame(height: .pt(22))

            // Primary active-radix readout — click to copy.
            HStack(
                padding: 0, alignment: .end, spacing: 0,
                onClick: { [session, editor] in
                    session.copyResult(to: editor)
                }
            ) {
                Spacer()
                Text(
                    readout,
                    color: prog.isError ? palette.textError : palette.textPrimary,
                    font: readoutFont,
                    lineLimit: 1,
                    align: .trailing
                )
            }
            .frame(height: .pt(56))
        }
        .padding(EdgeInsets(top: 6, leading: 20, bottom: 8, trailing: 20))
    }

    private func radixStrip(
        prog: ProgrammerEngine, palette: CalcPalette, fonts: CalcFonts?
    ) -> some View {
        VStack(padding: 0, spacing: 2) {
            radixRow(.hex, prog: prog, palette: palette, fonts: fonts)
            radixRow(.dec, prog: prog, palette: palette, fonts: fonts)
            radixRow(.oct, prog: prog, palette: palette, fonts: fonts)
            radixRow(.bin, prog: prog, palette: palette, fonts: fonts)
        }
        .padding(EdgeInsets(top: 0, leading: 16, bottom: 10, trailing: 16))
    }

    private func radixRow(
        _ radix: ProgrammerRadix,
        prog: ProgrammerEngine,
        palette: CalcPalette,
        fonts: CalcFonts?
    ) -> some View {
        let active = prog.radix == radix
        let value = prog.isError ? "Error" : prog.formattedValue(in: radix)
        return HStack(
            padding: 0, alignment: .center, spacing: 10,
            onClick: { [session] in session.progSetRadix(radix) }
        ) {
            Text(
                radix.label,
                color: active ? palette.radixAccent : palette.textSecondary,
                font: fonts?.badge,
                lineLimit: 1
            )
            .frame(width: .pt(36))

            Spacer()

            Text(
                value,
                color: active ? palette.textPrimary : palette.textSecondary,
                font: fonts?.radixValue,
                lineLimit: 1,
                align: .trailing
            )
        }
        .padding(EdgeInsets(top: 4, leading: 10, bottom: 4, trailing: 10))
        .background(active ? palette.radixActiveFill : Color(r: 0, g: 0, b: 0, a: 0))
        .hoverBackground(active ? palette.radixActiveFill : palette.radixHoverFill)
        .border(active ? palette.radixActiveBorder : Color(r: 0, g: 0, b: 0, a: 0))
        .cornerRadius(8)
    }

    // MARK: - Programmer Keypad (6 × 5)

    private func programmerKeypad(
        prog: ProgrammerEngine, palette: CalcPalette, fonts: CalcFonts?
    ) -> some View {
        let activeOp = prog.activeOperator
        let gap: Float = 8
        let keyH: Float = 46

        func digitKey(_ label: String, _ value: Int) -> some View {
            let enabled = prog.isDigitEnabled(value)
            return CalcKey(
                label: label,
                role: enabled ? .digit : .disabled,
                height: keyH,
                palette: palette,
                fonts: fonts
            ) {
                if enabled { session.progDigit(value) }
            }
        }

        return VStack(padding: 16, spacing: gap) {
            // Row 1: A, <<, >>, AC/C, ⌫
            HStack(padding: 0, spacing: gap) {
                digitKey("A", 10)
                CalcKey(label: "<<", role: activeOp == .lsh ? .opActive : .sci, height: keyH, palette: palette, fonts: fonts) {
                    session.progOp(.lsh)
                }
                CalcKey(label: ">>", role: activeOp == .rsh ? .opActive : .sci, height: keyH, palette: palette, fonts: fonts) {
                    session.progOp(.rsh)
                }
                CalcKey(label: prog.clearLabel, role: .utility, height: keyH, palette: palette, fonts: fonts) {
                    session.progClear()
                }
                CalcKey(label: "", role: .utility, height: keyH, isBackspace: true, palette: palette, fonts: fonts) {
                    session.progBackspace()
                }
            }

            // Row 2: B, AND, OR, XOR, ÷
            HStack(padding: 0, spacing: gap) {
                digitKey("B", 11)
                CalcKey(label: "AND", role: activeOp == .and ? .opActive : .sci, height: keyH, palette: palette, fonts: fonts) {
                    session.progOp(.and)
                }
                CalcKey(label: "OR", role: activeOp == .or ? .opActive : .sci, height: keyH, palette: palette, fonts: fonts) {
                    session.progOp(.or)
                }
                CalcKey(label: "XOR", role: activeOp == .xor ? .opActive : .sci, height: keyH, palette: palette, fonts: fonts) {
                    session.progOp(.xor)
                }
                CalcKey(label: "÷", role: activeOp == .divide ? .opActive : .op, height: keyH, palette: palette, fonts: fonts) {
                    session.progOp(.divide)
                }
            }

            // Row 3: C, 7, 8, 9, ×
            HStack(padding: 0, spacing: gap) {
                digitKey("C", 12)
                digitKey("7", 7)
                digitKey("8", 8)
                digitKey("9", 9)
                CalcKey(label: "×", role: activeOp == .multiply ? .opActive : .op, height: keyH, palette: palette, fonts: fonts) {
                    session.progOp(.multiply)
                }
            }

            // Row 4: D, 4, 5, 6, −
            HStack(padding: 0, spacing: gap) {
                digitKey("D", 13)
                digitKey("4", 4)
                digitKey("5", 5)
                digitKey("6", 6)
                CalcKey(label: "−", role: activeOp == .subtract ? .opActive : .op, height: keyH, palette: palette, fonts: fonts) {
                    session.progOp(.subtract)
                }
            }

            // Row 5: E, 1, 2, 3, +
            HStack(padding: 0, spacing: gap) {
                digitKey("E", 14)
                digitKey("1", 1)
                digitKey("2", 2)
                digitKey("3", 3)
                CalcKey(label: "+", role: activeOp == .add ? .opActive : .op, height: keyH, palette: palette, fonts: fonts) {
                    session.progOp(.add)
                }
            }

            // Row 6: F, NOT, 0, ±, =
            HStack(padding: 0, spacing: gap) {
                digitKey("F", 15)
                CalcKey(label: "NOT", role: .sci, height: keyH, palette: palette, fonts: fonts) {
                    session.progBitwiseNot()
                }
                digitKey("0", 0)
                CalcKey(label: "±", role: .utility, height: keyH, palette: palette, fonts: fonts) {
                    session.progToggleSign()
                }
                CalcKey(label: "=", role: .equals, height: keyH, palette: palette, fonts: fonts) {
                    session.progEvaluate()
                }
            }
        }
    }
}

// MARK: - Key Component

private enum CalcKeyRole {
    case digit
    case sci
    case utility
    case disabled
    case op
    case opActive
    case equals
}

private struct CalcKey: View {
    var label: String
    var role: CalcKeyRole
    var height: Float = 58
    var isBackspace: Bool = false
    var palette: CalcPalette
    var fonts: CalcFonts?
    var action: () -> Void

    var body: some View {
        let (fill, hover, border, ink, font): (Color, Color, Color, Color, UIFont?) = {
            switch role {
            case .digit:
                return (palette.digitFill, palette.digitHover, palette.digitBorder,
                        palette.digitText, fonts?.keyDigit)
            case .sci:
                return (palette.sciFill, palette.sciHover, palette.sciBorder,
                        palette.sciText, fonts?.keySci)
            case .utility:
                return (palette.utilityFill, palette.utilityHover, palette.utilityBorder,
                        palette.utilityText, fonts?.keyUtility)
            case .disabled:
                return (palette.disabledFill, palette.disabledFill, palette.disabledBorder,
                        palette.disabledText, fonts?.keyDigit)
            case .op:
                return (palette.opFill, palette.opHover, palette.opBorder,
                        palette.opText, fonts?.keyOperator)
            case .opActive:
                let opFont = label.count > 1 ? fonts?.keySci : fonts?.keyOperator
                return (palette.opActiveFill, palette.opActiveHover, palette.opActiveBorder,
                        palette.opActiveText, opFont)
            case .equals:
                return (palette.equalsFill, palette.equalsHover, palette.equalsBorder,
                        palette.equalsText, fonts?.keyOperator)
            }
        }()

        let radius: Float = height < 50 ? 12 : 16

        return HStack(
            flexGrow: 1, width: .pt(0), padding: 0, alignment: .center,
            spacing: 0, onClick: role == .disabled ? nil : action
        ) {
            Spacer()
            if isBackspace {
                BackspaceGlyph(color: ink)
            } else {
                Text(label, color: ink, font: font, lineLimit: 1, align: .center)
            }
            Spacer()
        }
        .frame(height: .pt(height))
        .background(fill)
        .hoverBackground(hover)
        .border(border)
        .cornerRadius(radius)
    }
}

/// Crisp vector backspace icon (avoids depending on a symbol font's metrics).
private struct BackspaceGlyph: View {
    var color: Color

    var body: some View {
        Canvas(label: "backspace-glyph", width: .pt(22), height: .pt(16)) { list, frame in
            let x = frame.x
            let y = frame.y
            let w = frame.w
            let h = frame.h
            let cy = y + h * 0.5
            let tipX = x + 1.5
            let bodyL = x + 7.0
            let right = x + w - 1.5
            let top = y + 2.0
            let bot = y + h - 2.0
            let stroke: Float = 1.6

            // Outline of the delete badge.
            list.polyline(
                [
                    (tipX, cy),
                    (bodyL, top),
                    (right, top),
                    (right, bot),
                    (bodyL, bot),
                    (tipX, cy),
                ],
                color: color,
                width: stroke
            )

            // Inner × mark.
            let cx = (bodyL + right) * 0.5
            let r: Float = 3.0
            list.polyline([(cx - r, cy - r), (cx + r, cy + r)], color: color, width: stroke)
            list.polyline([(cx - r, cy + r), (cx + r, cy - r)], color: color, width: stroke)
        }
    }
}
