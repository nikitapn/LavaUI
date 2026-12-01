// lava-ui-guest-host <Demo.wasm>: what the editor will do for a LavaUI
// guest. Its font calls are answered by the editor's own faces
// (`GuestFonts`, the main package's LavaGuestHost), so the guest measures
// and shapes exactly as native LavaUI does. Then three checks:
//
// 1. the editor's validator accepts the frame, with the guest's registered
//    faces as its font map;
// 2. the same view laid out natively (DemoView.swift, compiled into both)
//    gives the same frame, command for command and glyph for glyph;
// 3. replayed, each glyph's face is the editor's face for the guest's id.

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

var started = Date()
let wasm = Array(try Data(contentsOf: URL(fileURLWithPath: CommandLine.arguments[1])))
// The viewport face the editor would offer: the demo's text face. The
// guest asks for it (`HostFonts.viewport()`) rather than choosing its own.
let viewportFace = GuestFonts.Face(path: LavaResources.root + "/fonts/" + DemoFonts.regular,
                                   size26_6: UInt32(DemoFonts.size * 64))
let view = try ViewGuest(wasm: wasm, fonts: GuestFonts(viewport: viewportFace))
let fonts = view.fonts
print(String(format: "host: instantiated in %.0f ms", Date().timeIntervalSince(started) * 1000))
started = Date()
try view.run()
print(String(format: "host: lava_start in %.0f ms", Date().timeIntervalSince(started) * 1000))
started = Date()
guard let guest = try view.render(width: 320, height: 160, scale: 1) else { fail("no frame") }
print(String(format: "host: lava_frame in %.0f ms: %d commands, %d glyphs", Date().timeIntervalSince(started) * 1000,
             guest.commands.count / 32, guest.glyphs.count / 16))
started = Date()
_ = try view.render(width: 320, height: 160, scale: 1)
print(String(format: "host: again in %.0f ms", Date().timeIntervalSince(started) * 1000))

// MARK: - Checks

let map = fonts.fontMap

// 1. The editor's validator, with the guest's faces as its font map.
guard let frame = EmbeddedDrawFrame(commands: guest.commands, glyphs: guest.glyphs, imageIDs: [],
                                    fontIDs: Set(map.keys)) else { fail("the validator refuses the frame") }
print("host: 1. the validator accepts it, fonts \(map.keys.sorted())")

// 2. The same view, natively.
guard let editor = Editor.openClient(width: 320, height: 160) else { fail("no headless editor") }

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
let numbering = NumberingResources()
editor.resources = numbering
let fontsDirectory = LavaResources.root + "/fonts/"
guard let regular = UIFont(path: fontsDirectory + DemoFonts.regular, pixelSize: DemoFonts.size),
      let bold = UIFont(path: fontsDirectory + DemoFonts.semiBold, pixelSize: DemoFonts.size),
      regular.registerWithEngine(editor), bold.registerWithEngine(editor) else { fail("native faces") }
// The chain the guest was offered, by the host's own paths.
regular.useFallbacks(fonts.fallbacks.map { FontFallback(path: $0, pixelSize: DemoFonts.size) }, into: editor)
let native = DrawList.captureEmbedded(editor: editor, width: 320, height: 160, scale: 1, font: regular,
                                      view: demoView(bold: bold))

func decode<T>(_ data: [UInt8], as: T.Type) -> [T] {
    data.withUnsafeBytes { buffer in
        stride(from: 0, to: buffer.count, by: MemoryLayout<T>.stride).map {
            buffer.loadUnaligned(fromByteOffset: $0, as: T.self)
        }
    }
}

guard guest.commands == native.commands else {
    fail("commands differ: \(guest.commands.count / 32) in the guest, \(native.commands.count / 32) natively")
}
let guestGlyphs = decode(guest.glyphs, as: canvas.GlyphInstance.self)
let nativeGlyphs = decode(native.glyphs, as: canvas.GlyphInstance.self)
guard guestGlyphs.count == nativeGlyphs.count else {
    fail("\(guestGlyphs.count) glyphs in the guest, \(nativeGlyphs.count) natively")
}
// The faces' ids are each side's own: the guest's from the font map, the
// native ones the engine's. They must correspond one to one.
var faces: [UInt32: UInt32] = [:]
for (index, (g, n)) in zip(guestGlyphs, nativeGlyphs).enumerated() {
    guard g.glyphId == n.glyphId, g.x == n.x, g.y == n.y else {
        fail("glyph \(index): \(g.glyphId) at \(g.x),\(g.y) in the guest, \(n.glyphId) at \(n.x),\(n.y) natively")
    }
    if let seen = faces[g.fontId], seen != n.fontId { fail("glyph \(index): guest font \(g.fontId) is two faces") }
    faces[g.fontId] = n.fontId
}
// Slot 0 is the viewport's face; every other guest id must be the same file
// natively.
guard faces[0] == regular.engineId else { fail("slot 0 is engine font \(String(describing: faces[0]))") }
for (guestID, engineID) in faces where guestID != 0 {
    guard let guestFace = map[guestID], numbering.paths[engineID] == guestFace.path else {
        fail("guest font \(guestID) (\(map[guestID]?.path ?? "none")) is natively \(numbering.paths[engineID] ?? "none")")
    }
}
let names = faces.keys.sorted().map { id in
    "\(id) \(URL(fileURLWithPath: id == 0 ? regular.path : map[id]!.path).lastPathComponent) ↔ \(faces[id]!)"
}
print("host: 2. identical to the native layout: \(nativeGlyphs.count) glyphs, "
      + "\(native.commands.count / 32) commands; fonts \(names.joined(separator: ", "))")

// 3. Replayed, the guest's ids become the editor's faces.
let replayed = DrawList.captureEmbedded(editor: editor, scale: 1) {
    $0.drawEmbedded(frame, in: CanvasFrame(x: 0, y: 0, w: 320, h: 160), font: regular, fonts: map, images: [:])
}
let replayedFaces = Set(decode(replayed.glyphs, as: canvas.GlyphInstance.self).map(\.fontId))
let expected = Set(faces.map { $0.key == 0 ? regular.engineId : map[$0.key]!.engineId })
guard replayedFaces == expected, !replayedFaces.contains(0) else {
    fail("replayed faces \(replayedFaces.sorted()), expected \(expected.sorted())")
}
print("host: 3. replayed with the editor's faces \(replayedFaces.sorted())")
