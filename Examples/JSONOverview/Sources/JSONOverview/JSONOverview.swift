import LavaUIGuest

@_cdecl("lava_start")
func start() -> Int32 {
    let editor = Editor()
    let fonts = LavaResources.fontsDirectory
    guard let font = HostFonts.viewport()
            ?? UIFont(path: fonts + "/Figtree-Regular.ttf", pixelSize: 14) else {
        return 1
    }
    font.useFallbacks(HostFonts.fallbacks(pixelSize: font.pixelSize), into: editor)
    let bold: UIFont
    if let loaded = UIFont(path: fonts + "/Figtree-SemiBold.ttf", pixelSize: font.pixelSize),
       loaded.registerWithEngine(editor) {
        bold = loaded
        bold.useFallbacks(HostFonts.fallbacks(pixelSize: bold.pixelSize), into: editor)
    } else {
        bold = font
    }
    GuestApp.start(editor: editor, font: font) {
        JSONOverviewView(bold: bold, document: HostDocument.current)
    }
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
