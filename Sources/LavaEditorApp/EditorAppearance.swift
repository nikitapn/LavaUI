import Foundation
import LavaEditorSettings
import LavaUI

struct EditorAppearance {
    let theme: Theme
    let usesPaper: Bool
    let scale: Float

    init(theme: Theme, scale: Float = 1) {
        self.scale = scale
        usesPaper = theme == .paper
        var colors = theme
        if usesPaper {
            colors.textPrimary = Color(rgb24: 0x20_1e_1d)
            colors.textSecondary = Color(rgb24: 0x64_5c_50)
            colors.textMuted = Color(rgb24: 0x82_79_6a)
            colors.textDim = Color(rgb24: 0xa1_97_86)
            colors.accent = Color(rgb24: 0x8c_49_1a)
            colors.panel = Color(rgb24: 0xeb_dd_c5)
            colors.inset = Color(rgb24: 0xf9_f4_ed)
            colors.hover = Color(rgb24: 0xdc_d3_c4)
            colors.selectionFill = Color(rgb24: 0xff_e1_d0)
            colors.border = Color(rgb24: 0xcb_be_aa)
        }
        colors.controlPadding *= scale
        colors.stackSpacing *= scale
        self.theme = colors
    }

    var currentLine: Color { usesPaper ? Color(rgb24: 0xff_f2_eb) : theme.canvas }
    var modified: Color { usesPaper ? Color(rgb24: 0xc6_71_39) : theme.accent }
    var thumb: Color { usesPaper ? Color(rgb24: 0xdc_d3_c4) : theme.border }
    var languageFill: Color { usesPaper ? Color(rgb24: 0xf0_fa_e1) : theme.canvas }
    var languageText: Color { usesPaper ? Color(rgb24: 0x3d_47_2b) : theme.textPrimary }
    /// A remote window's host answering: the green of the window controls'
    /// maximize on paper.
    var connected: Color { usesPaper ? Color(rgb24: 0x7a_8a_5e) : Color(rgb24: 0x5f_b3_6a) }

    var windowControls: WindowControlsStyle {
        guard usesPaper else { return WindowControlsStyle(size: 13 * scale) }
        return WindowControlsStyle(
            size: 13 * scale,
            close: Color(rgb24: 0xc6_71_39), minimize: Color(rgb24: 0xf6_a0_6b),
            maximize: Color(rgb24: 0x7a_8a_5e)
        )
    }

    var documentTheme: Theme {
        var document = theme
        document.controlPadding = 8 * scale
        return document
    }
}

struct EditorFonts {
    private(set) var document: UIFont?
    private(set) var documentBold: UIFont?
    private(set) var documentItalic: UIFont?
    private(set) var documentBoldItalic: UIFont?
    let dialogHeading: UIFont?
    let tab: UIFont?
    let tabSelected: UIFont?
    let tabPreview: UIFont?
    let status: UIFont?
    let statusEmphasis: UIFont?
    let commitTitle: UIFont?
    let commitBody: UIFont?

    init(editor: Editor?, scale: Float) {
        let tabSize = (14 * scale).rounded()
        let statusSize = (13 * scale).rounded()
        dialogHeading = Self.load(BundledFont.path("Caprasimo-Regular"), size: (19 * scale).rounded(), editor: editor)
        tab = Self.load(BundledFont.path("Figtree-Regular"), size: tabSize, editor: editor)
        tabSelected = Self.load(BundledFont.path("Figtree-SemiBold"), size: tabSize, editor: editor)
        let catalog = FontCatalog.installed
        let preferred = ["Figtree", "Adwaita Sans", "Inter", "Liberation Sans"].compactMap {
            catalog.family(named: $0)
        }
        let (sans, other) = (
            catalog.families.filter { $0.category == .sans },
            catalog.families.filter { $0.category != .sans }
        )
        tabPreview = (preferred + sans + other).lazy
            .filter { $0.availableStyles.contains(.italic) }
            .compactMap { $0.face(for: .italic) }
            .compactMap { Self.load($0.path, size: tabSize, faceIndex: $0.index, editor: editor) }
            .first
        status = Self.load(BundledFont.path("Figtree-Regular"), size: statusSize, editor: editor)
        statusEmphasis = Self.load(BundledFont.path("Figtree-SemiBold"), size: statusSize, editor: editor)
        commitTitle = Self.load(BundledFont.path("Figtree-Bold"), size: (19 * scale).rounded(), editor: editor)
        commitBody = Self.load(BundledFont.path("OpenSans-Regular"), size: (15 * scale).rounded(),
                               lineHeight: 1.5, editor: editor)
    }

    mutating func updateDocument(_ settings: EditorPreferences, size: Float, editor: Editor?) -> String? {
        guard let editor else { return nil }
        let catalog = FontCatalog.installed
        func load(_ path: String?, index: UInt32 = 0) -> UIFont? {
            Self.load(path, size: size, faceIndex: index,
                      lineHeight: settings.lineHeight, editor: editor)
        }
        func loadFace(_ family: String, style: FontStyle) -> UIFont? {
            guard let face = catalog.resolveFace(family: family, style: style) else { return nil }
            return load(face.path, index: face.index)
        }
        func faces(_ family: String) -> (regular: UIFont, bold: UIFont, italic: UIFont?, boldItalic: UIFont?)? {
            guard let regular = loadFace(family, style: .regular),
                  let bold = loadFace(family, style: .bold) else { return nil }
            let italic = loadFace(family, style: .italic)
            let boldItalic = loadFace(family, style: .boldItalic)
            return (regular, bold, italic, boldItalic)
        }

        let requested = settings.fontFamily
        if let loaded = faces(requested) {
            document = loaded.regular
            documentBold = loaded.bold
            documentItalic = loaded.italic
            documentBoldItalic = loaded.boldItalic
            return nil
        }

        let fallback = EditorPreferences.defaults.fontFamily
        if requested.caseInsensitiveCompare(fallback) != .orderedSame,
           let loaded = faces(fallback) {
            document = loaded.regular
            documentBold = loaded.bold
            documentItalic = loaded.italic
            documentBoldItalic = loaded.boldItalic
            return "Could not load font family '\(requested)'. Using '\(fallback)'."
        }
        document = load(BundledFont.path("Figtree-Regular"))
        documentBold = load(BundledFont.path("Figtree-Bold"))
        documentItalic = nil
        documentBoldItalic = nil
        return "Could not load font family '\(requested)'. Using bundled Figtree."
    }

    private static func load(
        _ path: String?, size: Float, faceIndex: UInt32 = 0, lineHeight: Float? = nil, editor: Editor?
    ) -> UIFont? {
        guard let editor, let path,
              let font = UIFont(path: path, pixelSize: size, faceIndex: faceIndex, lineHeightMultiple: lineHeight),
              font.registerWithEngine(editor) else { return nil }

        if let base = FontStore.default {
            let paths = [base.path] + base.fallbacks.map(\.path)
            font.useFallbacks(paths.map { FontFallback(path: $0, pixelSize: size) }, into: editor)
        }
        return font
    }
}
