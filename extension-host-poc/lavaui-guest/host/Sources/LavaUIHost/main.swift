// lava-ui-guest-host <Demo.wasm>: what the editor will do for a LavaUI
// guest, with stand-in fonts. The fonts are not real — every character is
// `advance` wide and its glyph id is its Unicode scalar — which is what makes
// the frame the guest submits readable here: each text command's glyphs
// spell out what was laid out, and where.

import Foundation
import WasmKit
import WasmKitWASI

guard CommandLine.arguments.count == 2 else {
    FileHandle.standardError.write(Data("usage: lava-ui-guest-host <Demo.wasm>\n".utf8))
    exit(2)
}

struct StandInFace {
    let size: Float
    var tracking: Float = 0
    var advance: Float { size * 0.56 + tracking }
    var lineHeight: Float { (size * 1.25).rounded() }
    var ascent: Float { (size * 0.95).rounded() }
    var descent: Float { lineHeight - ascent }
}

var faces: [StandInFace] = []
var started = Date()
nonisolated(unsafe) var memory: Memory?

func bytes(_ address: UInt32, _ count: UInt32) -> [UInt8] {
    guard count > 0, let memory else { return [] }
    return (try? memory.withUnsafeMutableBufferPointer(offset: UInt(address), count: Int(count)) { Array($0) }) ?? []
}

func store(_ address: UInt32, _ words: [UInt32]) {
    guard let memory else { return }
    _ = try? memory.withUnsafeMutableBufferPointer(offset: UInt(address), count: words.count * 4) { buffer in
        for (index, word) in words.enumerated() {
            for byte in 0..<4 { buffer[index * 4 + byte] = UInt8(truncatingIfNeeded: word >> (8 * UInt32(byte))) }
        }
    }
}

func i32(_ value: Value) -> UInt32 { if case .i32(let raw) = value { return raw }; return 0 }
func f32(_ value: Value) -> Float { if case .f32(let raw) = value { return Float(bitPattern: raw) }; return 0 }

/// Greedy wrapping at spaces: where each line ends, in bytes.
func wrap(_ text: [UInt8], face: StandInFace, width: Float) -> [UInt32] {
    let string = String(decoding: text, as: UTF8.self)
    var ends: [UInt32] = []
    var line = 0, lineStart = 0, offset = 0, lastBreak: Int?
    for scalar in string.unicodeScalars {
        let length = String(scalar).utf8.count
        if scalar == " " { lastBreak = offset + length }
        line += 1
        offset += length
        if Float(line) * face.advance > width, let breakAt = lastBreak, breakAt > lineStart {
            ends.append(UInt32(breakAt))
            line = String(decoding: text[breakAt..<offset], as: UTF8.self).unicodeScalars.count
            lineStart = breakAt
            lastBreak = nil
        }
    }
    ends.append(UInt32(text.count))
    return ends
}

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
    let path = String(decoding: bytes(i32(args[0]), i32(args[1])), as: UTF8.self)
    faces.append(StandInFace(size: Float(i32(args[2])) / 64))
    print("host: font_load \(path) at \(Float(i32(args[2])) / 64) px → face \(faces.count - 1)")
    return [.i32(UInt32(faces.count - 1))]
}
define("font_set_features", [.i32, .i32, .i32], [.i32]) { _ in [.i32(0)] }
define("font_set_tracking", [.i32, .f32], []) { args in
    let face = Int(i32(args[0]))
    if faces.indices.contains(face) { faces[face].tracking = f32(args[1]) }
    return []
}
define("font_measure", [.i32, .i32, .i32, .f32, .i32, .i32], []) { args in
    let face = faces[Int(i32(args[0]))]
    let text = bytes(i32(args[1]), i32(args[2]))
    let width = f32(args[3]), mode = Int32(bitPattern: i32(args[4]))
    var lines: [[UInt8]] = [text]
    if mode != 0, width > 0 {
        var start = 0
        lines = wrap(text, face: face, width: width).map { end in
            defer { start = Int(end) }
            return Array(text[start..<Int(end)])
        }
    }
    let widest = lines.map { Float(String(decoding: $0, as: UTF8.self).unicodeScalars.count) * face.advance }.max() ?? 0
    store(i32(args[5]), [widest, Float(max(lines.count, 1)) * face.lineHeight, face.ascent, face.descent]
        .map(\.bitPattern))
    return []
}
define("font_shape", [.i32, .i32, .i32, .i32, .i32], [.i32]) { args in
    let face = faces[Int(i32(args[0]))]
    let text = String(decoding: bytes(i32(args[1]), i32(args[2])), as: UTF8.self)
    var words: [UInt32] = []
    var pen: Float = 0, cluster = 0
    for scalar in text.unicodeScalars {
        words += [scalar.value, UInt32(cluster), pen.bitPattern, Float(0).bitPattern, face.advance.bitPattern]
        pen += face.advance
        cluster += String(scalar).utf8.count
    }
    let count = words.count / 5
    if count <= Int(Int32(bitPattern: i32(args[4]))) { store(i32(args[3]), words) }
    return [.i32(UInt32(count))]
}
define("font_wrap", [.i32, .i32, .i32, .f32, .i32, .i32], [.i32]) { args in
    let ends = wrap(bytes(i32(args[1]), i32(args[2])), face: faces[Int(i32(args[0]))], width: f32(args[3]))
    if ends.count <= Int(Int32(bitPattern: i32(args[5]))) { store(i32(args[4]), ends) }
    return [.i32(UInt32(ends.count))]
}
define("resource_register_font", [.i32, .i32, .i32, .i32, .i32], [.i32]) { _ in [.i32(1)] }
define("resource_register_image", [.i32, .i32, .i32, .i32, .i32], [.i32]) { _ in [.i32(0)] }
define("resource_release_image", [.i32, .i32], []) { _ in [] }
define("frame_submit", Array(repeating: .i32, count: 10), []) { args in
    let commands = bytes(i32(args[0]), i32(args[1]) * 32)
    let glyphs = bytes(i32(args[2]), i32(args[3]) * 16)
    func word(_ data: [UInt8], _ offset: Int) -> UInt32 {
        (0..<4).reduce(0) { $0 | UInt32(data[offset + $1]) << (8 * UInt32($1)) }
    }
    func float(_ data: [UInt8], _ offset: Int) -> Float { Float(bitPattern: word(data, offset)) }
    print("host: frame of \(args[1]) commands and \(args[3]) glyphs")
    let kinds = [0: "rect", 1: "roundedRect", 2: "text", 5: "pushClip", 6: "popClip"]
    for index in 0..<Int(i32(args[1])) {
        let at = index * 32
        let kind = Int(word(commands, at))
        let (x, y, w, h) = (float(commands, at + 4), float(commands, at + 8), float(commands, at + 12),
                            float(commands, at + 16))
        var line = String(format: "  %-11@ x %6.1f y %6.1f w %6.1f h %6.1f", kinds[kind] ?? "kind \(kind)", x, y, w, h)
        if kind == 2 {
            let first = Int(word(commands, at + 24)), count = Int(w)
            let text = (first..<(first + count)).compactMap { Unicode.Scalar(word(glyphs, $0 * 16)) }
            line = String(format: "  %-11@ at %6.1f, %6.1f  ", "text", float(glyphs, first * 16 + 8),
                          float(glyphs, first * 16 + 12)) + "\"" + String(String.UnicodeScalarView(text)) + "\""
        } else {
            line += String(format: " color %08x", word(commands, at + 20))
        }
        print(line)
    }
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
