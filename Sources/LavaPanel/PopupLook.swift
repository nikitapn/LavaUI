import Foundation
import LavaUI
import LavaClient

/// The rest of the design's palette, for the popups: neutrals and the second
/// (sage) accent, which the bar itself never needs. The design's values on
/// paper; the nearest theme role elsewhere.
struct PopupPalette {
    var bar: PanelPalette
    var neutral200: Color
    var neutral300: Color
    var neutral400: Color
    var neutral600: Color
    var neutral700: Color
    var accent100: Color
    var activeRowHover: Color
    var accent300: Color
    var accent700: Color
    var sage100: Color
    var sage200: Color
    var sage600: Color
    var sage700: Color
    var sage800: Color
    /// The card's rim.
    var rim: Color
    /// A row under the pointer.
    var rowHover: Color
    /// A neutral icon button's resting surface.
    var controlFill: Color
    /// The wash behind rows of controls and their secondary labels.
    var deviceGlass: Color
    /// A slider's empty track.
    var track: Color

    static var current: PopupPalette { PopupPalette(theme: Theme.current) }

    init(theme: Theme) {
        bar = PanelPalette(theme: theme)
        if theme == .paper {
            neutral200 = Color(rgb24: 0xee_e7_db)
            neutral300 = Color(rgb24: 0xdc_d3_c4)
            neutral400 = Color(rgb24: 0xc0_b6_a5)
            neutral600 = Color(rgb24: 0x82_79_6a)
            neutral700 = Color(rgb24: 0x64_5c_50)
            accent100 = Color(rgb24: 0xff_f2_eb)
            activeRowHover = bar.accentSoft
            accent300 = Color(rgb24: 0xff_c6_a5)
            accent700 = Color(rgb24: 0x8c_49_1a)
            sage100 = Color(rgb24: 0xf0_fa_e1)
            sage200 = Color(rgb24: 0xe1_ee_cc)
            sage600 = Color(rgb24: 0x72_81_57)
            sage700 = Color(rgb24: 0x56_63_3f)
            sage800 = Color(rgb24: 0x3d_47_2b)
            rim = Color(r: 1, g: 1, b: 1, a: 0.6)
            rowHover = Color(r: 1, g: 1, b: 1, a: 0.55)
            controlFill = .white.opacity(0.44)
            deviceGlass = bar.glassStrong
            track = Color(rgb24: 0x20_1e_1d).opacity(0.18)
            return
        }
        let light = theme.background.luminance > 0.5
        let accent = theme.accentTone
        let success = theme.successTone
        neutral200 = theme.inset
        neutral300 = theme.hover
        neutral400 = theme.border
        neutral600 = theme.textDim
        neutral700 = theme.textMuted
        accent100 = light ? theme.selectionFill.opacity(0.6) : accent.tint
        activeRowHover = light ? theme.selectionFill : accent.tintHover
        accent300 = theme.accent.opacity(0.5)
        accent700 = light ? theme.selected : theme.accent
        let sage = Color(rgb24: 0x7a_8a_5e)
        sage100 = light ? sage.opacity(0.18) : success.tint
        sage200 = light ? sage.opacity(0.30) : success.tintHover
        sage600 = light ? sage : success.solid
        sage700 = light ? sage.darkened(0.25) : success.ink
        sage800 = light ? sage.darkened(0.45) : success.ink
        rim = Color(r: 1, g: 1, b: 1, a: light ? 0.6 : 0.12)
        rowHover = light ? .white.opacity(0.55) : theme.panel.mixed(with: theme.textPrimary, 0.13)
        controlFill = light ? .white.opacity(0.44) : theme.panel.mixed(with: theme.textPrimary, 0.09)
        deviceGlass = light ? bar.glassStrong : bar.glassStrong.opacity(0.88)
        track = theme.textPrimary.opacity(light ? 0.18 : 0.28)
        if !light {
            bar.accentInk = accent.ink
            bar.textSoft = theme.textSecondary.mixed(with: theme.textPrimary, 0.20)
        }
    }
}

/// Every face the popups use. Loaded once, after the editor exists: a face
/// built in `body` would reopen FreeType on every clock tick.
struct PopupFonts {
    /// Caprasimo, for a calendar's month and a track's title — and at 16,
    /// the initial on the session card's avatar.
    let heading16: UIFont
    let heading18: UIFont
    let heading19: UIFont
    let heading22: UIFont
    let title15: UIFont
    let body14: UIFont
    let body14Semi: UIFont
    let body14Bold: UIFont
    /// Bold tabular percentage on the volume OSD pill.
    let osdPercent: UIFont
    let small13: UIFont
    let small13Semi: UIFont
    /// A level beside its slider: "25%", without the width shifting.
    let small13SemiTabular: UIFont
    let caption12: UIFont
    /// Times on a seek bar, ISO week numbers: figures that hold their width.
    let caption12Tabular: UIFont
    let week10: UIFont
    /// Spaced-out uppercase section labels: OUTPUT, DEVICES, VPN.
    let kicker: UIFont
    /// The weekday strip over a month: M T W T F S S.
    let weekday: UIFont
    let tag: UIFont

    static func load(into editor: Editor) -> PopupFonts? {
        func face(_ file: String, _ size: Float, features: [String] = [],
                  letterSpacing: Float = 0) -> UIFont? {
            guard let path = BundledFont.path(file),
                  let font = UIFont(path: path, pixelSize: size, features: features,
                                    letterSpacing: letterSpacing)
            else { return nil }
            font.registerWithEngine(editor)
            if let base = FontStore.default {
                let paths = [base.path] + base.fallbacks.map(\.path)
                font.useFallbacks(paths.map { FontFallback(path: $0, pixelSize: size) },
                                  into: editor)
            }
            return font
        }
        guard let heading16 = face("Caprasimo-Regular", 16),
              let heading18 = face("Caprasimo-Regular", 18),
              let heading19 = face("Caprasimo-Regular", 19),
              let heading22 = face("Caprasimo-Regular", 22),
              let title15 = face("Figtree-Bold", 15),
              let body14 = face("Figtree-Regular", 14),
              let body14Semi = face("Figtree-SemiBold", 14),
              let body14Bold = face("Figtree-Bold", 14),
              let osdPercent = face("Figtree-Bold", 16, features: ["tnum"]),
              let small13 = face("Figtree-Regular", 13),
              let small13Semi = face("Figtree-SemiBold", 13),
              let small13SemiTabular = face("Figtree-SemiBold", 13, features: ["tnum"]),
              let caption12 = face("Figtree-Regular", 12),
              let caption12Tabular = face("Figtree-Regular", 12, features: ["tnum"]),
              let week10 = face("Figtree-Regular", 10.5, features: ["tnum"]),
              let kicker = face("Figtree-Bold", 11, letterSpacing: 0.1),
              let weekday = face("Figtree-Bold", 11, letterSpacing: 0.06),
              let tag = face("Figtree-Regular", 11, letterSpacing: 0.02)
        else { return nil }
        return PopupFonts(
            heading16: heading16, heading18: heading18, heading19: heading19, heading22: heading22,
            title15: title15, body14: body14, body14Semi: body14Semi,
            body14Bold: body14Bold, osdPercent: osdPercent, small13: small13, small13Semi: small13Semi,
            small13SemiTabular: small13SemiTabular,
            caption12: caption12, caption12Tabular: caption12Tabular, week10: week10,
            kicker: kicker, weekday: weekday, tag: tag)
    }
}

nonisolated(unsafe) var popupFonts: PopupFonts!

/// The card every popup is: a plate of stronger glass with a white rim and
/// round corners, frosted on its own rectangle so the frost takes the card's
/// corner rather than the window's.
///
/// An inner view, not the popup's root: a root's frost is the window's and
/// is cut to the desktop's corner radius, which is half the card's.
struct PopupCard<Content: View>: View {
    var padding: Float
    /// The design's 24, or 20 for the session card.
    var radius: Float
    var wash: Color?
    var content: Content

    init(padding: Float = 12, radius: Float = 24, wash: Color? = nil, @ViewBuilder content: () -> Content) {
        self.padding = padding
        self.radius = radius
        self.wash = wash
        self.content = content()
    }

    var body: some View {
        let palette = PopupPalette.current
        return VStack(flexGrow: 1, padding: 0, spacing: 0) {
            VStack(flexGrow: 1, padding: padding, spacing: 0) {
                content
            }
            .background(wash ?? palette.bar.glassStrong)
            .border(palette.rim)
            .cornerRadius(radius)
            .backdropBlur(radius: 22, adaptation: 0, saturation: 1.7)
        }
    }
}

/// A card whose rows scroll once there are more than fit: Wi-Fi, sound,
/// Bluetooth.
///
/// The padding above and below is the card's, outside the scroll, not the
/// rows'. A scroll view clips to a rectangle and the card's corners are 24px
/// round, so a viewport that reached the card's edge let a row scrolled to
/// the bottom draw through the curve and over the rim. Inset by the padding,
/// the rectangle's corners sit inside the curve.
///
/// `fits` is the height its rows add up to. A card is opened at that size,
/// and when the rows change while it is up — the VPNs arrive a moment after
/// the network card opens — the popup is resized to the new one instead of
/// scrolling a list there is room to show.
struct ScrollingCard<Content: View>: View {
    var padding: Float
    var fits: Float
    var content: Content

    init(padding: Float, fits: Float, @ViewBuilder content: () -> Content) {
        self.padding = padding
        self.fits = fits
        self.content = content()
    }

    var body: some View {
        let padding = padding
        PopupFit.follow(LavaApp.currentWindow, height: fits)
        // On a stack around the scroll view, not on the scroll view: padding
        // there lands inside the scroll node, which keeps the node — and its
        // clip — the card's full height.
        return PopupCard(padding: 0, wash: PopupPalette.current.deviceGlass) {
            VStack(flexGrow: 1, padding: 0, spacing: 0) {
                ScrollView(showsIndicator: true) {
                    VStack(padding: 0, spacing: 0) {
                        content
                    }
                    .padding(EdgeInsets(top: 0, leading: padding, bottom: 0, trailing: padding))
                }
                .agentId("card.scroll")
            }
            .padding(EdgeInsets(top: padding, leading: 0, bottom: padding, trailing: 0))
        }
    }
}

/// A card as tall as what is in it, for text that wraps: the popup is
/// opened at a guess and then follows the content's measured height.
struct FittedCard<Content: View>: View {
    var padding: Float
    var radius: Float
    var content: Content

    init(padding: Float, radius: Float = 24, @ViewBuilder content: () -> Content) {
        self.padding = padding
        self.radius = radius
        self.content = content()
    }

    var body: some View {
        let window = LavaApp.currentWindow
        let palette = PopupPalette.current
        // The card at its own height at the top of the popup, not stretched
        // to it. Stretched, the first frames showed a card as tall as the
        // guess the popup opened at, which then visibly shrank; at its own
        // height the resize only trims transparent surface under it.
        return VStack(flexGrow: 1, padding: 0, spacing: 0) {
            VStack(padding: padding, spacing: 0) {
                content
            }
            .background(palette.bar.glassStrong)
            .border(palette.rim)
            .cornerRadius(radius)
            .backdropBlur(radius: 22, adaptation: 0, saturation: 1.7)
            .onFrame { frame in
                PopupFit.follow(window, height: frame.h)
            }
            Spacer()
        }
    }
}

/// Keeps a popup the height its card asks for.
enum PopupFit {
    /// What each popup was last asked to be, so a body that runs every clock
    /// tick does not ask again for the size it is already becoming.
    nonisolated(unsafe) private static var asked: [WindowID: Float] = [:]

    static func follow(_ window: WindowID, height: Float) {
        guard window != .main, let editor = session.editor else { return }
        let size = editor.framebufferSize(window: window)
        guard size.w > 0 else { return }
        let want = height.rounded(.up)
        if abs(size.h - want) < 1 {
            asked[window] = nil
            return
        }
        guard asked[window] != want else { return }
        asked[window] = want
        // After the frame: `body` is no place to talk to the compositor, and
        // the window may be closing in this very pass.
        FrameTasks.after {
            guard LavaApp.isWindowOpen(window) else {
                asked[window] = nil
                return
            }
            LavaClient.resizePopup(window, width: size.w, height: want)
        }
    }
}

/// The design's controls, as LavaUI styles.
enum PopupStyles {
    /// 42×24, with a knob that contrasts with the track in either state.
    static func toggle(_ palette: PopupPalette, onTrack: Color? = nil) -> ToggleStyle {
        ToggleStyle(trackWidth: 42, trackHeight: 24, knobInset: 3,
                    offTrack: palette.neutral400, onTrack: onTrack ?? palette.bar.accent,
                    knob: palette.bar.onAccent.luminance > 0.5 ? .white : nil,
                    labelGap: 0, duration: 0.15)
    }

    /// A 6px track filled in the accent, under a white knob ringed in it.
    static func slider(_ palette: PopupPalette, width: Float) -> SliderStyle {
        var style = SliderStyle(
            trackWidth: width, trackThickness: 6, knobRadius: 8, knobHoverScale: 1.1,
            activeTrack: palette.bar.accent, inactiveTrack: palette.track,
            knob: palette.bar.onAccent, valueGap: 0, valueWidth: 0)
        style.knobRing = palette.bar.accent
        return style
    }
}

/// OUTPUT, DEVICES, VPN: a section's label.
struct Kicker: View {
    var text: String

    var body: some View {
        Text(text.uppercased(), color: PopupPalette.current.bar.textSoft, font: popupFonts.kicker)
            .padding(EdgeInsets(top: 0, leading: 8, bottom: 6, trailing: 8))
    }
}

/// A hairline across a card, between sections.
struct CardDivider: View {
    var body: some View {
        let color = PopupPalette.current.bar.divider
        return Canvas(label: "divider", width: .pct(100), height: .pt(1)) { list, frame in
            list.rect(x: frame.x, y: frame.y, w: frame.w, h: 1, color: color)
        }
    }
}

/// A glyph centred on a disc — a device, a network, a mute button.
struct IconDisc: View {
    var icon: [IconShape]
    var size: Float
    var glyph: Float
    var fill: Color
    var color: Color
    var strokeWidth: Float = 2.25
    var faint: [IconShape] = []
    var faintColor: Color = .clear

    var body: some View {
        HStack(width: .pt(size), height: .pt(size), padding: 0, alignment: .center, spacing: 0) {
            Spacer()
            Icon(icon, size: glyph, color: color, strokeWidth: strokeWidth,
                 faint: faint, faintColor: faintColor)
            Spacer()
        }
        .background(fill)
        .cornerRadius(size / 2)
    }
}

/// "Today", "Disconnect": an outlined pill on the card.
struct PillButton: View {
    var title: String
    /// Solid accent, for the one action a dialog is asking about.
    var prominent = false
    var isEnabled = true
    var agentId: String
    var action: () -> Void

    var body: some View {
        let palette = PopupPalette.current
        let ink = prominent ? palette.bar.onAccent : palette.bar.accentInk
        let hover = prominent ? palette.bar.accentHover : palette.bar.accentSoft
        return Text(title, color: isEnabled ? ink : ink.opacity(0.5),
                    font: popupFonts.small13Semi,
                    hoverFill: isEnabled ? hover : nil,
                    onClick: isEnabled ? action : nil)
            .padding(EdgeInsets(top: 5, leading: 14, bottom: 5, trailing: 14))
            .background(prominent ? palette.bar.accent : palette.bar.onAccent)
            .border(prominent ? palette.bar.accent : palette.accent300)
            .cornerRadius(14)
            .cursor(isEnabled ? .pointer : .arrow)
            .agentId(agentId)
    }
}

/// "Playing", "16": a small rounded label.
struct TagLabel: View {
    enum Tone { case sage, neutral }
    var text: String
    var tone: Tone

    var body: some View {
        let palette = PopupPalette.current
        let fill = tone == .sage ? palette.sage100 : palette.bar.onAccent
        let ink = tone == .sage ? palette.sage800 : palette.bar.textSoft
        return Text(text, color: ink, font: popupFonts.tag)
            .padding(EdgeInsets(top: 3, leading: 10, bottom: 3, trailing: 10))
            .background(fill)
            .cornerRadius(12)
    }
}

/// A round button holding one glyph, for a card: chevrons, transport, forget.
struct CardIconButton: View {
    var icon: [IconShape]
    var size: Float
    var glyph: Float
    var color: Color
    var hover: Color
    var fill: Color = .clear
    var strokeWidth: Float = 2.75
    var agentId: String
    var action: () -> Void

    var body: some View {
        HStack(width: .pt(size), height: .pt(size), padding: 0, alignment: .center, spacing: 0,
               onClick: action) {
            Spacer()
            Icon(icon, size: glyph, color: color, strokeWidth: strokeWidth)
            Spacer()
        }
        .background(fill)
        .hoverBackground(hover)
        .cornerRadius(size / 2)
        .cursor(.pointer)
        .agentId(agentId)
    }
}

/// More of the design's glyphs, for the cards.
extension PanelIcons {
    static let chevronLeft = "m15 6-6 6 6 6"
    static let chevronRight = "m9 6 6 6-6 6"
    static let close = "M18 6 6 18M6 6l12 12"
    static let plus = "M12 5v14M5 12h14"
    static let lock = "M5 11h14v10H5zM8 11V7a4 4 0 0 1 8 0v4"
    static let wifi = "M5 12.55a11 11 0 0 1 14 0M8.5 16.05a6 6 0 0 1 7 0M2 8.82a15 15 0 0 1 20 0M12 20h.01"
    static let spinner = "M21 12a9 9 0 1 1-6.2-8.56"
    static let mic = "M12 2a3 3 0 0 0-3 3v7a3 3 0 0 0 6 0V5a3 3 0 0 0-3-3ZM19 10v2a7 7 0 0 1-14 0v-2M12 19v3"
    static let micOff = "M2 2l20 20M9 9v3a3 3 0 0 0 5.1 2.1M15 9.3V5a3 3 0 0 0-5.9-.6M19 10v2a7 7 0 0 1-1.1 3.8M5 10v2a7 7 0 0 0 11.7 5.2M12 19v3"
    static let headphones = "M3 14h3a2 2 0 0 1 2 2v3a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2v-7a9 9 0 0 1 18 0v7a2 2 0 0 1-2 2h-1a2 2 0 0 1-2-2v-3a2 2 0 0 1 2-2h3"
    static let mouse = "M12 2a6 6 0 0 0-6 6v8a6 6 0 0 0 12 0V8a6 6 0 0 0-6-6ZM12 6v4"
    static let keyboard = "M2 6h20v12H2zM6 10h.01M10 10h.01M14 10h.01M18 10h.01M8 14h8"
    static let phone = "M7 2h10v20H7zM12 18h.01"
    static let speaker = "M5 2h14v20H5zM12 6h.01"
    static let gamepad = "M6 12h4M8 10v4M15 13h.01M18 11h.01M17.32 5H6.68a4 4 0 0 0-3.98 3.59l-.9 7.28A2.5 2.5 0 0 0 4.27 19c.6 0 1.17-.24 1.6-.66L8.5 15.7h7l2.63 2.63c.43.43 1 .67 1.6.67a2.5 2.5 0 0 0 2.47-3.13l-.9-7.28A4 4 0 0 0 17.32 5Z"
    static let device = "M12 2a10 10 0 1 0 0 20 10 10 0 0 0 0-20ZM12 8v4M12 16h.01"
    static let appDisc: [IconShape] = [.circle(cx: 12, cy: 12, r: 9), .circle(cx: 12, cy: 12, r: 3)]
}

extension MenuSession {
    /// Centred under the bar, the style's gap below it: where a dialog that
    /// belongs to no one control (About, a confirmation) hangs.
    func centredAnchor(width: Float) -> LavaApp.SurfaceAnchor {
        let host = LavaApp.mainLayoutHost
        let bar = host?.agentFrame(sid: "panel.bar")
        let barBottom = (bar.map { $0.y + $0.h } ?? panelMetrics.marginTop + panelMetrics.barHeight)
        let panelW = editor?.framebufferSize().w ?? 1280
        return LavaApp.SurfaceAnchor(x: max(8, (panelW - width) / 2), y: barBottom - 1,
                                     w: width, h: 1 + panelMetrics.popupGap - 6)
    }

    /// Where a popup hangs: the style's gap under the bar — the compositor
    /// adds its own 6 to an anchor's bottom — with its right edge
    /// `rightOverhang` past the right edge of what opened it, as the design
    /// places each card on the right of the bar. `leftAligned` lines its left
    /// edge up with the trigger's instead, for something on the left of the
    /// bar (the now-playing chip), whose card would otherwise run off the
    /// screen's left edge and be pushed back to it.
    ///
    /// Falls back to the right end of the screen before the first layout.
    func popupAnchor(under sid: String, width: Float, rightOverhang: Float = 0,
                     leftAligned: Bool = false)
        -> LavaApp.SurfaceAnchor
    {
        let host = LavaApp.mainLayoutHost
        let bar = host?.agentFrame(sid: "panel.bar")
        let barBottom = (bar.map { $0.y + $0.h } ?? panelMetrics.marginTop + panelMetrics.barHeight)
        let trigger = host?.agentFrame(sid: sid)
        let x: Float
        if leftAligned, let trigger {
            x = trigger.x
        } else if let trigger {
            x = trigger.x + trigger.w + rightOverhang - width
        } else {
            x = (editor?.framebufferSize().w ?? 1280) - panelMetrics.marginSide - width
        }
        // The compositor places a popup 6px under its anchor; the anchor's
        // height makes up the rest of the gap the style asks for.
        return LavaApp.SurfaceAnchor(x: max(0, x), y: barBottom - 1, w: 1,
                                     h: 1 + panelMetrics.popupGap - 6)
    }
}
