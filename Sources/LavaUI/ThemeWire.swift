// A `Theme` as bytes, for an extension view that runs elsewhere — a WASM
// guest — and must look like the editor it sits in. Compiled on both sides,
// so there is one format. Colours travel as four floats each, exactly, so a
// guest's fills are the editor's to the bit.
//
//   version:u32  colours: 13 × (r g b a):f32  borderWidth cornerRadius
//   controlPadding stackSpacing caretWidth focusRingWidth:f32
//   focusRingStyle:u32  hasFocusRingColor:u32  focusRingColor: 4 × f32
//   restingOutline:u32
//
// All little-endian.

public enum ThemeWire {
    public static let version: UInt32 = 1
    static let size = 4 + 13 * 16 + 6 * 4 + 4 + 4 + 16 + 4

    public static func encode(_ theme: Theme) -> [UInt8] {
        var out: [UInt8] = []
        out.reserveCapacity(size)
        func word(_ value: UInt32) { for shift in 0..<4 { out.append(UInt8(truncatingIfNeeded: value >> (8 * shift))) } }
        func float(_ value: Float) { word(value.bitPattern) }
        func color(_ value: Color) { float(value.r); float(value.g); float(value.b); float(value.a) }
        word(version)
        for value in [theme.textPrimary, theme.textSecondary, theme.textMuted, theme.textDim, theme.accent,
                      theme.selected, theme.background, theme.panel, theme.inset, theme.canvas, theme.hover,
                      theme.selectionFill, theme.border] {
            color(value)
        }
        for value in [theme.borderWidth, theme.cornerRadius, theme.controlPadding, theme.stackSpacing,
                      theme.caretWidth, theme.focusRingWidth] {
            float(value)
        }
        let style: UInt32 = switch theme.focusRingStyle {
        case .none: 0
        case .underline: 1
        case .rectangle: 2
        case .rounded: 3
        }
        word(style)
        word(theme.focusRingColor == nil ? 0 : 1)
        color(theme.focusRingColor ?? Color(r: 0, g: 0, b: 0, a: 0))
        word(theme.restingOutline ? 1 : 0)
        return out
    }

    /// Nil for bytes of another version, length or with a value no theme
    /// has (a colour or a size that is not finite, an unknown ring style).
    public static func decode(_ bytes: [UInt8]) -> Theme? {
        guard bytes.count == size else { return nil }
        var at = 0
        func word() -> UInt32 {
            defer { at += 4 }
            return (0..<4).reduce(0) { $0 | UInt32(bytes[at + $1]) << (8 * UInt32($1)) }
        }
        func float() -> Float? {
            let value = Float(bitPattern: word())
            return value.isFinite ? value : nil
        }
        func color() -> Color? {
            guard let r = float(), let g = float(), let b = float(), let a = float() else { return nil }
            return Color(r: r, g: g, b: b, a: a)
        }
        guard word() == version else { return nil }
        var colors: [Color] = []
        for _ in 0..<13 {
            guard let value = color() else { return nil }
            colors.append(value)
        }
        var sizes: [Float] = []
        for _ in 0..<6 {
            guard let value = float(), value >= 0, value <= 1000 else { return nil }
            sizes.append(value)
        }
        let style: FocusRingStyle
        switch word() {
        case 0: style = .none
        case 1: style = .underline
        case 2: style = .rectangle
        case 3: style = .rounded
        default: return nil
        }
        let hasRingColor = word() != 0
        guard let ringColor = color() else { return nil }
        let restingOutline = word() != 0
        return Theme(
            textPrimary: colors[0], textSecondary: colors[1], textMuted: colors[2], textDim: colors[3],
            accent: colors[4], selected: colors[5],
            background: colors[6], panel: colors[7], inset: colors[8], canvas: colors[9],
            hover: colors[10], selectionFill: colors[11], border: colors[12],
            borderWidth: sizes[0], cornerRadius: sizes[1], controlPadding: sizes[2], stackSpacing: sizes[3],
            caretWidth: sizes[4], focusRingStyle: style, focusRingWidth: sizes[5],
            focusRingColor: hasRingColor ? ringColor : nil, restingOutline: restingOutline
        )
    }
}
