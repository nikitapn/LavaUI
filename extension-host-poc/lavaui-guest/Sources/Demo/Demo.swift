import CLavaUIHost
import CxxCanvas
import LavaUI

// A guest-side LavaUI view (ADR 002, ADR 004): laid out with Yoga and
// recorded into a draw list inside the WASI guest, with the editor's fonts.
// `lava_start` sets up once; `lava_frame` records a frame at the size the
// editor's tab has, and hands it over with `frame_submit`.

nonisolated(unsafe) var editor: Editor?
nonisolated(unsafe) var viewportFont: UIFont?
nonisolated(unsafe) var boldFont: UIFont?

@_cdecl("lava_start")
func start() -> Int32 {
    let guestEditor = Editor()
    let fonts = LavaResources.fontsDirectory
    // The editor's face for the view, at its size; the title is SemiBold
    // at the same size.
    guard let font = HostFonts.viewport() ?? UIFont(path: fonts + "/" + DemoFonts.regular, pixelSize: DemoFonts.size),
          let bold = UIFont(path: fonts + "/" + DemoFonts.semiBold, pixelSize: font.pixelSize) else {
        print("demo: the host would not load the faces")
        return 1
    }
    // The editor's fallback chain, as an app attaches its own: Figtree has
    // no ✓ or ✗.
    font.useFallbacks(HostFonts.fallbacks(pixelSize: font.pixelSize), into: guestEditor)
    // The viewport's face is slot 0, as for a native extension. Any other
    // face is registered, and its glyphs carry the id the editor gave it.
    guard bold.registerWithEngine(guestEditor) else {
        print("demo: the host would not register the bold face")
        return 1
    }
    print("demo: faces \(font.contentDigest.prefix(12))… and \(bold.contentDigest.prefix(12))…, bold is font \(bold.engineId)")
    editor = guestEditor
    viewportFont = font
    boldFont = bold
    return 0
}

@_cdecl("lava_frame")
func frame(width: Float, height: Float, scale: Float) -> Int32 {
    guard let editor, let viewportFont, let boldFont else { return 1 }
    let captured = DrawList.captureEmbedded(editor: editor, width: width, height: height, scale: scale,
                                            font: viewportFont, view: demoView(bold: boldFont))
    captured.commands.withUnsafeBytes { commands in
        captured.glyphs.withUnsafeBytes { glyphs in
            lava_frame_submit(commands.baseAddress, UInt32(captured.commands.count / 32),
                              glyphs.baseAddress, UInt32(captured.glyphs.count / 16),
                              nil, 0, nil, 0, nil, 0)
        }
    }
    return 0
}
