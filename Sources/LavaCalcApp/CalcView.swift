import Foundation
import LavaCalcCore
import LavaUI

/// Root view of LavaCalc (Basic mode).
struct CalcView: View {
    var session: CalcSession
    var editor: Editor

    var body: some View {
        let palette = CalcPalette.current
        let fonts = CalcFonts.shared
        let engine = session.engine

        return VStack(flexGrow: 1, padding: 0, spacing: 0) {
            // Draggable window header with controls and subtle mode indicator.
            header(palette: palette, fonts: fonts)

            // Two-tier numeric display.
            display(engine: engine, palette: palette, fonts: fonts)

            // Hairline divider separating readout and keypad.
            Spacer()
                .frame(height: .pt(1))
                .background(palette.divider)
                .padding(EdgeInsets(top: 0, leading: 16, bottom: 0, trailing: 16))

            // 5 × 4 tactile squircle keypad.
            keypad(engine: engine, palette: palette, fonts: fonts)
        }
        .background(palette.windowWash)
        .border(palette.windowBorder)
        .cornerRadius(WindowBridge.desktopCornerRadius)
        .backdropBlur(radius: 22, adaptation: 1, saturation: 1.7)
    }

    // MARK: - Header

    private func header(palette: CalcPalette, fonts: CalcFonts?) -> some View {
        HStack(padding: 0, alignment: .center, spacing: 8) {
            if WindowBridge.drawsOwnChrome {
                WindowControls([.close, .minimize])
            }
            Spacer()
            Text("BASIC", color: palette.badgeText, font: fonts?.badge, lineLimit: 1)
                .padding(EdgeInsets(top: 4, leading: 9, bottom: 4, trailing: 9))
                .background(palette.badgeFill)
                .border(palette.badgeBorder)
                .cornerRadius(999)
        }
        .padding(EdgeInsets(top: 12, leading: 16, bottom: 4, trailing: 16))
        .windowDrag(doubleClickMaximizes: false)
    }

    // MARK: - Display

    private func display(
        engine: CalculatorEngine, palette: CalcPalette, fonts: CalcFonts?
    ) -> some View {
        let readout = engine.displayText
        let readoutFont = fonts?.displayFont(for: readout)
        let copied = session.showCopiedBadge

        return VStack(flexGrow: 1, padding: 0, spacing: 6) {
            Spacer()

            // Secondary row: "COPIED" toast or the current/completed expression.
            HStack(padding: 0, alignment: .center, spacing: 0) {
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

    // MARK: - Keypad

    private func keypad(
        engine: CalculatorEngine, palette: CalcPalette, fonts: CalcFonts?
    ) -> some View {
        let activeOp = engine.activeOperator
        let gap: Float = 10

        return VStack(padding: 16, spacing: gap) {
            // Row 1: AC/C, ±, %, ÷
            HStack(padding: 0, spacing: gap) {
                CalcKey(
                    label: engine.clearLabel, role: .utility, palette: palette, fonts: fonts
                ) { session.clear() }
                CalcKey(
                    label: "±", role: .utility, palette: palette, fonts: fonts
                ) { session.toggleSign() }
                CalcKey(
                    label: "%", role: .utility, palette: palette, fonts: fonts
                ) { session.percent() }
                CalcKey(
                    label: "÷", role: activeOp == .divide ? .opActive : .op,
                    palette: palette, fonts: fonts
                ) { session.op(.divide) }
            }

            // Row 2: 7, 8, 9, ×
            HStack(padding: 0, spacing: gap) {
                CalcKey(label: "7", role: .digit, palette: palette, fonts: fonts) { session.digit(7) }
                CalcKey(label: "8", role: .digit, palette: palette, fonts: fonts) { session.digit(8) }
                CalcKey(label: "9", role: .digit, palette: palette, fonts: fonts) { session.digit(9) }
                CalcKey(
                    label: "×", role: activeOp == .multiply ? .opActive : .op,
                    palette: palette, fonts: fonts
                ) { session.op(.multiply) }
            }

            // Row 3: 4, 5, 6, −
            HStack(padding: 0, spacing: gap) {
                CalcKey(label: "4", role: .digit, palette: palette, fonts: fonts) { session.digit(4) }
                CalcKey(label: "5", role: .digit, palette: palette, fonts: fonts) { session.digit(5) }
                CalcKey(label: "6", role: .digit, palette: palette, fonts: fonts) { session.digit(6) }
                CalcKey(
                    label: "−", role: activeOp == .subtract ? .opActive : .op,
                    palette: palette, fonts: fonts
                ) { session.op(.subtract) }
            }

            // Row 4: 1, 2, 3, +
            HStack(padding: 0, spacing: gap) {
                CalcKey(label: "1", role: .digit, palette: palette, fonts: fonts) { session.digit(1) }
                CalcKey(label: "2", role: .digit, palette: palette, fonts: fonts) { session.digit(2) }
                CalcKey(label: "3", role: .digit, palette: palette, fonts: fonts) { session.digit(3) }
                CalcKey(
                    label: "+", role: activeOp == .add ? .opActive : .op,
                    palette: palette, fonts: fonts
                ) { session.op(.add) }
            }

            // Row 5: ⌫, 0, ., =
            HStack(padding: 0, spacing: gap) {
                CalcKey(
                    label: "", role: .digit, isBackspace: true, palette: palette, fonts: fonts
                ) { session.backspace() }
                CalcKey(label: "0", role: .digit, palette: palette, fonts: fonts) { session.digit(0) }
                CalcKey(label: ".", role: .digit, palette: palette, fonts: fonts) { session.decimalPoint() }
                CalcKey(label: "=", role: .equals, palette: palette, fonts: fonts) { session.evaluate() }
            }
        }
    }
}

// MARK: - Key Component

private enum CalcKeyRole {
    case digit
    case utility
    case op
    case opActive
    case equals
}

private struct CalcKey: View {
    var label: String
    var role: CalcKeyRole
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
            case .utility:
                return (palette.utilityFill, palette.utilityHover, palette.utilityBorder,
                        palette.utilityText, fonts?.keyUtility)
            case .op:
                return (palette.opFill, palette.opHover, palette.opBorder,
                        palette.opText, fonts?.keyOperator)
            case .opActive:
                return (palette.opActiveFill, palette.opActiveHover, palette.opActiveBorder,
                        palette.opActiveText, fonts?.keyOperator)
            case .equals:
                return (palette.equalsFill, palette.equalsHover, palette.equalsBorder,
                        palette.equalsText, fonts?.keyOperator)
            }
        }()

        return HStack(
            flexGrow: 1, width: .pt(0), padding: 0, alignment: .center,
            spacing: 0, onClick: action
        ) {
            Spacer()
            if isBackspace {
                BackspaceGlyph(color: ink)
            } else {
                Text(label, color: ink, font: font, lineLimit: 1, align: .center)
            }
            Spacer()
        }
        .frame(height: .pt(58))
        .background(fill)
        .hoverBackground(hover)
        .border(border)
        .cornerRadius(16)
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
