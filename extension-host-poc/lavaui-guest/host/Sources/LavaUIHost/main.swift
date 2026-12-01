// lava-ui-guest-host <Demo.wasm>: what the editor does for a LavaUI view
// guest, and a check that the guest behaves exactly as native LavaUI.
//
// The guest runs in `ViewGuest` (LavaGuestRuntime) with the editor's fonts.
// The same view (DemoView.swift, compiled into both) runs natively in an
// `EmbeddedWindow`. A script of input — clicks, focus, typing, Backspace —
// goes to both, and after every step:
//
// 1. both agree whether the view wants a new frame;
// 2. the editor's validator accepts the guest's frame with its font map;
// 3. the frames are identical, command for command and glyph for glyph,
//    with each guest font id the same file as its native counterpart.
//
// Last, the guest's frame is replayed, and its glyphs draw with the
// editor's faces.

import CxxCanvas
import Foundation
import LavaGuestHost
import LavaGuestRuntime
import LavaUI

guard CommandLine.arguments.count == 2 else {
    FileHandle.standardError.write(Data("usage: lava-ui-guest-host <Demo.wasm>\n".utf8))
    exit(2)
}

func fail(_ message: String) -> Never {
    print("host: FAIL — \(message)")
    exit(1)
}

func milliseconds(since start: Date) -> String { String(format: "%.1f ms", Date().timeIntervalSince(start) * 1000) }

let width: Float = 360, height: Float = 240

// MARK: - The guest

var started = Date()
let wasm = Array(try Data(contentsOf: URL(fileURLWithPath: CommandLine.arguments[1])))
// The viewport face the editor would offer: the demo's text face. The
// guest asks for it (`HostFonts.viewport()`) rather than choosing its own.
let viewportFace = GuestFonts.Face(path: LavaResources.root + "/fonts/" + DemoFonts.regular,
                                   size26_6: UInt32(DemoFonts.size * 64))
// Both sides in the editor's windowed theme; it changes to Dark below.
Theme.current = .paper
let guest = try ViewGuest(wasm: wasm, fonts: GuestFonts(viewport: viewportFace), theme: .paper)
// The document the view previews; edited below.
var log = """
    Suite ParserTests
    testParsesEmpty: passed 0.002 s
    testParsesNested: passed 0.004 s
    testRejectsTrailing: failed XCTAssertThrowsError failed: no error thrown for "[1,]"
    """
guard guest.setDocument(path: "/work/run.testlog", text: log) else { fail("the document was refused") }
print("host: instantiated in \(milliseconds(since: started))")
started = Date()
try guest.run()
print("host: lava_start in \(milliseconds(since: started)), input \(guest.takesInput ? "taken" : "NOT TAKEN")")

// MARK: - The same view, natively

/// What a compositor does for a client's faces: a distinct id each. A
/// headless client's engine has no atlas and answers 0 for everything, which
/// would make every face here look like the viewport's.
final class NumberingResources: GPUResourceHost, @unchecked Sendable {
    private var faces: [String: UInt32] = [:]
    /// Which file each id is, for checking a guest's ids against.
    private(set) var paths: [UInt32: String] = [:]
    func registerFont(path: String, pixelSize26_6: UInt32, faceIndex: UInt32, rasterFlags: UInt32) -> UInt32? {
        let key = "\(path)#\(faceIndex)@\(pixelSize26_6)/\(rasterFlags)"
        if let id = faces[key] { return id }
        let id = UInt32(100 + faces.count)
        faces[key] = id
        paths[id] = path
        return id
    }
    func registerImage(path: String, maxPixelSize: UInt32, turn: ImageTurn) -> UIImage? { nil }
    func registerImageAsync(path: String, maxPixelSize: UInt32, turn: ImageTurn,
                            completion: @escaping @Sendable (UIImage?) -> Void) { completion(nil) }
    func registerImage(data: [UInt8], maxPixelSize: UInt32) -> UIImage? { nil }
    func uploadPixels(_ pixels: UnsafeRawBufferPointer, width: UInt32, height: UInt32, stride: UInt32,
                      format: PixelFormat) -> UIImage? { nil }
    func releaseImage(key: String) {}
}

guard let editor = Editor.openClient(width: width, height: height) else { fail("no headless editor") }
let numbering = NumberingResources()
editor.resources = numbering
let fontsDirectory = LavaResources.root + "/fonts/"
guard let regular = UIFont(path: fontsDirectory + DemoFonts.regular, pixelSize: DemoFonts.size),
      let bold = UIFont(path: fontsDirectory + DemoFonts.semiBold, pixelSize: DemoFonts.size),
      regular.registerWithEngine(editor), bold.registerWithEngine(editor) else { fail("native faces") }
// The chain the guest was offered, by the host's own paths.
regular.useFallbacks(guest.fonts.fallbacks.map { FontFallback(path: $0, pixelSize: DemoFonts.size) }, into: editor)
let native = EmbeddedWindow(editor: editor, font: regular) { DemoView(bold: bold, log: log) }

// MARK: - Comparing

func decode<T>(_ data: [UInt8], as: T.Type) -> [T] {
    data.withUnsafeBytes { buffer in
        stride(from: 0, to: buffer.count, by: MemoryLayout<T>.stride).map {
            buffer.loadUnaligned(fromByteOffset: $0, as: T.self)
        }
    }
}

var lastGuestFrame: ViewGuest.Frame?
var lastNative: (commands: [UInt8], glyphs: [UInt8]) = ([], [])

/// Renders both and checks they agree; returns the guest's frame time.
@discardableResult
func compare(_ step: String) throws -> String {
    let start = Date()
    guard let frame = try guest.render(width: width, height: height, scale: 1) else { fail("\(step): no frame") }
    let took = milliseconds(since: start)
    let nativeFrame = native.frame(width: width, height: height, scale: 1)
    let map = guest.fonts.fontMap
    guard EmbeddedDrawFrame(commands: frame.commands, glyphs: frame.glyphs, imageIDs: [], fontIDs: Set(map.keys)) != nil
    else {
        for c in decode(frame.commands, as: canvas.DrawCommand.self) {
            print("  kind \(c.kind) x \(c.x) y \(c.y) w \(c.w) h \(c.h) aux \(c.aux) param \(c.param)")
        }
        fail("\(step): the validator refuses the frame")
    }
    guard frame.commands == nativeFrame.commands else {
        fail("\(step): commands differ: \(frame.commands.count / 32) in the guest, \(nativeFrame.commands.count / 32) natively")
    }
    let guestGlyphs = decode(frame.glyphs, as: canvas.GlyphInstance.self)
    let nativeGlyphs = decode(nativeFrame.glyphs, as: canvas.GlyphInstance.self)
    guard guestGlyphs.count == nativeGlyphs.count else {
        fail("\(step): \(guestGlyphs.count) glyphs in the guest, \(nativeGlyphs.count) natively")
    }
    var faces: [UInt32: UInt32] = [:]
    for (index, (g, n)) in zip(guestGlyphs, nativeGlyphs).enumerated() {
        guard g.glyphId == n.glyphId, g.x == n.x, g.y == n.y else {
            fail("\(step): glyph \(index): \(g.glyphId) at \(g.x),\(g.y) in the guest, \(n.glyphId) at \(n.x),\(n.y) natively")
        }
        if let seen = faces[g.fontId], seen != n.fontId { fail("\(step): guest font \(g.fontId) is two faces") }
        faces[g.fontId] = n.fontId
    }
    for (guestID, engineID) in faces {
        let path = guestID == 0 ? regular.path : map[guestID]?.path
        guard path != nil, numbering.paths[engineID] == path else {
            fail("\(step): guest font \(guestID) is natively \(numbering.paths[engineID] ?? "none")")
        }
    }
    lastGuestFrame = frame
    lastNative = nativeFrame
    print("host: \(step): identical — \(nativeFrame.commands.count / 32) commands, \(nativeGlyphs.count) glyphs; "
          + "guest frame in \(took)")
    return took
}

/// Sends `event` to both; they must agree whether a frame is due.
func send(_ event: EmbeddedInput, _ step: String) throws {
    let guestWants = try guest.input(event)
    native.handle(event)
    guard guestWants == native.needsFrame else {
        fail("\(step): the guest \(guestWants ? "wants" : "does not want") a frame, native \(native.needsFrame ? "does" : "does not")")
    }
}

/// Where the text run of `glyphCount` glyphs starts, in the last native
/// frame: a point on its first glyph, for clicking.
func target(glyphs glyphCount: Int, _ what: String) -> (x: Float, y: Float) {
    let commands = decode(lastNative.commands, as: canvas.DrawCommand.self)
    let glyphs = decode(lastNative.glyphs, as: canvas.GlyphInstance.self)
    guard let text = commands.first(where: { $0.kind == DrawKind.text.rawValue && Int($0.w) == glyphCount }) else {
        fail("no text of \(glyphCount) glyphs (\(what)) on screen")
    }
    let first = glyphs[Int(text.param)]
    return (first.x + 3, first.y - 4)
}

func click(_ point: (x: Float, y: Float), _ step: String) throws {
    try send(.move(x: point.x, y: point.y), step)
    try send(.press(x: point.x, y: point.y, button: 0, mods: 0), step)
    try send(.release(x: point.x, y: point.y, button: 0), step)
}

// MARK: - The script

try compare("first frame")
let plain = lastNative.commands.count / 32
let run = target(glyphs: 5, "Run 1")
try send(.move(x: run.x, y: run.y), "hover Run")
guard native.needsFrame else { fail("hovering Run asks for no frame") }
try compare("hovering Run")
guard lastNative.commands.count / 32 == plain + 1 else { fail("hovering Run drew no tint") }
try send(.leave, "leave")
try compare("the pointer gone")
guard lastNative.commands.count / 32 == plain else { fail("the tint stayed after the pointer left") }
try click(run, "click Run")
try compare("Run 2")
try click(target(glyphs: 21, "✗ testRejectsTrailing"), "click the failing row")
try compare("the failing row expanded")
try send(.focus(true), "focus")
try click(target(glyphs: 12, "Filter tests"), "click the filter")
try compare("the filter focused")
for character in "nest" { try send(.text(character), "type") }
let typed = try compare("typed \"nest\"")
for _ in 0..<4 { try send(.key(code: KeyCode.backspace, mods: 0, isPress: true, isRepeat: false), "Backspace") }
try compare("erased")
try send(.focus(false), "blur")
try send(.text("x"), "type while blurred")
try compare("typing while blurred went nowhere")

// The document is edited under a running view: the failure is fixed and a
// test added. Both rebuild from the new text and keep their state.
try send(.focus(true), "focus")
try click(target(glyphs: 12, "Filter tests"), "click the filter")
for character in "pars" { try send(.text(character), "type") }
try compare("filtered to \"pars\"")
log = """
    Suite ParserTests
    testParsesEmpty: passed 0.002 s
    testParsesNested: passed 0.004 s
    testParsesArrays: passed 0.003 s
    testRejectsTrailing: passed 0.001 s
    """
guard guest.setDocument(path: "/work/run.testlog", text: log) else { fail("the edit was refused") }
ViewInvalidation.markGlobalsChanged()
try compare("the document edited, the filter kept")
guard decode(lastNative.commands, as: canvas.DrawCommand.self)
        .contains(where: { $0.kind == DrawKind.text.rawValue && Int($0.w) == 18 }) else {
    fail("the new test is not on screen")   // "✓ testParsesArrays"
}
for _ in 0..<4 { try send(.key(code: KeyCode.backspace, mods: 0, isPress: true, isRepeat: false), "Backspace") }
try send(.focus(false), "blur")
try compare("4 of 4 passed")
try compare("the same document again")

// The editor's theme changes under a running view: no restart.
Theme.current = .dark
guest.theme = .dark
try compare("the editor went dark")

// Input that changes nothing asks for nothing.
try send(.move(x: width - 4, y: height - 4), "a move over nothing")
guard !native.needsFrame else { fail("a move over nothing wants a frame") }
print("host: a move over nothing asks for no frame (a typed frame took \(typed))")

// MARK: - Replay

guard let frame = lastGuestFrame,
      let drawing = EmbeddedDrawFrame(commands: frame.commands, glyphs: frame.glyphs, imageIDs: [],
                                      fontIDs: Set(guest.fonts.fontMap.keys)) else { fail("no last frame") }
let map = guest.fonts.fontMap
let replayed = DrawList.captureEmbedded(editor: editor, scale: 1) {
    $0.drawEmbedded(drawing, in: CanvasFrame(x: 0, y: 0, w: width, h: height), font: regular, fonts: map, images: [:])
}
let replayedFaces = Set(decode(replayed.glyphs, as: canvas.GlyphInstance.self).map(\.fontId))
guard !replayedFaces.contains(0), replayedFaces.isSubset(of: Set(numbering.paths.keys)) else {
    fail("replayed faces \(replayedFaces.sorted())")
}
print("host: replayed with the editor's faces \(replayedFaces.sorted())")
