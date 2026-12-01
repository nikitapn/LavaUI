import LavaGuestHost
import LavaUI
internal import WasmKit
internal import WasmKitWASI

/// A LavaUI extension view running in a WASM store inside the editor
/// (ADR 004), over WasmKit (ADR 001). The guest lays its view out with
/// LavaUI and records frames; its font calls are answered by `fonts`, the
/// editor's faces, and each frame it submits is kept for the editor to
/// validate and replay (`latestFrame`).
///
/// The guest's exports:
/// - `lava_start() -> i32`, once, 0 for success;
/// - `lava_frame(width: f32, height: f32, scale: f32) -> i32`, a frame at
///   that size, submitted through `frame_submit` before it returns;
/// - `lava_input(kind, x, y, dx, dy, code, mods, flags) -> i32`, optional:
///   one event (`EmbeddedInput`, as `GuestApp.input` reads it), answering
///   whether the view wants a new frame.
///
/// Its imports are `lava_ui_v1` (CLavaUIHost.h in
/// extension-host-poc/lavaui-guest) and WASI with no directories, no
/// environment and one argument. Single-threaded: call it from one queue.
public final class ViewGuest {
    /// A frame as the guest submitted it, in the engine's layouts: the input
    /// to `EmbeddedDrawFrame`.
    public struct Frame: Equatable, Sendable {
        public let commands: [UInt8]
        public let glyphs: [UInt8]
    }

    public enum Failure: Error, CustomStringConvertible {
        case missingExport(String)
        case trapped(String)
        case refused(Int32)

        public var description: String {
            switch self {
            case .missingExport(let name): "the guest exports no \(name)"
            case .trapped(let message): "the guest trapped: \(message)"
            case .refused(let status): "the guest returned \(status)"
            }
        }
    }

    public let fonts: GuestFonts

    /// The theme the guest's view draws in: the editor's. Setting it
    /// reaches the guest at its next frame (`theme_generation`), with no
    /// restart.
    public var theme: Theme {
        get { link.theme }
        set {
            guard newValue != link.theme else { return }
            link.theme = newValue
            link.themeGeneration &+= 1
        }
    }
    /// The largest document the guest is given: the editor's preview limit.
    public static let maximumDocumentBytes = 8 << 20

    /// The document the view is about — the tab it previews. Setting it
    /// reaches the guest at its next frame (`document_generation`), with no
    /// restart. False, and nothing changed, for one over
    /// `maximumDocumentBytes`.
    @discardableResult
    public func setDocument(path: String, text: String) -> Bool {
        guard text.utf8.count <= Self.maximumDocumentBytes else { return false }
        link.documentPath = Array(path.utf8)
        link.documentText = Array(text.utf8)
        link.documentGeneration &+= 1
        return true
    }

    private let link: Link
    /// The last frame submitted.
    public private(set) var latestFrame: Frame?

    private let instance: Instance
    /// Closed when the guest goes; WasmKit traps on one freed open.
    private let wasi: WASIBridgeToHost
    private let memory: Memory?
    private let start: Function
    private let frame: Function
    private let inputs: Function?

    public init(wasm: [UInt8], fonts: GuestFonts = GuestFonts(), theme: Theme = Theme.current) throws {
        self.fonts = fonts
        let engine = Engine()
        let store = Store(engine: engine)
        var imports = Imports()
        let wasi = try WASIBridgeToHost(args: ["view"], environment: [:], preopens: [WASIBridgeToHost.Preopen]())
        wasi.link(to: &imports, store: store)
        // The import closures reach the instance's memory through this box,
        // filled once the instance exists.
        let link = Link()
        link.theme = theme
        self.link = link
        Self.define(&imports, store: store, link: link, fonts: fonts)

        let instance: Instance
        let start: Function, frame: Function
        do {
            instance = try parseWasm(bytes: wasm).instantiate(store: store, imports: imports)
            guard let found = instance.exports[function: "lava_start"] else { throw Failure.missingExport("lava_start") }
            guard let frames = instance.exports[function: "lava_frame"] else {
                throw Failure.missingExport("lava_frame")
            }
            (start, frame) = (found, frames)
            try wasi.initialize(instance)
        } catch {
            try? wasi.close()
            throw error
        }
        self.wasi = wasi
        self.instance = instance
        self.memory = instance.exports[memory: "memory"]
        self.start = start
        self.frame = frame
        self.inputs = instance.exports[function: "lava_input"]
        link.memory = memory
        link.submit = { [weak self] in self?.latestFrame = $0 }
    }

    deinit {
        try? wasi.close()
    }

    /// Runs `lava_start`.
    public func run() throws {
        let status = try call(start, [])
        guard status == 0 else { throw Failure.refused(status) }
    }

    /// A frame at `width` × `height`: the one the guest submitted.
    public func render(width: Float, height: Float, scale: Float) throws -> Frame? {
        latestFrame = nil
        let status = try call(frame, [.f32(width.bitPattern), .f32(height.bitPattern), .f32(scale.bitPattern)])
        guard status == 0 else { throw Failure.refused(status) }
        return latestFrame
    }

    /// Whether the guest takes input at all.
    public var takesInput: Bool { inputs != nil }

    /// Delivers `event`; true when the view wants a new frame.
    @discardableResult
    public func input(_ event: EmbeddedInput) throws -> Bool {
        guard let inputs else { return false }
        func f(_ value: Float) -> Value { .f32(value.bitPattern) }
        func i(_ value: Int32) -> Value { .i32(UInt32(bitPattern: value)) }
        let (kind, x, y, dx, dy, code, mods, flags): (Int32, Float, Float, Float, Float, Int32, Int32, Int32)
        switch event {
        case .press(let px, let py, let button, let m): (kind, x, y, dx, dy, code, mods, flags) = (0, px, py, 0, 0, button, m, 0)
        case .release(let px, let py, let button): (kind, x, y, dx, dy, code, mods, flags) = (1, px, py, 0, 0, button, 0, 0)
        case .move(let px, let py): (kind, x, y, dx, dy, code, mods, flags) = (2, px, py, 0, 0, 0, 0, 0)
        case .leave: (kind, x, y, dx, dy, code, mods, flags) = (3, 0, 0, 0, 0, 0, 0, 0)
        case .wheel(let px, let py, let wx, let wy, let m): (kind, x, y, dx, dy, code, mods, flags) = (4, px, py, wx, wy, 0, m, 0)
        case .key(let key, let m, let isPress, let isRepeat):
            (kind, x, y, dx, dy, code, mods, flags) = (5, 0, 0, 0, 0, key, m, (isPress ? 1 : 0) | (isRepeat ? 2 : 0))
        case .text(let character):
            // A character the guest reads is one scalar; the rest of a
            // cluster (an emoji's modifiers) follows as more events.
            var wants = false
            for scalar in character.unicodeScalars {
                wants = try call(inputs, [i(6), f(0), f(0), f(0), f(0), i(Int32(bitPattern: scalar.value)), i(0), i(0)]) == 1
                    || wants
            }
            return wants
        case .focus(let isFocused): (kind, x, y, dx, dy, code, mods, flags) = (7, 0, 0, 0, 0, isFocused ? 1 : 0, 0, 0)
        }
        return try call(inputs, [i(kind), f(x), f(y), f(dx), f(dy), i(code), i(mods), i(flags)]) == 1
    }

    private func call(_ function: Function, _ arguments: [Value]) throws -> Int32 {
        do {
            let results = try function(arguments)
            if case .i32(let raw)? = results.first { return Int32(bitPattern: raw) }
            return 0
        } catch {
            throw Failure.trapped(String(describing: error))
        }
    }

    // MARK: - lava_ui_v1

    private final class Link {
        var memory: Memory?
        var theme = Theme.dark
        var themeGeneration: UInt32 = 1
        var documentText: [UInt8] = []
        var documentPath: [UInt8] = []
        /// 0 until a document is set: a view outside a preview has none.
        var documentGeneration: UInt32 = 0
        var submit: (Frame?) -> Void = { _ in }

        /// Guest memory, up to `limit` bytes. Returns nil when the range is
        /// outside guest memory or exceeds `limit`, rather than allocating
        /// unbounded memory or silently truncating.
        func bytes(_ address: UInt32, _ count: UInt32, limit: Int = GuestFonts.maximumTextBytes) -> [UInt8]? {
            guard Int(count) <= limit else { return nil }
            guard count > 0 else { return [] }
            guard let memory else { return nil }
            return try? memory.withUnsafeMutableBufferPointer(offset: UInt(address), count: Int(count)) {
                Array($0)
            }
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

        /// Writes `data` when it fits in `capacity`; the guest asks again with
        /// room when it does not. Returns what it takes.
        func offer(_ data: [UInt8], at address: UInt32, capacity: UInt32) -> [Value] {
            if data.count <= Int(capacity) { store(address, data) }
            return [.i32(UInt32(data.count))]
        }
    }

    private static func define(_ imports: inout Imports, store: Store, link: Link, fonts: GuestFonts) {
        func i32(_ value: Value) -> UInt32 { if case .i32(let raw) = value { return raw }; return 0 }
        func s32(_ value: Value) -> Int32 { Int32(bitPattern: i32(value)) }
        func f32(_ value: Value) -> Float { if case .f32(let raw) = value { return Float(bitPattern: raw) }; return 0 }
        func nulSeparated(_ items: [[UInt8]]) -> [UInt8] { items.flatMap { $0 + [UInt8(0)] } }

        func define(_ name: String, _ parameters: [ValueType], _ results: [ValueType],
                    _ body: @escaping ([Value]) -> [Value]) {
            imports.define(module: "lava_ui_v1", name: name,
                           Function(store: store, type: FunctionType(parameters: parameters, results: results)) {
                _, arguments in
                // A guest that calls with the wrong count has failed type
                // checking already; this is only the shape WasmKit hands us.
                guard arguments.count == parameters.count else { return results.map { _ in .i32(0) } }
                return body(arguments)
            })
        }

        define("font_load", [.i32, .i32, .i32, .i32, .i32], [.i32]) { a in
            guard let path = link.bytes(i32(a[0]), i32(a[1])) else { return [.i32(UInt32(bitPattern: -1))] }
            return [.i32(UInt32(bitPattern: fonts.load(path: path, size26_6: i32(a[2]),
                                                       faceIndex: i32(a[3]), raster: i32(a[4]))))]
        }
        define("font_digest", [.i32, .i32, .i32], [.i32]) { a in
            guard let digest = fonts.digest(s32(a[0])) else { return [.i32(UInt32(bitPattern: -1))] }
            return link.offer(digest, at: i32(a[1]), capacity: i32(a[2]))
        }
        define("font_set_features", [.i32, .i32, .i32], [.i32]) { a in
            guard let features = link.bytes(i32(a[1]), i32(a[2])) else { return [.i32(UInt32(bitPattern: -1))] }
            return [.i32(UInt32(bitPattern: fonts.setFeatures(s32(a[0]), features)))]
        }
        define("font_set_tracking", [.i32, .f32], []) { a in
            fonts.setTracking(s32(a[0]), f32(a[1]))
            return []
        }
        define("font_measure", [.i32, .i32, .i32, .f32, .i32, .i32], []) { a in
            guard let text = link.bytes(i32(a[1]), i32(a[2])) else {
                link.store(i32(a[5]), words: [0, 0, 0, 0])
                return []
            }
            let m = fonts.measure(s32(a[0]), text, availWidth: f32(a[3]), mode: s32(a[4]))
            link.store(i32(a[5]), words: m.map(\.bitPattern))
            return []
        }
        define("font_shape", [.i32, .i32, .i32, .i32, .i32], [.i32]) { a in
            guard let text = link.bytes(i32(a[1]), i32(a[2])) else { return [.i32(0)] }
            let words = fonts.shape(s32(a[0]), text)
            let count = words.count / 5
            if count <= Int(s32(a[4])) { link.store(i32(a[3]), words: words) }
            return [.i32(UInt32(count))]
        }
        define("font_wrap", [.i32, .i32, .i32, .f32, .i32, .i32], [.i32]) { a in
            guard let text = link.bytes(i32(a[1]), i32(a[2])) else { return [.i32(0)] }
            let lines = fonts.wrap(s32(a[0]), text, availWidth: f32(a[3]))
            return link.offer(nulSeparated(lines), at: i32(a[4]), capacity: i32(a[5]))
        }
        define("font_viewport", [.i32, .i32, .i32], [.i32]) { a in
            guard let face = fonts.viewportFace() else { return [.i32(UInt32(bitPattern: -1))] }
            link.store(i32(a[2]), words: face.params)
            return link.offer(face.path, at: i32(a[0]), capacity: i32(a[1]))
        }
        define("font_fallbacks", [.i32, .i32], [.i32]) { a in
            link.offer(nulSeparated(fonts.fallbackPaths()), at: i32(a[0]), capacity: i32(a[1]))
        }
        define("resource_register_font", [.i32, .i32, .i32, .i32, .i32], [.i32]) { a in
            guard let path = link.bytes(i32(a[0]), i32(a[1])) else { return [.i32(0)] }
            return [.i32(fonts.register(path: path, size26_6: i32(a[2]), faceIndex: i32(a[3]), raster: i32(a[4])))]
        }
        define("document_generation", [], [.i32]) { _ in [.i32(link.documentGeneration)] }
        define("document_get", [.i32, .i32], [.i32]) { a in
            link.offer(link.documentText, at: i32(a[0]), capacity: i32(a[1]))
        }
        define("document_path", [.i32, .i32], [.i32]) { a in
            link.offer(link.documentPath, at: i32(a[0]), capacity: i32(a[1]))
        }
        define("theme_generation", [], [.i32]) { _ in [.i32(link.themeGeneration)] }
        define("theme_get", [.i32, .i32], [.i32]) { a in
            link.offer(ThemeWire.encode(link.theme), at: i32(a[0]), capacity: i32(a[1]))
        }
        // Images are the next service; a guest asking gets none.
        define("resource_register_image", [.i32, .i32, .i32, .i32, .i32], [.i32]) { _ in [.i32(0)] }
        define("resource_release_image", [.i32, .i32], []) { _ in [] }
        define("frame_submit", Array(repeating: .i32, count: 10), []) { a in
            // The embedded format: commands are 32 bytes, glyphs 16; the
            // validator bounds the counts. Reject an over-limit or OOB
            // submission rather than silently truncating it into a valid frame.
            let commandCount = i32(a[1]), glyphCount = i32(a[3])
            guard commandCount <= 32768, glyphCount <= 65536,
                  let commands = link.bytes(i32(a[0]), commandCount * 32, limit: 32768 * 32),
                  let glyphs = link.bytes(i32(a[2]), glyphCount * 16, limit: 65536 * 16)
            else {
                link.submit(nil)
                return []
            }
            link.submit(Frame(commands: commands, glyphs: glyphs))
            return []
        }
    }
}
