import LavaUI

// The demo's view, compiled twice: into the guest (Demo.swift), and natively
// into the host, which lays the same view out with the editor's LavaUI and
// checks the guest's frame against it.

/// The faces the demo draws with, at the paths a guest names them by
/// (`/lavaui/...`) or the host's own.
enum DemoFonts {
    static let size: Float = 14
    static let regular = "Figtree-Regular.ttf"
    static let semiBold = "Figtree-SemiBold.ttf"
}

func demoView(bold: UIFont) -> some View {
    let ink = Color(r: 0.14, g: 0.18, b: 0.20)
    let results: [(String, Bool)] = [
        ("testParsesEmpty", true), ("testParsesNested", true), ("testRejectsTrailing", false),
    ]
    return VStack(spacing: 6) {
        HStack(spacing: 8) {
            Text("ParserTests", color: ink, lineLimit: 1).font(bold)
            Spacer()
            Text("\(results.filter(\.1).count) of \(results.count) passed", color: ink, lineLimit: 1).font(bold)
        }
        ForEach(results.indices, id: \.self) { index in
            Text((results[index].1 ? "✓ " : "✗ ") + results[index].0,
                 color: results[index].1 ? ink : Color(r: 0.7, g: 0.1, b: 0.1), lineLimit: 1)
                .padding(.leading, 12)
        }
        Text("A sentence long enough to wrap onto a second line in this box,   with spaces.",
             color: ink)
    }
    .padding(12)
    .background(Color(r: 0.97, g: 0.97, b: 0.95))
}
