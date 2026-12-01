import CLavaUIHost
import CxxCanvas
import LavaUI

/// A guest-side LavaUI view, laid out with Yoga and recorded into a draw
/// list inside the WASI guest — ADR 002's first experiment, up to the frame
/// the editor would replay. The faces are the editor's: every measurement
/// and every glyph comes from its FreeType and HarfBuzz.
@_cdecl("lava_start")
func start() -> Int32 {
    let editor = Editor()
    let fonts = LavaResources.fontsDirectory
    guard let font = UIFont(path: fonts + "/" + DemoFonts.regular, pixelSize: DemoFonts.size),
          let bold = UIFont(path: fonts + "/" + DemoFonts.semiBold, pixelSize: DemoFonts.size) else {
        print("demo: the host would not load the faces")
        return 1
    }
    // The editor's fallback chain, as an app attaches its own: Figtree has
    // no ✓ or ✗.
    font.useFallbacks(HostFonts.fallbacks(pixelSize: DemoFonts.size), into: editor)
    // The viewport's face is slot 0, as for a native extension. Any other
    // face is registered, and its glyphs carry the id the editor gave it.
    guard bold.registerWithEngine(editor) else {
        print("demo: the host would not register the bold face")
        return 1
    }

    let captured = DrawList.captureEmbedded(editor: editor, width: 320, height: 160, scale: 1, font: font,
                                            view: demoView(bold: bold))
    print("demo: \(captured.commands.count / 32) commands, \(captured.glyphs.count / 16) glyphs, "
          + "the bold face is font \(bold.engineId)")
    captured.commands.withUnsafeBytes { commands in
        captured.glyphs.withUnsafeBytes { glyphs in
            lava_frame_submit(commands.baseAddress, UInt32(captured.commands.count / 32),
                              glyphs.baseAddress, UInt32(captured.glyphs.count / 16),
                              nil, 0, nil, 0, nil, 0)
        }
    }
    return 0
}
