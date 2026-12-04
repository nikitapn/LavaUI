import LavaUIGuest
import SwiftTestProtocol

/// Shared store updated by `GuestChannel` callbacks and read by `RunnerView`.
///
/// Holds what the body would otherwise recompute on every pass — in an
/// interpreter, over 1,855 tests, that was most of a frame: the counts are
/// kept as updates arrive, and the filtered list is cached until the filter
/// or the list changes (a test's status does not change whether it matches).
final class RunnerStore {
    nonisolated(unsafe) static let shared = RunnerStore()

    var connected = false
    private(set) var status = RunnerStatus()
    private(set) var tests: [TestEntry] = []
    private(set) var generation = -1
    private(set) var passed = 0
    private(set) var failed = 0

    private var cached: (filter: String, generation: Int, shown: ShownTests)?

    func installChannelHandlers() {
        let decoder = BinaryDecoder()
        GuestChannel.onReset {
            self.connected = true
            ViewInvalidation.markGlobalsChanged()
        }
        GuestChannel.onMessage { bytes in
            guard let message = try? decoder.decode(ModelToView.self, from: bytes) else { return }
            self.connected = true
            self.apply(message)
            ViewInvalidation.markGlobalsChanged()
        }
    }

    private func apply(_ message: ModelToView) {
        switch message {
        case .snapshot(let snapshot):
            status = snapshot.status
            tests = snapshot.tests
            generation = snapshot.generation
            cached = nil
            recount()
        case .status(let next):
            status = next
        case .tests(let generation, let updates):
            // Positions in a list a snapshot has since replaced.
            guard generation == self.generation else { return }
            for update in updates where tests.indices.contains(update.index) {
                let old = tests[update.index].status
                tests[update.index].status = update.status
                tests[update.index].duration = update.duration
                tests[update.index].output = update.output
                count(old, by: -1)
                count(update.status, by: 1)
            }
        }
    }

    private func recount() {
        passed = 0
        failed = 0
        for test in tests { count(test.status, by: 1) }
    }

    private func count(_ status: TestStatus, by delta: Int) {
        if status == .passed { passed += delta } else if status == .failed { failed += delta }
    }

    /// The tests matching `filter`, as positions into `tests`.
    func shown(_ filter: String) -> ShownTests {
        if let cached, cached.filter == filter, cached.generation == generation {
            return cached.shown.with(tests)
        }
        let query = filter.lowercased()
        let indices = query.isEmpty ? Array(tests.indices)
            : tests.indices.filter { tests[$0].id.lowercased().contains(query) }
        let shown = ShownTests(indices: indices, tests: tests)
        cached = (filter, generation, shown)
        return shown
    }
}

/// The filtered list without copying it: positions into the store's tests,
/// read through as `LazyVStack` asks for the visible rows.
struct ShownTests: RandomAccessCollection {
    let indices: [Int]
    let tests: [TestEntry]

    var startIndex: Int { 0 }
    var endIndex: Int { indices.count }
    subscript(position: Int) -> TestEntry { tests[indices[position]] }

    func with(_ tests: [TestEntry]) -> ShownTests { ShownTests(indices: indices, tests: tests) }
}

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

    RunnerStore.shared.installChannelHandlers()
    GuestApp.start(editor: editor, font: font) {
        SwiftTestRunnerView(bold: bold, store: RunnerStore.shared)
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

@_cdecl("lava_channel_event")
func channelEvent() -> Int32 {
    GuestApp.channelEvent()
}
