import LavaUI
import LavaTermCore

/// `Color` views of `TerminalPalette`. The numbers live in the core
/// enum; this is just the LavaUI wrapping so a cell, the window wash
/// and the caret cannot drift apart.
extension TerminalPalette {
    static var terminalFill: Color { color(defaultBg, a: windowAlpha) }
    static var selectionFill: Color { color(selection, a: selectionAlpha) }
    static var cursorFill: Color { color(cursor, a: cursorAlpha) }

    static func color(_ rgb: RGB, a: Float = 1) -> Color {
        Color(r: rgb.r, g: rgb.g, b: rgb.b, a: a)
    }
}

/// Pairs the grid's default ink and ANSI swatches with the surface it paints.
struct TerminalGridColors {
    private static let lightANSI = [
        0x11_15_1b, 0xa4_29_31, 0x23_61_26, 0x73_57_11,
        0x28_4e_9a, 0x83_25_75, 0x0a_5e_69, 0x41_47_50,
        0x59_63_71, 0xb6_33_3b, 0x34_73_37, 0x7e_62_21,
        0x2d_60_b3, 0x97_3b_8f, 0x17_6d_79, 0x59_60_6a,
    ].map { Color(rgb24: $0) }

    let fill: Color
    private let ink: Color
    private let paper: Color
    private let usesLightPalette: Bool

    init(background: Color? = nil, foreground: Color? = nil) {
        fill = background ?? TerminalPalette.terminalFill
        paper = fill.opacity(1)
        usesLightPalette = paper.luminance > 0.5
        ink = foreground ?? (usesLightPalette ? Self.lightANSI[0] : TerminalPalette.color(TerminalPalette.defaultFg))
    }

    func foreground(of cell: TerminalCell) -> Color {
        resolve(cell.displayFg, default: cell.inverse ? paper : ink)
    }

    func background(of cell: TerminalCell) -> Color {
        resolve(cell.displayBg, default: cell.inverse ? ink : paper)
    }

    func cursor(over cell: TerminalCell) -> Color {
        usesLightPalette ? (cell.inverse ? paper : ink).opacity(0.30) : TerminalPalette.cursorFill
    }

    private func resolve(_ color: TerminalColor, default fallback: Color) -> Color {
        if color == .default { return fallback }
        if usesLightPalette, case .index(let index) = color, index < 16 {
            return Self.lightANSI[Int(index)]
        }
        return TerminalPalette.color(TerminalPalette.rgb(for: color, isForeground: true))
    }
}
