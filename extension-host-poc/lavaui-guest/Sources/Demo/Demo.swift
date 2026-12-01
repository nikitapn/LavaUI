import CLavaUIHost
import CxxCanvas
import LavaUI

/// A guest-side LavaUI view, laid out with Yoga and recorded into a draw
/// list inside the WASI guest — ADR 002's first experiment, up to the frame
/// the editor would replay.
@_cdecl("lava_start")
func start() -> Int32 {
    let editor = Editor()
    guard let path = BundledFont.path("Figtree-Regular"), let font = UIFont(path: path, pixelSize: 14) else {
        print("demo: the host would not load the face")
        return 1
    }
    // Not registered: the embedded-frame format takes one face, slot 0 — the
    // viewport's — as a native extension's frame does (ADR 002).

    let ink = Color(r: 0.14, g: 0.18, b: 0.20)
    let results: [(String, Bool)] = [("testParsesEmpty", true), ("testParsesNested", true), ("testRejectsTrailing", false)]
    let view = VStack(spacing: 6) {
        HStack(spacing: 8) {
            Text("ParserTests", color: ink, lineLimit: 1)
            Spacer()
            Text("\(results.filter(\.1).count) of \(results.count) passed", color: ink, lineLimit: 1)
        }
        ForEach(results.indices, id: \.self) { index in
            Text((results[index].1 ? "✓ " : "✗ ") + results[index].0,
                 color: results[index].1 ? ink : Color(r: 0.7, g: 0.1, b: 0.1), lineLimit: 1)
                .padding(.leading, 12)
        }
    }
    .padding(12)
    .background(Color(r: 0.97, g: 0.97, b: 0.95))

    let captured = DrawList.captureEmbedded(editor: editor, width: 320, height: 120, scale: 1, font: font, view: view)
    // The editor's own check on a frame from an extension.
    let valid = EmbeddedDrawFrame(commands: captured.commands, glyphs: captured.glyphs, imageIDs: []) != nil
    print("demo: \(captured.commands.count / 32) commands, \(captured.glyphs.count / 16) glyphs, "
          + "the editor's validator \(valid ? "accepts" : "REFUSES") the frame")
    captured.commands.withUnsafeBytes { commands in
        captured.glyphs.withUnsafeBytes { glyphs in
            lava_frame_submit(commands.baseAddress, UInt32(captured.commands.count / 32),
                              glyphs.baseAddress, UInt32(captured.glyphs.count / 16),
                              nil, 0, nil, 0, nil, 0)
        }
    }
    return valid ? 0 : 2
}
