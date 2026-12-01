import LavaUI

// The demo's view, compiled twice: into the guest (Demo.swift), and natively
// into the host, which runs the same view in a native `EmbeddedWindow` and
// checks the guest's frames against it, input and all.

enum DemoFonts {
    static let size: Float = 14
    static let regular = "Figtree-Regular.ttf"
    static let semiBold = "Figtree-SemiBold.ttf"
}

struct DemoView: View {
    let bold: UIFont

    /// The editor's theme (`GuestApp.adoptEditorTheme`), so the view looks
    /// like the editor around it. Failure keeps a red of its own, mixed
    /// towards the text so it reads on light and dark alike.
    private var ink: Color { Theme.current.textPrimary }
    private var failed: Color {
        let text = Theme.current.textPrimary
        return Color(r: 0.85 * 0.8 + text.r * 0.2, g: 0.2 * 0.8 + text.g * 0.2, b: 0.2 * 0.8 + text.b * 0.2)
    }
    private static let results: [(name: String, passed: Bool, detail: String)] = [
        ("testParsesEmpty", true, "0.002 s"),
        ("testParsesNested", true, "0.004 s"),
        ("testRejectsTrailing", false, "XCTAssertThrowsError failed: no error thrown for \"[1,]\""),
    ]

    @State private var expanded: Set<Int> = []
    @State private var filter = ""
    @State private var runs = 1

    var body: some View {
        let shown = Self.results.indices.filter { filter.isEmpty || Self.results[$0].name.lowercased().contains(filter.lowercased()) }
        return VStack(spacing: 6) {
            HStack(spacing: 8) {
                Text("ParserTests", color: ink, lineLimit: 1).font(bold)
                Spacer()
                Text("Run \(runs)", color: ink, lineLimit: 1, onClick: { runs += 1 }).font(bold)
                Text("\(Self.results.filter(\.passed).count) of \(Self.results.count) passed", color: ink,
                     lineLimit: 1).font(bold)
            }
            TextField(text: $filter, placeholder: "Filter tests")
            ForEach(shown, id: \.self) { index in
                let result = Self.results[index]
                VStack(spacing: 2) {
                    Text((result.passed ? "✓ " : "✗ ") + result.name, color: result.passed ? ink : failed,
                         lineLimit: 1, onClick: {
                             if expanded.contains(index) { expanded.remove(index) } else { expanded.insert(index) }
                         })
                    if expanded.contains(index) {
                        Text(result.detail, color: Theme.current.textSecondary).padding(.leading, 18)
                    }
                }
                .padding(.leading, 12)
            }
            Text("A sentence long enough to wrap onto a second line in this box,   with spaces.", color: ink)
        }
        .padding(12)
        .background(Theme.current.background)
    }
}
