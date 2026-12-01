import LavaUIGuest

// A guest-side LavaUI view (ADR 002, ADR 004): kept between frames in an
// `EmbeddedWindow`, laid out and recorded inside the WASI guest with the
// editor's fonts, and answering the editor's input.

@_cdecl("lava_start")
func start() -> Int32 {
    let editor = Editor()
    let fonts = LavaResources.fontsDirectory
    // The editor's face for the view, at its size; the title is SemiBold.
    guard let font = HostFonts.viewport() ?? UIFont(path: fonts + "/" + DemoFonts.regular, pixelSize: DemoFonts.size),
          let bold = UIFont(path: fonts + "/" + DemoFonts.semiBold, pixelSize: font.pixelSize) else {
        print("demo: the host would not load the faces")
        return 1
    }
    // The editor's fallback chain, as an app attaches its own: Figtree has
    // no ✓ or ✗. Any face but slot 0 is registered, and its glyphs carry
    // the id the editor gave it.
    font.useFallbacks(HostFonts.fallbacks(pixelSize: font.pixelSize), into: editor)
    guard bold.registerWithEngine(editor) else {
        print("demo: the host would not register the bold face")
        return 1
    }
    // Built again whenever the document changes: `HostDocument.current` is
    // read here, in the root, and the view's own state is kept.
    GuestApp.start(editor: editor, font: font) { DemoView(bold: bold, log: HostDocument.current.text) }
    return 0
}

@_cdecl("lava_frame")
func frame(width: Float, height: Float, scale: Float) -> Int32 {
    GuestApp.frame(width: width, height: height, scale: scale)
}

@_cdecl("lava_input")
func input(kind: Int32, x: Float, y: Float, dx: Float, dy: Float, code: Int32, mods: Int32, flags: Int32) -> Int32 {
    GuestApp.input(kind: kind, x: x, y: y, dx: dx, dy: dy, code: code, mods: mods, flags: flags)
}
