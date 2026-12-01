@_exported import LavaBinaryCoding
@_exported import LavaUI

/// The document a view is about: the tab it previews, as the editor has it —
/// unsaved edits included. Empty for a view that previews nothing.
public struct HostDocument: Equatable, Sendable {
    /// The editor's path for it; empty for a document never saved. A name,
    /// not a file a guest can open.
    public var path: String
    public var text: String

    public init(path: String = "", text: String = "") {
        self.path = path
        self.text = text
    }

    /// Read it in `body`: a change rebuilds the view (`GuestApp.adoptDocument`).
    nonisolated(unsafe) public internal(set) static var current = HostDocument()
}

#if os(WASI)
import CLavaUIHost

// The guest's app: one `EmbeddedWindow`, driven by the editor's calls
// (`lava_frame`, `lava_input`) and drawn into `frame_submit`. A view
// extension's exports are three lines over this.

public enum GuestApp {
    nonisolated(unsafe) private static var window: EmbeddedWindow?
    nonisolated(unsafe) private static var themeGeneration: UInt32 = 0
    nonisolated(unsafe) private static var documentGeneration: UInt32 = 0
    /// Buffers leading scalars of a multi-scalar grapheme cluster (`kind == 6`,
    /// `flags & 1 != 0`) until the final scalar arrives (`flags & 1 == 0`).
    nonisolated(unsafe) private static var pendingScalars: [Unicode.Scalar] = []

    /// Takes the document when it has changed since the last look. A view
    /// reading `HostDocument.current` is built again with it; its state stays.
    public static func adoptDocument() {
        let generation = lava_document_generation()
        guard generation != documentGeneration else { return }
        guard let text = read(lava_document_get), let path = read(lava_document_path) else { return }
        documentGeneration = generation
        HostDocument.current = HostDocument(path: path, text: text)
        ViewInvalidation.markGlobalsChanged()
    }

    /// A string the host offers, asked for again with room when it did not
    /// fit; nil when it will not say or is not UTF-8.
    private static func read(_ call: (UnsafeMutableRawPointer?, UInt32) -> Int32) -> String? {
        var capacity = 4096
        while true {
            var out = [UInt8](repeating: 0, count: capacity)
            let length = out.withUnsafeMutableBytes { call($0.baseAddress, UInt32($0.count)) }
            guard length >= 0 else { return nil }
            if Int(length) > capacity {
                capacity = Int(length)
                continue
            }
            return String(validating: out.prefix(Int(length)), as: UTF8.self)
        }
    }

    /// Takes the editor's theme when it has changed since the last look:
    /// `Theme.current` re-runs whatever reads it.
    public static func adoptEditorTheme() {
        let generation = lava_theme_generation()
        guard generation != themeGeneration else { return }
        var capacity = 512
        while true {
            var out = [UInt8](repeating: 0, count: capacity)
            let length = out.withUnsafeMutableBytes { lava_theme_get($0.baseAddress, UInt32($0.count)) }
            guard length > 0 else { return }
            if Int(length) > capacity {
                capacity = Int(length)
                continue
            }
            guard let theme = ThemeWire.decode(Array(out.prefix(Int(length)))) else { return }
            themeGeneration = generation
            Theme.current = theme
            return
        }
    }

    /// Keeps `root` alive as the view, laid out in `font` (slot 0).
    public static func start<V: View>(editor: Editor, font: UIFont, root: @escaping () -> V) {
        adoptEditorTheme()
        adoptDocument()
        window = nil
        window = EmbeddedWindow(editor: editor, font: font, root: root)
    }

    /// `lava_frame`: a frame at the size the editor's tab has, submitted.
    public static func frame(width: Float, height: Float, scale: Float) -> Int32 {
        guard let window else { return 1 }
        adoptEditorTheme()
        adoptDocument()
        GuestChannel.drain()
        let captured = window.frame(width: width, height: height, scale: scale)
        captured.commands.withUnsafeBytes { commands in
            captured.glyphs.withUnsafeBytes { glyphs in
                lava_frame_submit(commands.baseAddress, UInt32(captured.commands.count / 32),
                                  glyphs.baseAddress, UInt32(captured.glyphs.count / 16),
                                  nil, 0, nil, 0, nil, 0)
            }
        }
        return 0
    }

    /// `lava_channel_event`: drains messages and resets delivered by the paired
    /// model, returning 1 when the view wants a new frame.
    public static func channelEvent() -> Int32 {
        guard let window else { return 0 }
        GuestChannel.drain()
        return window.needsFrame ? 1 : 0
    }

    /// `lava_input`: one event, as scalars. Returns 1 when the view wants a
    /// new frame, 0 when it does not, -1 for an event it cannot read.
    ///
    /// `kind`: 0 press, 1 release, 2 move, 3 leave, 4 wheel, 5 key, 6 text,
    /// 7 focus. `code` is the button, the key, the character's scalar, or
    /// focus (1) and blur (0); for `kind == 5`, `flags` bit 0 is a key press,
    /// bit 1 a repeat; for `kind == 6`, `flags` bit 0 means more scalars of
    /// the same grapheme cluster follow.
    public static func input(kind: Int32, x: Float, y: Float, dx: Float, dy: Float, code: Int32, mods: Int32,
                             flags: Int32) -> Int32 {
        guard let window else { return -1 }
        if kind == 6 {
            guard let scalar = Unicode.Scalar(UInt32(bitPattern: code)) else {
                pendingScalars.removeAll(keepingCapacity: true)
                return -1
            }
            if flags & 1 != 0 {
                if pendingScalars.count < 64 { pendingScalars.append(scalar) }
                return 0
            }
            if pendingScalars.isEmpty {
                window.handle(.text(Character(scalar)))
            } else {
                if pendingScalars.count < 64 { pendingScalars.append(scalar) }
                let text = String(String.UnicodeScalarView(pendingScalars))
                pendingScalars.removeAll(keepingCapacity: true)
                for character in text { window.handle(.text(character)) }
            }
            return window.needsFrame ? 1 : 0
        }
        if !pendingScalars.isEmpty { pendingScalars.removeAll(keepingCapacity: true) }
        guard let event = EmbeddedInput(kind: kind, x: x, y: y, dx: dx, dy: dy, code: code,
                                        mods: mods, flags: flags) else { return -1 }
        window.handle(event)
        return window.needsFrame ? 1 : 0
    }
}

extension EmbeddedInput {
    /// The scalar form `lava_input` carries.
    init?(kind: Int32, x: Float, y: Float, dx: Float, dy: Float, code: Int32, mods: Int32, flags: Int32) {
        switch kind {
        case 0: self = .press(x: x, y: y, button: code, mods: mods)
        case 1: self = .release(x: x, y: y, button: code)
        case 2: self = .move(x: x, y: y)
        case 3: self = .leave
        case 4: self = .wheel(x: x, y: y, dx: dx, dy: dy, mods: mods)
        case 5: self = .key(code: code, mods: mods, isPress: flags & 1 != 0, isRepeat: flags & 2 != 0)
        case 6:
            guard let scalar = Unicode.Scalar(UInt32(bitPattern: code)) else { return nil }
            self = .text(Character(scalar))
        case 7: self = .focus(code != 0)
        default: return nil
        }
    }
}

/// The view's end of the single ordered view↔model channel (ADR 004).
public enum GuestChannel {
    nonisolated(unsafe) private static var messageHandler: (([UInt8]) -> Void)?
    nonisolated(unsafe) private static var resetHandler: (() -> Void)?

    /// Registers a handler for incoming model messages. Triggering
    /// `ViewInvalidation.markGlobalsChanged()` (or mutating `@Observable`
    /// state) schedules a frame.
    public static func onMessage(_ handler: @escaping ([UInt8]) -> Void) {
        messageHandler = handler
    }

    /// Registers a handler for channel resets (initial attach or reconnect).
    public static func onReset(_ handler: @escaping () -> Void) {
        resetHandler = handler
    }

    /// Sends one whole message to the paired model without blocking.
    /// Returns true if accepted, false if full or detached.
    @discardableResult
    public static func send(_ bytes: [UInt8]) -> Bool {
        var bytes = bytes
        let status = bytes.withUnsafeMutableBytes {
            lava_channel_send($0.baseAddress, UInt32($0.count))
        }
        return status == 0
    }

    /// Encodes `value` with `BinaryEncoder` and sends it to the paired model.
    @discardableResult
    public static func send<T: Encodable>(_ value: T) -> Bool {
        guard let bytes = try? BinaryEncoder().encode(value) else { return false }
        return send(bytes)
    }

    static func drain() {
        var capacity = 4096
        while true {
            var kind: UInt32 = 0
            var out = [UInt8](repeating: 0, count: capacity)
            let length = out.withUnsafeMutableBytes { buffer in
                lava_channel_poll(&kind, buffer.baseAddress, UInt32(buffer.count))
            }
            switch kind {
            case 0:
                return
            case 1:
                guard length >= 0 else { return }
                if Int(length) > capacity {
                    capacity = Int(length)
                    continue
                }
                messageHandler?(Array(out.prefix(Int(length))))
            case 2:
                resetHandler?()
            default:
                return
            }
        }
    }
}
#endif
