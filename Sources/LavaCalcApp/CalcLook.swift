import Foundation
import LavaUI

/// Theme-aware colour tokens for LavaCalc.
///
/// Follows the desktop's active `Theme.current` (both dark and light themes)
/// while keeping the translucent glass feel of the Lava panels.
struct CalcPalette {
    let windowWash: Color
    let windowBorder: Color
    let divider: Color
    let textPrimary: Color
    let textSecondary: Color
    let textError: Color

    let badgeFill: Color
    let badgeBorder: Color
    let badgeText: Color

    let digitFill: Color
    let digitHover: Color
    let digitBorder: Color
    let digitText: Color

    let utilityFill: Color
    let utilityHover: Color
    let utilityBorder: Color
    let utilityText: Color

    let opFill: Color
    let opHover: Color
    let opBorder: Color
    let opText: Color

    let opActiveFill: Color
    let opActiveHover: Color
    let opActiveBorder: Color
    let opActiveText: Color

    let equalsFill: Color
    let equalsHover: Color
    let equalsBorder: Color
    let equalsText: Color

    static var current: CalcPalette {
        let theme = Theme.current
        let light = theme.background.luminance > 0.5
        let accent = theme.accent
        let onAccent = accent.luminance > 0.55
            ? Color(r: 0.08, g: 0.10, b: 0.09, a: 1)
            : Color(r: 1, g: 1, b: 1, a: 1)

        if light {
            let white = Color(r: 1, g: 1, b: 1, a: 1)
            return CalcPalette(
                windowWash: theme.panel.opacity(0.68),
                windowBorder: white.opacity(0.60),
                divider: theme.textPrimary.opacity(0.10),
                textPrimary: theme.textPrimary,
                textSecondary: theme.textSecondary,
                textError: Color(r: 0.78, g: 0.18, b: 0.22, a: 1),
                badgeFill: theme.textPrimary.opacity(0.06),
                badgeBorder: theme.textPrimary.opacity(0.10),
                badgeText: theme.textSecondary,
                digitFill: white.opacity(0.58),
                digitHover: white.opacity(0.80),
                digitBorder: white.opacity(0.68),
                digitText: theme.textPrimary,
                utilityFill: theme.textPrimary.opacity(0.07),
                utilityHover: theme.textPrimary.opacity(0.13),
                utilityBorder: theme.textPrimary.opacity(0.10),
                utilityText: theme.textPrimary.opacity(0.85),
                opFill: accent.opacity(0.15),
                opHover: accent.opacity(0.24),
                opBorder: accent.opacity(0.28),
                opText: accent.mixed(with: Color(r: 0, g: 0, b: 0, a: 1), 0.25),
                opActiveFill: accent,
                opActiveHover: accent.mixed(with: Color(r: 0, g: 0, b: 0, a: 1), 0.08),
                opActiveBorder: white.opacity(0.35),
                opActiveText: onAccent,
                equalsFill: accent,
                equalsHover: accent.mixed(with: Color(r: 0, g: 0, b: 0, a: 1), 0.10),
                equalsBorder: white.opacity(0.30),
                equalsText: onAccent
            )
        } else {
            let white = Color(r: 1, g: 1, b: 1, a: 1)
            return CalcPalette(
                windowWash: theme.panel.opacity(0.66),
                windowBorder: white.opacity(0.12),
                divider: white.opacity(0.08),
                textPrimary: theme.textPrimary,
                textSecondary: theme.textSecondary.mixed(with: theme.textPrimary, 0.20),
                textError: Color(r: 0.96, g: 0.44, b: 0.46, a: 1),
                badgeFill: white.opacity(0.06),
                badgeBorder: white.opacity(0.10),
                badgeText: theme.textSecondary.mixed(with: theme.textPrimary, 0.25),
                digitFill: white.opacity(0.065),
                digitHover: white.opacity(0.13),
                digitBorder: white.opacity(0.09),
                digitText: theme.textPrimary,
                utilityFill: white.opacity(0.12),
                utilityHover: white.opacity(0.19),
                utilityBorder: white.opacity(0.13),
                utilityText: theme.textPrimary,
                opFill: accent.opacity(0.18),
                opHover: accent.opacity(0.28),
                opBorder: accent.opacity(0.30),
                opText: accent.lightened(0.25),
                opActiveFill: accent,
                opActiveHover: accent.lightened(0.08),
                opActiveBorder: white.opacity(0.35),
                opActiveText: onAccent,
                equalsFill: accent,
                equalsHover: accent.lightened(0.10),
                equalsBorder: white.opacity(0.28),
                equalsText: onAccent
            )
        }
    }
}

/// Bundled Figtree faces registered once at startup.
///
/// Tabular figures (`tnum`) keep digits aligned as the readout updates.
struct CalcFonts {
    let displayXL: UIFont
    let displayL: UIFont
    let displayM: UIFont
    let displayS: UIFont
    let expression: UIFont
    let keyDigit: UIFont
    let keyOperator: UIFont
    let keyUtility: UIFont
    let badge: UIFont

    nonisolated(unsafe) static var shared: CalcFonts?

    static func load(into editor: Editor) -> CalcFonts? {
        func face(
            _ file: String, _ size: Float, features: [String] = [],
            letterSpacing: Float = 0
        ) -> UIFont? {
            guard let path = BundledFont.path(file),
                  let font = UIFont(
                      path: path, pixelSize: size, features: features,
                      letterSpacing: letterSpacing
                  )
            else { return nil }
            font.registerWithEngine(editor)
            if let base = FontStore.default {
                let paths = [base.path] + base.fallbacks.map(\.path)
                font.useFallbacks(
                    paths.map { FontFallback(path: $0, pixelSize: size) },
                    into: editor
                )
            }
            return font
        }

        guard let displayXL = face("Figtree-SemiBold", 52, features: ["tnum"]),
              let displayL = face("Figtree-SemiBold", 40, features: ["tnum"]),
              let displayM = face("Figtree-SemiBold", 30, features: ["tnum"]),
              let displayS = face("Figtree-SemiBold", 22, features: ["tnum"]),
              let expression = face("Figtree-Regular", 15, features: ["tnum"]),
              let keyDigit = face("Figtree-SemiBold", 21, features: ["tnum"]),
              let keyOperator = face("Figtree-SemiBold", 24),
              let keyUtility = face("Figtree-SemiBold", 17),
              let badge = face("Figtree-Bold", 10.5, letterSpacing: 0.08)
        else { return nil }

        return CalcFonts(
            displayXL: displayXL,
            displayL: displayL,
            displayM: displayM,
            displayS: displayS,
            expression: expression,
            keyDigit: keyDigit,
            keyOperator: keyOperator,
            keyUtility: keyUtility,
            badge: badge
        )
    }

    /// Picks the largest display face that fits the current readout length cleanly.
    func displayFont(for text: String) -> UIFont {
        switch text.count {
        case 0...9: return displayXL
        case 10...12: return displayL
        case 13...16: return displayM
        default: return displayS
        }
    }
}
