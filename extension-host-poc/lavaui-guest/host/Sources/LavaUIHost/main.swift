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
import LavaUI
import WasmKit
import WasmKitWASI

guard CommandLine.arguments.count == 2 else {
    FileHandle.standardError.write(Data("usage: lava-ui-guest-host <Demo.wasm>\n".utf8))
    exit(2)
}

let fonts = GuestFonts()
var started = Date()
nonisolated(unsafe) var memory: Memory?
var submitted: (commands: [UInt8], glyphs: [UInt8])?

/// Guest memory. WasmKit checks the range; out of it is the guest's bug,
/// answered as empty rather than trusted.
func bytes(_ address: UInt32, _ count: UInt32) -> [UInt8] {
    guard count > 0, let memory else { return [] }
    return (try? memory.withUnsafeMutableBufferPointer(offset: UInt(address), count: Int(count)) { Array($0) }) ?? []
}

func store(_ address: UInt32, _ data: [UInt8]) {
    guard !data.isEmpty, let memory else { return }
    _ = try? memory.withUnsafeMutableBufferPointer(offset: UInt(address), count: data.count) { buffer in
        for (index, byte) in data.enumerated() { buffer[index] = byte }
    }
}

func store(_ address: UInt32, words: [UInt32]) {
    store(address, words.flatMap { word in (0..<4).map { UInt8(truncatingIfNeeded: word >> (8 * $0)) } })
}

func i32(_ value: Value) -> UInt32 { if case .i32(let raw) = value { return raw }; return 0 }
func f32(_ value: Value) -> Float { if case .f32(let raw) = value { return Float(bitPattern: raw) }; return 0 }
func s32(_ value: Value) -> Int32 { Int32(bitPattern: i32(value)) }

let engine = Engine()
let store_ = Store(engine: engine)
var imports = Imports()
let wasi = try WASIBridgeToHost(args: ["demo"], environment: [:], preopens: [WASIBridgeToHost.Preopen]())
wasi.link(to: &imports, store: store_)

func define(_ name: String, _ parameters: [ValueType], _ results: [ValueType], _ body: @escaping ([Value]) -> [Value]) {
    imports.define(module: "lava_ui_v1", name: name,
                   Function(store: store_, type: FunctionType(parameters: parameters, results: results)) { _, args in
        body(args)
    })
}

define("font_load", [.i32, .i32, .i32, .i32, .i32], [.i32]) { args in
    let path = bytes(i32(args[0]), i32(args[1]))
    let handle = fonts.load(path: path, size26_6: i32(args[2]), faceIndex: i32(args[3]), raster: i32(args[4]))
    print("host: font_load \(String(decoding: path, as: UTF8.self)) at \(Float(i32(args[2])) / 64) px → \(handle)")
    return [.i32(UInt32(bitPattern: handle))]
}
define("font_set_features", [.i32, .i32, .i32], [.i32]) { args in
    [.i32(UInt32(bitPattern: fonts.setFeatures(s32(args[0]), bytes(i32(args[1]), i32(args[2])))))]
}
define("font_set_tracking", [.i32, .f32], []) { args in
    fonts.setTracking(s32(args[0]), f32(args[1]))
    return []
}
define("font_measure", [.i32, .i32, .i32, .f32, .i32, .i32], []) { args in
    let m = fonts.measure(s32(args[0]), bytes(i32(args[1]), i32(args[2])), availWidth: f32(args[3]), mode: s32(args[4]))
    store(i32(args[5]), words: m.map(\.bitPattern))
    return []
}
define("font_shape", [.i32, .i32, .i32, .i32, .i32], [.i32]) { args in
    let words = fonts.shape(s32(args[0]), bytes(i32(args[1]), i32(args[2])))
    let count = words.count / 5
    if count <= Int(s32(args[4])) { store(i32(args[3]), words: words) }
    return [.i32(UInt32(count))]
}
define("font_wrap", [.i32, .i32, .i32, .f32, .i32, .i32], [.i32]) { args in
    let lines = fonts.wrap(s32(args[0]), bytes(i32(args[1]), i32(args[2])), availWidth: f32(args[3]))
    let out: [UInt8] = lines.flatMap { $0 + [UInt8(0)] }
    if out.count <= Int(i32(args[5])) { store(i32(args[4]), out) }
    return [.i32(UInt32(out.count))]
}
define("font_fallbacks", [.i32, .i32], [.i32]) { args in
    let out: [UInt8] = fonts.fallbackPaths().flatMap { $0 + [UInt8(0)] }
    if out.count <= Int(i32(args[1])) { store(i32(args[0]), out) }
    return [.i32(UInt32(out.count))]
}
define("resource_register_font", [.i32, .i32, .i32, .i32, .i32], [.i32]) { args in
    [.i32(fonts.register(path: bytes(i32(args[0]), i32(args[1])), size26_6: i32(args[2]), faceIndex: i32(args[3]),
                         raster: i32(args[4])))]
}
define("resource_register_image", [.i32, .i32, .i32, .i32, .i32], [.i32]) { _ in [.i32(0)] }
define("resource_release_image", [.i32, .i32], []) { _ in [] }
define("frame_submit", Array(repeating: .i32, count: 10), []) { args in
    submitted = (bytes(i32(args[0]), i32(args[1]) * 32), bytes(i32(args[2]), i32(args[3]) * 16))
    print("host: frame of \(i32(args[1])) commands and \(i32(args[3])) glyphs")
    return []
}

let module = try parseWasm(bytes: Array(try Data(contentsOf: URL(fileURLWithPath: CommandLine.arguments[1]))))
let instance = try module.instantiate(store: store_, imports: imports)
memory = instance.exports[memory: "memory"]
try wasi.initialize(instance)
print(String(format: "host: instantiated in %.0f ms", Date().timeIntervalSince(started) * 1000))
started = Date()
let status = try instance.exports[function: "lava_start"]!()
print(String(format: "host: lava_start returned %@ in %.0f ms", "\(status)", Date().timeIntervalSince(started) * 1000))

// MARK: - Checks

func fail(_ message: String) -> Never {
    print("host: FAIL — \(message)")
    exit(1)
}

guard let guest = submitted else { fail("no frame") }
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
