import LavaUI

// The demo's view, compiled twice: into the guest (Demo.swift), and natively
// into the host, which runs the same view in a native `EmbeddedWindow` and
// checks the guest's frames against it, input and all.

enum DemoFonts {
    static let size: Float = 14
    static let regular = "Figtree-Regular.ttf"
    static let semiBold = "Figtree-SemiBold.ttf"
}

/// A test run, as the `.testlog` the view previews says it:
///
/// ```text
/// Suite ParserTests
/// testParsesEmpty: passed 0.002 s
/// testRejectsTrailing: failed no error thrown for "[1,]"
/// ```
///
/// Lines it cannot read are skipped, so a half-typed line costs only itself.
struct TestLog: Equatable {
    struct Result: Equatable {
        var name: String
        var passed: Bool
        var detail: String
    }

    var suite = "Tests"
    var results: [Result] = []

    init(_ text: String) {
        for raw in text.split(separator: "\n", omittingEmptySubsequences: true) {
            let line = raw.drop { $0 == " " || $0 == "\t" }
            if line.hasPrefix("Suite ") {
                suite = String(line.dropFirst(6))
                continue
            }
            guard let colon = line.firstIndex(of: ":") else { continue }
            let name = String(line[..<colon])
            let rest = line[line.index(after: colon)...].drop { $0 == " " }
            let passed: Bool
            if rest.hasPrefix("passed") { passed = true } else if rest.hasPrefix("failed") { passed = false } else { continue }
            let detail = String(rest.dropFirst(6).drop { $0 == " " })
            guard !name.isEmpty else { continue }
            results.append(Result(name: name, passed: passed, detail: detail))
        }
    }
}

struct DemoView: View {
    let bold: UIFont
    /// The document's text: the `.testlog` this view previews.
    let log: String

    /// The editor's theme (`GuestApp.adoptEditorTheme`), so the view looks
    /// like the editor around it. Failure keeps a red of its own, mixed
    /// towards the text so it reads on light and dark alike.
    private var ink: Color { Theme.current.textPrimary }
    private var failed: Color {
        let text = Theme.current.textPrimary
        return Color(r: 0.85 * 0.8 + text.r * 0.2, g: 0.2 * 0.8 + text.g * 0.2, b: 0.2 * 0.8 + text.b * 0.2)
    }
    /// Keyed by name, so an edit above a row does not open another one.
    @State private var expanded: Set<String> = []
    @State private var filter = ""
    @State private var runs = 1

    var body: some View {
        let run = TestLog(log)
        let results = run.results
        let shown = results.filter { filter.isEmpty || $0.name.lowercased().contains(filter.lowercased()) }
        return VStack(spacing: 6) {
            HStack(spacing: 8) {
                Text(run.suite, color: ink, lineLimit: 1).font(bold)
                Spacer()
                Text("Run \(runs)", color: ink, lineLimit: 1, onClick: { runs += 1 }).font(bold)
                Text("\(results.filter(\.passed).count) of \(results.count) passed", color: ink,
                     lineLimit: 1).font(bold)
            }
            TextField(text: $filter, placeholder: "Filter tests")
            ForEach(shown, id: \.name) { result in
                VStack(spacing: 2) {
                    Text((result.passed ? "✓ " : "✗ ") + result.name, color: result.passed ? ink : failed,
                         lineLimit: 1, onClick: {
                             if expanded.contains(result.name) { expanded.remove(result.name) } else { expanded.insert(result.name) }
                         })
                    if expanded.contains(result.name), !result.detail.isEmpty {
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
