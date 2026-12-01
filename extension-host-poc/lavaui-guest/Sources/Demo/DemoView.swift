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

    private static let ink = Color(r: 0.14, g: 0.18, b: 0.20)
    private static let failed = Color(r: 0.7, g: 0.1, b: 0.1)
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
                Text("ParserTests", color: Self.ink, lineLimit: 1).font(bold)
                Spacer()
                Text("Run \(runs)", color: Self.ink, lineLimit: 1, onClick: { runs += 1 }).font(bold)
                Text("\(Self.results.filter(\.passed).count) of \(Self.results.count) passed", color: Self.ink,
                     lineLimit: 1).font(bold)
            }
            TextField(text: $filter, placeholder: "Filter tests")
            ForEach(shown, id: \.self) { index in
                let result = Self.results[index]
                VStack(spacing: 2) {
                    Text((result.passed ? "✓ " : "✗ ") + result.name, color: result.passed ? Self.ink : Self.failed,
                         lineLimit: 1, onClick: {
                             if expanded.contains(index) { expanded.remove(index) } else { expanded.insert(index) }
                         })
                    if expanded.contains(index) {
                        Text(result.detail, color: Self.ink).padding(.leading, 18)
                    }
                }
                .padding(.leading, 12)
            }
            Text("A sentence long enough to wrap onto a second line in this box,   with spaces.", color: Self.ink)
        }
        .padding(12)
        .background(Color(r: 0.97, g: 0.97, b: 0.95))
    }
}
