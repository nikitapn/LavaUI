import CxxCanvas
import CxxStdlib
import LavaUI

/// What the editor answers a LavaUI guest's font calls with (`lava_ui_v1`,
/// extension-host-poc/lavaui-guest/Sources/CLavaUIHost): the engine's own
/// FreeType and HarfBuzz, one `canvas.Font` per face the guest loads. A
/// guest's `UIFont` is LavaUI's, and its `canvas.Font` forwards each call
/// here, so a guest lays text out exactly as the editor would.
///
/// No WebAssembly runtime here: the runtime copies bytes in and out of the
/// guest's memory and calls these. Everything a guest sends is checked —
/// handles, sizes, how many faces, and above all which files: a guest names
/// fonts by path, and only LavaUI's own fonts and the system's are opened.
public final class GuestFonts {
    public static let maximumFaces = 64
    public static let maximumTextBytes = 1 << 20

    /// A loaded face. A class because `canvas.Font` is move-only.
    private final class LoadedFace {
        var raw = canvas.Font()
    }

    private var faces: [LoadedFace] = []
    /// Faces registered for the guest's draw lists, by guest font id − 1.
    private var registered: [UIFont] = []
    private var registeredIDs: [String: UInt32] = [:]
    private let roots: [(guest: String, host: String)]

    /// A face as the engine loads it.
    public struct Face: Equatable, Sendable {
        public var path: String
        public var size26_6: UInt32
        public var faceIndex: UInt32
        public var raster: UInt32

        public init(path: String, size26_6: UInt32, faceIndex: UInt32 = 0, raster: UInt32 = 0) {
            self.path = path
            self.size26_6 = size26_6
            self.faceIndex = faceIndex
            self.raster = raster
        }

        public init(_ font: UIFont) {
            self.init(path: font.path, size26_6: font.pixelSize26_6, faceIndex: font.faceIndex, raster: font.raster.raw)
        }
    }

    /// The face the editor replays the guest's slot 0 with, so the face the
    /// guest must lay its text out with; nil when a guest cannot name it.
    public let viewport: Face?

    /// The fallback chain offered to a guest, as host paths: only those a
    /// guest can name (`guestPath(of:)`).
    public let fallbacks: [String]

    /// - Parameters:
    ///   - resources: Where `/lavaui` — the guest's `LavaResources.root` —
    ///     is on this machine; LavaUI's bundled fonts are under it.
    ///   - systemFonts: Directories a guest may name directly.
    ///   - fallbacks: The faces, in order, the guest's text falls back to
    ///     for characters its own face lacks — the editor's own chain, so a
    ///     guest's ✓ is drawn with the face the editor's ✓ is. Nil for
    ///     LavaUI's symbols face and the system's broad one.
    ///   - viewport: The editor's face for the view (`font_viewport`).
    public init(resources: String = LavaResources.root, systemFonts: [String] = ["/usr/share/fonts"],
                fallbacks: [String]? = nil, viewport: Face? = nil) {
        let roots = [("/lavaui", resources)] + systemFonts.map { ($0, $0) }
        self.roots = roots
        self.viewport = viewport.flatMap { Self.guestPath(of: $0.path, roots: roots) == nil ? nil : $0 }
        let chain = fallbacks
            ?? [UIFont.symbolsPath(assetsRoot: resources), UIFont.systemFallbackPath()].compactMap { $0 }
        var seen: Set<String> = []
        var named: [String] = []
        for path in chain where seen.insert(path).inserted {
            if Self.guestPath(of: path, roots: roots) != nil { named.append(path) }
        }
        self.fallbacks = named
    }

    // MARK: - Paths

    /// The file `guestPath` names, or nil if a guest may not open it: under
    /// one of the roots, absolute, and with no `.` or `..` to climb out.
    public func resolve(_ guestPath: String) -> String? {
        guard guestPath.hasPrefix("/"), !guestPath.utf8.contains(0) else { return nil }
        let parts = guestPath.split(separator: "/", omittingEmptySubsequences: true)
        guard !parts.contains(where: { $0 == "." || $0 == ".." }) else { return nil }
        for root in roots {
            let prefix = root.guest.split(separator: "/", omittingEmptySubsequences: true)
            guard parts.count > prefix.count, Array(parts.prefix(prefix.count)) == prefix else { continue }
            return ([root.host] + parts.dropFirst(prefix.count).map(String.init)).joined(separator: "/")
        }
        return nil
    }

    /// The name a guest knows `hostPath` by, or nil if it has none — the
    /// inverse of `resolve`.
    public func guestPath(of hostPath: String) -> String? {
        Self.guestPath(of: hostPath, roots: roots)
    }

    private static func guestPath(of hostPath: String, roots: [(guest: String, host: String)]) -> String? {
        guard hostPath.hasPrefix("/"), !hostPath.utf8.contains(0) else { return nil }
        let parts = hostPath.split(separator: "/", omittingEmptySubsequences: true)
        guard !parts.contains(where: { $0 == "." || $0 == ".." }) else { return nil }
        for root in roots {
            let prefix = root.host.split(separator: "/", omittingEmptySubsequences: true)
            guard parts.count > prefix.count, Array(parts.prefix(prefix.count)) == prefix else { continue }
            return ([root.guest] + parts.dropFirst(prefix.count).map(String.init)).joined(separator: "/")
        }
        return nil
    }

    private static func string(_ bytes: [UInt8]) -> String? {
        guard bytes.count <= maximumTextBytes else { return nil }
        return String(validating: bytes, as: UTF8.self)
    }

    private func face(_ handle: Int32) -> LoadedFace? {
        faces.indices.contains(Int(handle)) ? faces[Int(handle)] : nil
    }

    // MARK: - lava_ui_v1

    /// `font_load`: a handle, or -1.
    public func load(path: [UInt8], size26_6: UInt32, faceIndex: UInt32, raster: UInt32) -> Int32 {
        guard faces.count < Self.maximumFaces, let path = Self.string(path), let file = resolve(path),
              (1...(1024 * 64)).contains(size26_6) else { return -1 }
        let face = LoadedFace()
        guard face.raw.loadFace(std.string(file), size26_6, faceIndex, raster).has_value(), face.raw.isLoaded()
        else { return -1 }
        faces.append(face)
        return Int32(faces.count - 1)
    }

    /// `font_set_features`: 0 when the features were taken.
    public func setFeatures(_ handle: Int32, _ features: [UInt8]) -> Int32 {
        guard let face = face(handle), let features = Self.string(features) else { return -1 }
        return face.raw.setFeatures(std.string(features)) ? 0 : -1
    }

    /// `font_set_tracking`.
    public func setTracking(_ handle: Int32, _ tracking: Float) {
        guard let face = face(handle), tracking.isFinite else { return }
        face.raw.setTracking(tracking)
    }

    /// `font_digest`: SHA-256 of the face's file, in hex; nil for no face.
    public func digest(_ handle: Int32) -> [UInt8]? {
        guard let face = face(handle) else { return nil }
        return Array(String(face.raw.contentDigest()).utf8)
    }

    /// `font_measure`: width, height, ascent, descent. `mode` is Yoga's.
    public func measure(_ handle: Int32, _ text: [UInt8], availWidth: Float, mode: Int32) -> [Float] {
        guard let face = face(handle), let text = Self.string(text) else { return [0, 0, 0, 0] }
        let mode = (0...2).contains(mode) ? mode : 0
        let width = availWidth.isFinite ? availWidth : 0
        let m = face.raw.measure(std.string(text), width, mode)
        return [m.width, m.height, m.ascent, m.descent]
    }

    /// `font_shape`: five words a glyph — id, cluster, x, y, advance.
    public func shape(_ handle: Int32, _ text: [UInt8]) -> [UInt32] {
        guard let face = face(handle), let text = Self.string(text) else { return [] }
        let count = Int(face.raw.prepareShape(std.string(text)))
        guard count > 0 else { return [] }
        var glyphs = [canvas.PositionedGlyph](repeating: canvas.PositionedGlyph(), count: count)
        let copied = glyphs.withUnsafeMutableBufferPointer {
            Int(face.raw.copyShapedGlyphs($0.baseAddress, Int32(count)))
        }
        return glyphs.prefix(copied).flatMap {
            [$0.glyphId, $0.cluster, $0.x.bitPattern, $0.y.bitPattern, $0.advance.bitPattern]
        }
    }

    /// `font_wrap`: the lines. The engine rebuilds them — runs of spaces
    /// become one — so they are text, not offsets into what was sent.
    public func wrap(_ handle: Int32, _ text: [UInt8], availWidth: Float) -> [[UInt8]] {
        guard let face = face(handle), let text = Self.string(text) else { return [] }
        let count = Int(face.raw.prepareWrap(std.string(text), availWidth.isFinite ? availWidth : 0))
        // A line is never longer than the text it came from.
        var buffer = [CChar](repeating: 0, count: text.utf8.count + 1)
        return (0..<count).map { index in
            guard face.raw.wrapLineAt(Int32(index), &buffer, Int32(buffer.count)) else { return [] }
            return buffer.prefix { $0 != 0 }.map { UInt8(bitPattern: $0) }
        }
    }

    /// `font_viewport`: the viewport face as the guest names it, and its
    /// size, face index and raster flags.
    public func viewportFace() -> (path: [UInt8], params: [UInt32])? {
        guard let viewport, let path = guestPath(of: viewport.path) else { return nil }
        return (Array(path.utf8), [viewport.size26_6, viewport.faceIndex, viewport.raster])
    }

    /// `font_fallbacks`: the chain, as the guest names its faces.
    public func fallbackPaths() -> [[UInt8]] {
        fallbacks.compactMap { guestPath(of: $0).map { Array($0.utf8) } }
    }

    // MARK: - The font map

    /// `resource_register_font`: the id a guest stamps into its glyphs, or 0
    /// if the face will not load. The same face asked for twice is one id.
    public func register(path: [UInt8], size26_6: UInt32, faceIndex: UInt32, raster: UInt32) -> UInt32 {
        guard let path = Self.string(path), let file = resolve(path), (1...(1024 * 64)).contains(size26_6)
        else { return 0 }
        let key = "\(file)#\(faceIndex)@\(size26_6)/\(raster)"
        if let id = registeredIDs[key] { return id }
        guard registered.count < Self.maximumFaces, let flags = Self.rasterFlags(raster),
              let font = UIFont(path: file, pixelSize: Float(size26_6) / 64, faceIndex: faceIndex, raster: flags)
        else { return 0 }
        registered.append(font)
        let id = UInt32(registered.count)
        registeredIDs[key] = id
        return id
    }

    /// The packed word back as flags; nil for bits LavaUI never sets.
    static func rasterFlags(_ raw: UInt32) -> FontRasterFlags? {
        guard raw & ~0x1F == 0, let hinting = FontHinting(rawValue: raw & 0xF) else { return nil }
        return FontRasterFlags(hinting: hinting, forceAutohint: raw & 0x10 != 0)
    }

    /// Every registered face by the guest's id: what a frame's `fontId`s
    /// are replayed with (`DrawList.drawEmbedded(_:in:font:fonts:images:)`).
    public var fontMap: [UInt32: UIFont] {
        Dictionary(uniqueKeysWithValues: registered.enumerated().map { (UInt32($0.offset + 1), $0.element) })
    }
}
