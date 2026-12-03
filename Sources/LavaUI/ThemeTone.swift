extension Theme {
    /// Paired colors for tinted badges, selected rows, and solid actions.
    public struct Tone: Equatable, Sendable {
        /// Tinted surface and its hover variant. Both use `ink` for text.
        public let tint: Color
        public let tintHover: Color
        /// Colored foreground readable on the tint and on ordinary surfaces.
        public let ink: Color
        /// Solid surface and its hover variant. Both use `onSolid` for text.
        public let solid: Color
        public let solidHover: Color
        public let onSolid: Color
    }

    public var accentTone: Tone { tone(basedOn: accent) }
    public var successTone: Tone { statusTone(light: 0x51_6b_30, dark: 0x93_c4_78) }
    public var warningTone: Tone { statusTone(light: 0x8a_58_20, dark: 0xf1_bb_69) }
    public var dangerTone: Tone { statusTone(light: 0xa2_3e_3b, dark: 0xf3_98_94) }

    private var hasLightSurface: Bool { background.luminance > 0.5 }

    private func statusTone(light: UInt32, dark: UInt32) -> Tone {
        tone(basedOn: Color(rgb24: hasLightSurface ? light : dark))
    }

    private func tone(basedOn color: Color) -> Tone {
        // Opaque tints keep the pair's contrast consistent over any surface.
        let color = color.opacity(1)
        let tint = background.mixed(with: color, 0.18).opacity(1)
        let tintHover = background.mixed(with: color, 0.27).opacity(1)
        let ink = Self.readable(color, on: [background, panel, inset, hover, tint, tintHover],
                                toward: hasLightSurface ? .black : .white)
        let darkInk = background.luminance < 0.35 ? background.opacity(1) : .black
        let lightInk = background.luminance > 0.75 ? background.opacity(1) : .white
        let solid = color.mixed(with: hasLightSurface ? .black : .white, 0.06)
        let onSolid = solid.contrast(with: darkInk) >= 4.5 ? darkInk
            : solid.contrast(with: lightInk) >= 4.5 ? lightInk
            : solid.contrast(with: .black) >= 4.5 ? .black : .white
        let solidHover = solid.mixed(with: onSolid.luminance > 0.5 ? .black : .white, 0.15)
        return Tone(tint: tint, tintHover: tintHover, ink: ink,
                    solid: solid, solidHover: solidHover, onSolid: onSolid)
    }

    private static func readable(_ color: Color, on fills: [Color], toward endpoint: Color) -> Color {
        for step in 0..<10 {
            let ink = color.mixed(with: endpoint, Float(step) / 10)
            if fills.allSatisfy({ ink.contrast(with: $0) >= 4.5 }) { return ink }
        }
        return endpoint
    }
}

extension Color {
    /// Contrast ratio of two opaque sRGB colors.
    func contrast(with other: Color) -> Float {
        func relativeLuminance(_ color: Color) -> Float {
            let color = color.linear
            return 0.2126 * color.r + 0.7152 * color.g + 0.0722 * color.b
        }
        let a = relativeLuminance(self), b = relativeLuminance(other)
        return (max(a, b) + 0.05) / (min(a, b) + 0.05)
    }
}
