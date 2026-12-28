#if os(WASI)
import LavaGuestCanvas
#else
import CxxCanvas
import CxxStdlib
#endif

/// A shaped glyph, plus which face has to draw it.
///
/// `canvas.PositionedGlyph` carries no face, because it predates fallback: one
/// run meant one face and the emitter stamped the run's id onto every glyph.
/// With substitution a single run can mix faces, and glyph ids are
/// face-relative — shipping the id alone would draw the wrong glyph. Field
/// names deliberately mirror `PositionedGlyph` so everything doing caret and
/// advance arithmetic reads unchanged.
public struct ShapedGlyph: Equatable, Sendable {
    /// Glyph index within the face named by `fontId`.
    public var glyphId: UInt32
    /// Byte offset into the shaped string (HarfBuzz cluster), rebased onto the
    /// parent string when this glyph came from a substituted run.
    public var cluster: UInt32
    /// Pen position of the glyph relative to the run's origin, in pixels.
    public var x: Float
    /// Vertical offset of the glyph from the baseline, in pixels.
    public var y: Float
    /// How far the pen moves after this glyph, in pixels.
    public var advance: Float
    /// Engine face id, as registered by `registerWithEngine`.
    public var fontId: UInt32

    /// For a glyph the shaper did not produce — see `Font.shapeWithTabs`.
    init(
        glyphId: UInt32, cluster: UInt32, x: Float, y: Float,
        advance: Float, fontId: UInt32
    ) {
        self.glyphId = glyphId
        self.cluster = cluster
        self.x = x
        self.y = y
        self.advance = advance
        self.fontId = fontId
    }

    init(_ glyph: canvas.PositionedGlyph, fontId: UInt32) {
        self.glyphId = glyph.glyphId
        self.cluster = glyph.cluster
        self.x = glyph.x
        self.y = glyph.y
        self.advance = glyph.advance
        self.fontId = fontId
    }
}

/// How a face is fitted to the pixel grid on its way to the atlas.
///
/// Mirrors `canvas::FontHinting`. Part of a face's identity, not a rendering
/// hint applied afterwards: the same file at the same size hinted two ways is
/// two sets of glyph bitmaps, and sharing one atlas entry between them would
/// hand out whichever was rasterized first.
public enum FontHinting: UInt32, Sendable {
    /// The font's own bytecode, where it has any. The renderer's default.
    /// A face with none gets `.light` instead: full autohinting moves glyphs
    /// sideways, off the unhinted advances text is laid out with.
    case normal = 0
    /// Unhinted — faithful outlines, softer stems.
    case none = 1
    /// Vertical fitting only. The usual Linux desktop preference.
    case light = 2
    /// Monochrome-style grid fitting, still rendered to grayscale coverage.
    case mono = 3
}

/// Hinting selection plus flags, packed the way `canvas::RasterFlags` reads
/// it. Bits outside the ones defined here are refused by the renderer rather
/// than ignored, so this type is the only supported way to build the word.
public struct FontRasterFlags: Equatable, Sendable {
    private static let forceAutohintBit: UInt32 = 0x10

    /// How the face is fitted to the pixel grid.
    public var hinting: FontHinting
    /// Force FreeType's autohinter over the font's own bytecode.
    public var forceAutohint: Bool

    /// Creates flags from a hinting mode and whether to force the autohinter.
    public init(hinting: FontHinting = .normal, forceAutohint: Bool = false) {
        self.hinting = hinting
        self.forceAutohint = forceAutohint
    }

    /// The font's own hinting, no forced autohinter.
    public static let `default` = FontRasterFlags()

    /// The packed `canvas::RasterFlags` word the renderer reads.
    public var raw: UInt32 {
        hinting.rawValue | (forceAutohint ? Self.forceAutohintBit : 0)
    }
}

/// Swift-facing typeface handle. Wraps `canvas::Font` (FreeType + HarfBuzz).
///
/// Identity for local cache keys is the path, face index, size and hinting.
/// Note that this is *not* the identity the renderer uses — that one is the
/// file's contents, computed on the far side of `registerWithEngine`, because
/// only the process that opens the file can hash it. The two agree on
/// everything except the path, and disagree about the path on purpose: this
/// side needs a name to look up, that side needs a fact to trust.
public final class UIFont: @unchecked Sendable {
    /// The font file.
    public let path: String
    /// The size, in pixels.
    public let pixelSize: Float
    /// Which face inside a `.ttc`/`.otc` collection. 0 for a plain font file.
    public let faceIndex: UInt32
    /// Hinting selection the face is rasterized with.
    public let raster: FontRasterFlags
    /// A string naming path, face, size and hinting together, used as this
    /// process's cache key for the face. Not the renderer's identity, which
    /// hashes the file's contents.
    public let identity: String
    var effectiveTabColumns: Int { configuredTabColumns ?? max(1, Self.tabColumns) }
    private let configuredTabColumns: Int?

    /// The size as FreeType and HarfBuzz both count it: pixels times 64.
    ///
    /// Rounded, not truncated. A `Float` size cannot be compared for equality
    /// across two processes and cannot be handed to FreeType unquantised, so
    /// this is the number that actually travels and the number the renderer
    /// keys on.
    public var pixelSize26_6: UInt32 { UInt32((pixelSize * 64).rounded()) }

    /// Move-only C++ font; only touched on the UI thread.
    private var raw: canvas.Font

    /// SHA-256 of the loaded face file, shared by surfaces that shape on another process.
    public private(set) lazy var contentDigest: String = String(raw.contentDigest())

    /// Distance from one baseline to the next, in pixels.
    public private(set) var lineHeight: Float = 16
    /// Distance from the baseline up to the top of the tallest glyphs, in pixels.
    public private(set) var ascent: Float = 12
    /// Distance from the baseline down to the bottom of the lowest glyphs, in pixels.
    public private(set) var descent: Float = 4

    /// Id of this face in the engine's font registry. Stamped into every
    /// `GlyphInstance` so the renderer resolves face-relative glyph ids
    /// against the face they were actually shaped with.
    public internal(set) var engineId: UInt32 = 0
    /// Whether `registerWithEngine` has succeeded for this face. Separate from
    /// `engineId == 0` because slot 0 is a valid registered id in the engine.
    private var engineRegistered = false
    /// Avoids repeating a failed registration RPC on every text draw.
    private var registrationAttempted = false

    /// Shaped runs keyed by line text. Shaping is the expensive part of text,
    /// so this is what keeps re-emission cheap.
    private var shapeCache: [String: [ShapedGlyph]] = [:]
    /// The same lines' `ShapedRun`s: their grapheme and caret tables are a
    /// walk of the line, which the editor asked for on every row of every
    /// frame. Bounded and dropped like `shapeCache`.
    private var runCache: [String: ShapedRun] = [:]
    private var spaceMetricsCache: (glyphId: UInt32, advance: Float)?

    /// Trimmed-with-ellipsis lines, keyed by the untrimmed line and the width
    /// it had to fit. `ellipsized` walks the string a grapheme at a time, and
    /// the draw list asks for the same answer on every frame.
    private struct EllipsisKey: Hashable {
        var text: String
        /// availWidth snapped to 0.5px, as `TextLayoutCache` snaps its own.
        var widthQ: Int
    }

    private var ellipsisCache: [EllipsisKey: String] = [:]
    private static let ellipsisCacheLimit = 4096

    /// Loads one face of a font file. Returns `nil` if the file cannot be loaded.
    /// - Parameters:
    /// - path: The font file.
    /// - pixelSize: The size, in pixels. Stored at 1/64 pixel precision.
    /// - faceIndex: Which face of a collection; 0 for a single-face file.
    /// - raster: Hinting selection.
    /// - lineHeightMultiple: Optional baseline spacing in ems, with extra leading split above and below the glyphs.
    /// - features: OpenType features to shape with, in HarfBuzz's form —
    ///   `["tnum"]` for figures that do not shift a clock's width every
    ///   second. Shaping only: the renderer draws the glyphs it is given.
    /// - letterSpacing: Extra advance after every glyph, in ems, as CSS
    ///   `letter-spacing` — `0.1` for a spaced-out uppercase label.
    ///   Measured widths include it.
    public init?(
        path: String, pixelSize: Float = 16, faceIndex: UInt32 = 0,
        raster: FontRasterFlags = .default, lineHeightMultiple: Float? = nil,
        features: [String] = [], letterSpacing: Float = 0, tabColumns: Int? = nil
    ) {
        self.path = path
        self.pixelSize = pixelSize
        self.faceIndex = faceIndex
        self.raster = raster
        configuredTabColumns = tabColumns.map { max(1, $0) }
        // Everything that changes a shaped run is in the key: the shape cache
        // is per instance, but `TextLayoutCache` and friends key on this.
        var identity = "\(path)#\(faceIndex)@\(pixelSize)/\(raster.raw)"
        if let lineHeightMultiple { identity += ":\(lineHeightMultiple)" }
        if !features.isEmpty { identity += "+" + features.joined(separator: ",") }
        if letterSpacing != 0 { identity += "~\(letterSpacing)" }
        if let configuredTabColumns { identity += ":tabs=\(configuredTabColumns)" }
        self.identity = identity
        var f = canvas.Font()
        let size26_6 = UInt32((pixelSize * 64).rounded())
        let ok = f.loadFace(std.string(path), size26_6, faceIndex, raster.raw)
            .has_value()
        guard ok, f.isLoaded() else { return nil }
        if !features.isEmpty,
           !f.setFeatures(std.string(features.joined(separator: ","))) {
            return nil
        }
        if letterSpacing != 0 { f.setTracking(letterSpacing * pixelSize) }
        self.raw = f
        // Probe metrics via empty measure.
        let m = self.raw.measure(std.string(""))
        let naturalHeight = m.height > 0 ? m.height : pixelSize * 1.2
        let height = max(naturalHeight, (lineHeightMultiple ?? 0) * pixelSize)
        let leading = (height - naturalHeight) / 2
        self.lineHeight = height
        self.ascent = m.ascent + leading
        self.descent = m.descent + leading
    }

    /// Prefer OpenSans, fall back to LiberationSerif.
    ///
    /// Looks under `assetsRoot/fonts/`, then legacy `assets/`, then the root
    /// itself — SPM packs defaults as `Resources/fonts` → bundle `fonts/`.
    public static func loadUI(assetsRoot: String, pixelSize: Float = 16) -> UIFont? {
        loadFirstExisting(
            pixelSize: pixelSize,
            relativeTo: assetsRoot,
            names: ["OpenSans-Regular.ttf", "LiberationSerif-Regular.ttf"]
        )
    }

    /// Symbol / icon face for media glyphs (▶ ⏸ etc.).
    ///
    /// Prefers **Noto Sans Symbols 2** (has Geometric Shapes + media controls).
    /// Plain "Noto Sans Symbols" does *not* include U+25B6 / U+23F8 — that is
    /// why the second file is required for play/pause.
    public static func loadSymbols(assetsRoot: String?, pixelSize: Float = 16) -> UIFont? {
        guard let path = symbolsPath(assetsRoot: assetsRoot) else { return nil }
        return UIFont(path: path, pixelSize: pixelSize)
    }

    /// Where `loadSymbols` would load from, without loading it. Splitting the
    /// two is what lets a fallback chain be named before anything is read —
    /// see `FontFallback`.
    public static func symbolsPath(assetsRoot: String?) -> String? {
        var paths: [String] = []
        if let root = assetsRoot {
            for name in [
                "NotoSansSymbols2-Regular.ttf",
                "NotoSansSymbols-Regular.ttf",
            ] {
                paths.append(FilePath.join(root, "fonts", name))
                paths.append(FilePath.join(root, "assets", "fonts", name))
                paths.append(FilePath.join(root, "assets", name))
                paths.append(FilePath.join(root, name))
            }
        }
        // System Noto (Arch/Fedora/Debian paths).
        paths += [
            "/usr/share/fonts/noto/NotoSansSymbols2-Regular.ttf",
            "/usr/share/fonts/noto/NotoSansSymbols-Regular.ttf",
            "/usr/share/fonts/truetype/noto/NotoSansSymbols2-Regular.ttf",
            "/usr/share/fonts/truetype/noto/NotoSansSymbols-Regular.ttf",
        ]
        return paths.first { FilePath.exists($0) }
    }

    /// A broad-coverage system face, for glyphs the packed ones lack.
    ///
    /// Deliberately the *last* tier and never the primary. Packed faces are
    /// what make text metrics identical on every machine — they feed Yoga, and
    /// layout that varies by host turns a rendering bug into one that
    /// reproduces on your box and not mine. This only ever adds glyphs that
    /// would otherwise be tofu, so a machine without any of these degrades to
    /// exactly the previous behaviour.
    ///
    /// Ordered by measured coverage of what this codebase actually draws:
    /// DejaVu has ~6000 glyphs including arrows, geometric shapes and ⚠;
    /// Liberation and Noto have progressively less.
    public static func loadSystemFallback(pixelSize: Float = 16) -> UIFont? {
        guard let path = systemFallbackPath() else { return nil }
        return UIFont(path: path, pixelSize: pixelSize)
    }

    /// Where `loadSystemFallback` would load from, without loading it.
    public static func systemFallbackPath() -> String? {
        #if os(macOS)
        // Arrows, geometric shapes, dingbats and CJK, some 50,000 glyphs. The
        // system's own chains are Core Text's, which this does not go through.
        let unicode = "/System/Library/Fonts/Supplemental/Arial Unicode.ttf"
        if FilePath.exists(unicode) { return unicode }
        #endif
        let roots = [
            "/usr/share/fonts",
            "/usr/local/share/fonts",
            "/usr/share/fonts/truetype",
        ]
        let names = [
            "DejaVuSans.ttf",
            "LiberationSans-Regular.ttf",
            "NotoSans-Regular.ttf",
            "FreeSans.ttf",
        ]
        // Exact paths first (cheap), then one bounded search per root for
        // distributions that nest differently.
        for root in roots {
            for name in names {
                for candidate in [
                    "\(root)/\(name)",
                    "\(root)/dejavu/\(name)",
                    "\(root)/liberation/\(name)",
                    "\(root)/noto/\(name)",
                    "\(root)/truetype/dejavu/\(name)",
                    "\(root)/truetype/liberation/\(name)",
                    "\(root)/TTF/\(name)",
                ] where FilePath.exists(candidate) {
                    return candidate
                }
            }
        }
        return nil
    }

    /// A fallback chain for a *monospace* primary, in the order it should be
    /// consulted. Names faces; `useFallbacks` attaches it and loading happens
    /// on the first character that needs one.
    ///
    /// An app that loads its own face gets no chain: `FontStore` builds one
    /// for the UI face and nothing built one for anybody else, so LavaTerm
    /// drew tofu for every character outside its terminal face. That face is
    /// chosen for column alignment, which is exactly the property that makes
    /// it narrow — JetBrains Mono Nerd Font has 11,792 codepoints and not one
    /// of them is braille, so every spinner frame in Claude Code was a box,
    /// along with the ✻ ✽ ✢ ⏺ ⎿ ⧉ it prints on most lines.
    ///
    /// Broadest fixed-width face first: a substituted glyph brings its own
    /// advance, and a monospace donor keeps the column grid closer to intact
    /// than a proportional one. `NotoSansSymbols2` ships with LavaUI, so the
    /// braille and dingbat holes close even on a machine with nothing else.
    ///
    /// Deliberately absent: `NotoColorEmoji`, a CBDT colour-bitmap font the R8
    /// glyph atlas cannot store. Emoji stay tofu until the atlas grows a
    /// colour path, and the missing-glyph warning says so.
    public static func monospaceFallbacks(
        assetsRoot: String? = LavaResources.root,
        pixelSize: Float = 16
    ) -> [FontFallback] {
        // Alternatives within a group, not a chain each: first hit wins.
        let mono = [
            "/usr/share/fonts/TTF/IosevkaNerdFontMono-Regular.ttf",
            "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
            "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
            "/usr/share/fonts/noto/NotoSansMono-Regular.ttf",
            "/usr/share/fonts/truetype/noto/NotoSansMono-Regular.ttf",
            "/usr/share/fonts/TTF/NotoSansMono-Regular.ttf",
            // macOS. DejaVu Sans Mono's sibling, with most of its coverage.
            "/System/Library/Fonts/Menlo.ttc",
        ]
        // Unverified on this machine — nothing here draws CJK at all, so
        // installing one of these is the whole fix for that half.
        let cjk = [
            "/usr/share/fonts/noto-cjk/NotoSansMonoCJKsc-Regular.otf",
            "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
            "/usr/share/fonts/opentype/noto-cjk/NotoSansCJK-Regular.ttc",
            "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
            "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
            "/System/Library/Fonts/Hiragino Sans GB.ttc",
        ]

        // Existence, not loadability: opening these is what this function
        // exists to avoid, and a file that exists but will not load is
        // skipped when the chain reaches it (see `fallbackFace`).
        func firstOf(_ paths: [String]) -> String? {
            paths.first { FilePath.exists($0) }
        }

        var chain: [String] = []
        if let path = firstOf(mono) { chain.append(path) }
        if let path = symbolsPath(assetsRoot: assetsRoot) { chain.append(path) }
        if let path = systemFallbackPath() { chain.append(path) }
        if let path = firstOf(cjk) { chain.append(path) }
        return chain.map { FontFallback(path: $0, pixelSize: pixelSize) }
    }

    private static func loadFirstExisting(
        pixelSize: Float,
        relativeTo assetsRoot: String,
        names: [String]
    ) -> UIFont? {
        let root = assetsRoot
        for name in names {
            let candidates = [
                FilePath.join(root, "fonts", name),
                FilePath.join(root, "assets", "fonts", name),
                FilePath.join(root, "assets", name),
                FilePath.join(root, name),
            ]
            for p in candidates {
                if FilePath.exists(p),
                   let font = UIFont(path: p, pixelSize: pixelSize)
                {
                    return font
                }
            }
        }
        return nil
    }

    /// The size of `text` shaped on a single line, in pixels.
    public func measure(_ text: String) -> (width: Float, height: Float) {
        let m = raw.measure(std.string(text))
        return (m.width, m.height)
    }

    /// `mode`: 0=Undefined, 1=Exactly, 2=AtMost (YGMeasureMode).
    public func measure(_ text: String, availWidth: Float, mode: Int) -> (width: Float, height: Float) {
        let m = raw.measure(std.string(text), availWidth, Int32(mode))
        return (m.width, m.height)
    }

    /// Faces consulted, in order, for characters this one cannot draw.
    ///
    /// No single face is enough. The packed OpenSans is a Latin subset (883
    /// glyphs — no arrows, no geometric shapes, no ⚠), and even DejaVu at ~6000
    /// lacks U+23F8. Picking a "better" primary only moves the holes, so the
    /// fix has to be a chain. Set by `FontStore`; empty is fine and means the
    /// old behaviour.
    public internal(set) var fallbacks: [UIFont] = []

    /// The rest of the chain, still unloaded — see `FontFallback`. Faces move
    /// from here into `fallbacks` one at a time, only as far as a character
    /// actually forces.
    private var pendingFallbacks: [FontFallback] = []

    /// Where a lazily loaded fallback registers itself. Weak because the font
    /// outlives nothing and the editor owns the process: a strong reference
    /// here would be a cycle through `FontStore`'s statics.
    private weak var fallbackEditor: Editor?

    /// Snap substituted glyphs onto a fixed advance, for a caller drawing on a
    /// character grid.
    ///
    /// A terminal emits a whole run of cells as one `DrawList.text` and trusts
    /// the face's advance to keep the columns. A fallback glyph does not have
    /// that advance — Iosevka is a 0.5em face and JetBrains Mono a 0.6em one,
    /// so every substituted character pulled the rest of the line 1.5px left
    /// at 15px. One symbol in a line is invisible; a run of twenty braille
    /// cells ended 30px short of where the row above it ended.
    ///
    /// Set to the cell width and each substituted glyph is rounded to a whole
    /// number of cells — never zero — and centred in them. Rounding rather
    /// than clamping is what keeps a double-width glyph two cells wide.
    /// `nil`, the default, leaves shaping alone, which is right for
    /// proportional text.
    public var cellAdvance: Float?

    /// Point this face at `chain` for characters it cannot draw.
    ///
    /// Nothing is read here. Each entry is loaded and registered by
    /// `fallbackFace` when a character reaches it, which for most runs is
    /// never — see `FontFallback` for what that saves.
    ///
    /// The editor is taken here rather than at load time because registration
    /// and use have to stay together: a substituted glyph carries its own face
    /// id into the draw list, and an unregistered face has id 0 — which
    /// resolves to the *primary* and draws whatever glyph happens to sit at
    /// that index. Handing over the editor once is what lets `fallbackFace`
    /// refuse to hand out a face it could not register.
    public func useFallbacks(_ chain: [FontFallback], into editor: Editor?) {
        pendingFallbacks = chain
        fallbackEditor = editor
        fallbacks.removeAll()
    }

    /// Gives a derived face the source's full fallback chain at the new size.
    /// The faces already loaded are the head of that chain. Keep its unloaded
    /// tail too, since a glyph may first be drawn after zooming.
    public func useFallbacks(from source: UIFont, into editor: Editor?) {
        let loaded = source.fallbacks.map { FontFallback(path: $0.path, pixelSize: pixelSize) }
        let pending = source.pendingFallbacks.map { FontFallback(path: $0.path, pixelSize: pixelSize) }
        useFallbacks(loaded + pending, into: editor)
    }

    /// The `index`-th fallback, loading and registering as far down the chain
    /// as `index` reaches. Nil once the chain is exhausted.
    ///
    /// Entries that will not load, or will not register, are dropped rather
    /// than kept as holes: the chain is a preference order, and a face that
    /// cannot draw anything is not a preference. Dropping one shifts the rest
    /// up, which is why this loops rather than indexing `pendingFallbacks`.
    private func fallbackFace(at index: Int) -> UIFont? {
        while fallbacks.count <= index {
            guard !pendingFallbacks.isEmpty else { return nil }
            let spec = pendingFallbacks.removeFirst()
            guard let face = UIFont(path: spec.path, pixelSize: spec.pixelSize)
            else { continue }
            if let editor = fallbackEditor {
                guard face.registerWithEngine(editor) else { continue }
            }
            fallbacks.append(face)
        }
        return fallbacks[index]
    }

    /// Shaped run for one line, cached per string. Positions are relative to
    /// the run origin (pen at the baseline); the caller offsets them.
    ///
    /// This is what the draw list paints, and the renderer never calls
    /// HarfBuzz itself. `measure` is C++ `Font::measure` over this face alone,
    /// so a run carrying characters this face lacks is wider here — see
    /// `shapeWithFallbacks`. `TextLayoutCache` takes the wider of the two, so
    /// a text's box is what this draws.
    public func shape(_ text: String) -> [ShapedGlyph] {
        if let hit = shapeCache[text] {
            PerfCounters.textShapeHits &+= 1
            return hit
        }
        PerfCounters.textShapes &+= 1
        let glyphs = shapeWithTabs(text)
        // Bounded, because this cache is keyed by line text and used to grow
        // without limit: every distinct line ever shaped stayed in it forever.
        // Scrolling a 166,636-line Android log put an entry per line here and
        // took the process past 9 GB. The live working set is the visible
        // window — tens of lines — so a cap in the low thousands never evicts
        // anything still on screen, and dropping the whole table beats
        // maintaining LRU metadata for an eviction that almost never fires.
        if shapeCache.count >= Self.shapeCacheLimit {
            shapeCache.removeAll(keepingCapacity: true)
        }
        shapeCache[text] = glyphs
        return glyphs
    }

    private static let shapeCacheLimit = 4096

    func cachedRun(_ text: String) -> ShapedRun? { runCache[text] }

    /// A run's tables are some 28 bytes a character; a minified file's one
    /// line is megabytes, and is rebuilt rather than kept.
    func remember(_ run: ShapedRun) -> ShapedRun {
        guard run.text.utf8.count <= 65_536 else { return run }
        if runCache.count >= Self.shapeCacheLimit { runCache.removeAll(keepingCapacity: true) }
        runCache[run.text] = run
        return run
    }

    /// Raw shaping against this face alone. `glyphId == 0` is HarfBuzz's
    /// `.notdef` — the character is not in this face's cmap, and rendering it
    /// draws a tofu box.
    private func shapeDirect(_ text: String) -> [canvas.PositionedGlyph] {
        let n = Int(raw.prepareShape(std.string(text)))
        var glyphs = [canvas.PositionedGlyph](
            repeating: canvas.PositionedGlyph(), count: max(n, 0)
        )
        if n > 0 {
            let written = glyphs.withUnsafeMutableBufferPointer {
                Int(raw.copyShapedGlyphs($0.baseAddress, Int32(n)))
            }
            if written < n { glyphs.removeLast(n - written) }
        }
        return glyphs
    }

    /// Shapes with this face, then re-shapes any `.notdef` stretch with the
    /// first fallback that can actually draw it.
    ///
    /// Substitution happens per *cluster range*, not per glyph: HarfBuzz's
    /// cluster is a byte offset into the source, so a failed run maps back to
    /// real substring boundaries. Re-shaping that substring separately is the
    /// same trade the word-wrapper already makes (`wrapLinesImpl` shapes each
    /// word alone) — no cross-run kerning, which does not exist across a
    /// script change anyway.
    ///
    /// The common case costs one extra scan of the glyph array and nothing
    /// else: text that shapes cleanly never touches the fallback path.
    /// Default tab width for fonts loaded without a per-instance override.
    ///
    /// `nonisolated(unsafe)` for the same reason the bridges in
    /// `WindowControls` are: set once at startup, read from the main thread
    /// thereafter.
    nonisolated(unsafe) public static var tabColumns = 4

    /// Space advance for this face, for sizing a tab. Measured once — it is a
    /// property of the face, and asking HarfBuzz per tab would shape a space
    /// for every indent level on every line.
    private var spaceMetrics: (glyphId: UInt32, advance: Float) {
        if let cached = spaceMetricsCache { return cached }
        let shaped = shapeDirect(" ")
        let measured = shaped.first.map { (glyphId: $0.glyphId, advance: $0.advance) }
            ?? (glyphId: UInt32(0), advance: pixelSize / 2)
        spaceMetricsCache = measured
        return measured
    }

    /// Shapes `text` with tab characters given a width instead of a glyph.
    ///
    /// A tab is in no font's cmap, so HarfBuzz returns `.notdef` for it, every
    /// fallback face returns `.notdef` too, and the line draws a tofu box per
    /// indent level. A tab-indented file — a Makefile, Go, plenty of C — was
    /// unreadable.
    ///
    /// The width is a **constant** number of spaces, not the distance to the
    /// next tab stop. A stop would be prettier for a tab in the middle of a
    /// line, and it is not available: the draw list shapes each syntax-coloured
    /// segment of a line on its own (see `DrawList.emitCodeLine`), and `text()`
    /// positions glyphs from the run it shaped, which always starts its pen at
    /// zero. An advance that depended on where the run began would put the
    /// drawn glyphs somewhere the caret arithmetic does not agree with — and
    /// drawing and measurement agreeing by construction is the invariant this
    /// whole file exists to hold.
    ///
    /// It costs nothing where tabs are actually used. Leading indentation
    /// starts at column zero, where a constant width and a tab stop are the
    /// same number; only a tab used to align something mid-line differs, and
    /// there the two disagree about a case no editor here can render correctly
    /// anyway.
    ///
    /// The glyph drawn is a space, so it is invisible and its id is real —
    /// `.notdef` is what was being drawn before.
    private func shapeWithTabs(_ text: String) -> [ShapedGlyph] {
        guard text.utf8.contains(0x09) else { return shapeWithFallbacks(text) }

        let space = spaceMetrics
        let advance = space.advance * Float(effectiveTabColumns)
        var result: [ShapedGlyph] = []
        var byteBase = 0
        var pen: Float = 0

        // `omittingEmptySubsequences: false` so consecutive tabs — which is
        // what a second indent level looks like — keep their empty piece and
        // stay one tab apart.
        let pieces = text.split(separator: "\t", omittingEmptySubsequences: false)
        for (index, piece) in pieces.enumerated() {
            if !piece.isEmpty {
                // `shapeWithFallbacks` has already laid its own pen out, so
                // every `x` is absolute within the piece. Shifting them all by
                // where the piece starts is the whole splice — advancing the
                // pen inside this loop as well would add each glyph's advance
                // a second time, and spread the piece out one glyph at a time.
                let base = pen
                let glyphs = shapeWithFallbacks(String(piece))
                for var glyph in glyphs {
                    glyph.cluster &+= UInt32(byteBase)
                    glyph.x += base
                    result.append(glyph)
                }
                pen = base + glyphs.reduce(0) { $0 + $1.advance }
                byteBase += piece.utf8.count
            }
            // A tab follows every piece but the last.
            guard index + 1 < pieces.count else { continue }
            result.append(
                ShapedGlyph(
                    glyphId: space.glyphId, cluster: UInt32(byteBase),
                    x: pen, y: 0, advance: advance, fontId: engineId
                )
            )
            byteBase += 1
            pen += advance
        }
        return result
    }

    private func shapeWithFallbacks(_ text: String) -> [ShapedGlyph] {
        let primary = shapeDirect(text)
        guard primary.contains(where: { $0.glyphId == 0 }) else {
            return primary.map { ShapedGlyph($0, fontId: engineId) }
        }

        let bytes = Array(text.utf8)
        var result: [ShapedGlyph] = []
        result.reserveCapacity(primary.count)

        // `Font::shape` reports `x` as pen position *plus* the GPOS offset, and
        // substitution changes every pen position after the first replaced
        // glyph. Only the offset survives a splice, so recover it here by
        // subtracting each glyph's own pen, and rebuild the pen at the end.
        // Skipping this draws the run on top of itself.
        var pens = [Float](repeating: 0, count: primary.count)
        var runningPen: Float = 0
        for k in primary.indices {
            pens[k] = runningPen
            runningPen += primary[k].advance
        }
        func kept(_ k: Int) -> ShapedGlyph {
            var glyph = ShapedGlyph(primary[k], fontId: engineId)
            glyph.x = primary[k].x - pens[k]
            return glyph
        }

        var index = 0
        while index < primary.count {
            guard primary[index].glyphId == 0 else {
                result.append(kept(index))
                index += 1
                continue
            }
            // Extend over the whole run of missing glyphs, so a word in an
            // unsupported script is handed to the fallback in one piece rather
            // than character by character.
            var end = index
            while end < primary.count, primary[end].glyphId == 0 { end += 1 }
            let lower = Int(primary[index].cluster)
            let upper = end < primary.count ? Int(primary[end].cluster) : bytes.count
            let piece = Self.substring(bytes, lower, upper)

            if let replacement = substitute(piece, base: lower), !replacement.isEmpty {
                result.append(contentsOf: replacement)
            } else {
                Self.reportMissingGlyphs(in: piece, face: self)
                // Keep the .notdef boxes: dropping them would silently shorten
                // the line and desync every caret offset after it.
                for k in index..<end { result.append(kept(k)) }
            }
            index = end
        }

        // Every `x` is now a bare GPOS offset; lay the runs out end to end.
        var penX: Float = 0
        for i in result.indices {
            result[i].x += penX
            penX += result[i].advance
        }
        return result
    }

    /// First fallback that draws `piece` in full.
    ///
    /// `base` is the piece's byte offset in the parent string. Clusters come
    /// back relative to `piece`, and every caret and hit-test in `ShapedRun`
    /// reads clusters as offsets into the *line* — so without rebasing, a
    /// single substituted glyph would send every click after it to the wrong
    /// character.
    private func substitute(_ piece: String, base: Int) -> [ShapedGlyph]? {
        guard !piece.isEmpty else { return nil }
        // Through `fallbackFace` rather than over `fallbacks`, so the chain is
        // only loaded as deep as this character forces it to be. The last
        // entry is usually a CJK collection nothing here ever asks for.
        var index = 0
        while let face = fallbackFace(at: index) {
            index += 1
            let shaped = face.shapeDirect(piece)
            guard !shaped.isEmpty, !shaped.contains(where: { $0.glyphId == 0 }) else { continue }
            // GPOS offsets only, matching what the caller splices — the pen is
            // rebuilt across the whole line once every run is chosen.
            var pen: Float = 0
            return shaped.map { glyph in
                var out = ShapedGlyph(glyph, fontId: face.engineId)
                out.cluster = UInt32(base + Int(glyph.cluster))
                out.x = glyph.x - pen
                pen += glyph.advance
                if let cell = cellAdvance, cell > 0 {
                    let cells = max(1, (out.advance / cell).rounded())
                    let snapped = cells * cell
                    out.x += (snapped - out.advance) / 2
                    out.advance = snapped
                }
                return out
            }
        }
        return nil
    }

    private static func substring(_ bytes: [UInt8], _ lower: Int, _ upper: Int) -> String {
        let lo = max(0, min(lower, bytes.count))
        let hi = max(lo, min(upper, bytes.count))
        return String(decoding: bytes[lo..<hi], as: UTF8.self)
    }

    /// Loud in debug, because tofu is otherwise only ever found by eye. Two
    /// separate boxes shipped in this codebase before anyone noticed — an
    /// `Expand` chevron drawn on every open disclosure in every app, and a
    /// warning sign in an error banner.
    nonisolated(unsafe) private static var reportedMissing: Set<UInt32> = []

    private static func reportMissingGlyphs(in piece: String, face: UIFont) {
        guard missingGlyphWarnings else { return }
        for scalar in piece.unicodeScalars where reportedMissing.insert(scalar.value).inserted {
            let hex = "U+" + NumberFormat.hex(scalar.value, width: 4)
            let name = FilePath.lastComponent(face.path)
            let message = "LavaUI: no glyph for \(hex) '\(scalar)' in \(name) "
                + "or any fallback — it will draw as a tofu box\n"
            StandardError.write(message)
        }
    }

    /// Set `LAVAUI_FONT_WARNINGS=0` to silence.
    nonisolated(unsafe) public static var missingGlyphWarnings =
        ProcessEnvironment.value("LAVAUI_FONT_WARNINGS") != "0"

    /// Registers this face with whoever owns the glyph atlas and records the
    /// returned id. Must happen before any glyph from this face reaches the
    /// draw list — otherwise the renderer resolves its ids against the wrong
    /// face.
    ///
    /// Through `editor.resources` rather than the editor itself, because the
    /// atlas is not always here: under a shared renderer the id has to be the
    /// compositor's, and a locally-invented one indexes a face that process
    /// never loaded. See `GPUResourceHost`.
    @discardableResult
    public func registerWithEngine(_ editor: Editor) -> Bool {
        registrationAttempted = true
        guard let id = editor.resources.registerFont(
            path: path, pixelSize26_6: pixelSize26_6,
            faceIndex: faceIndex, rasterFlags: raster.raw
        ) else {
            StandardError.write("UIFont: engine registerFont failed for \(path)\n")
            return false
        }
        let changed = !engineRegistered || engineId != id
        engineId = id
        engineRegistered = true
        // Any run shaped before registration stamped `fontId = 0`; drop the
        // cache so subsequent draws carry the real id.
        if changed { clearShapeCache() }
        return true
    }

    /// Registers this face lazily if it has not been registered yet.
    ///
    /// Called by `DrawList` right before shaping so an app that loads a face
    /// and forgets `registerWithEngine` cannot silently emit `fontId = 0`
    /// (which resolves its glyph ids against whatever unrelated face holds
    /// slot 0 in the compositor's atlas).
    @discardableResult
    public func ensureRegistered(with editor: Editor) -> Bool {
        if registrationAttempted { return engineRegistered }
        return registerWithEngine(editor)
    }

    /// Drops cached shaped runs. Call if the cache grows unbounded; entries
    /// are keyed by string only, since a `UIFont` is one face at one size.
    public func clearShapeCache() {
        shapeCache.removeAll(keepingCapacity: true)
        runCache.removeAll(keepingCapacity: true)
        ellipsisCache.removeAll(keepingCapacity: true)
    }

    /// Lines matching `measure(..., AtMost/Exactly)` wrap breaks.
    public func wrapLines(_ text: String, availWidth: Float) -> [String] {
        let n = Int(raw.prepareWrap(std.string(text), availWidth))
        var lines: [String] = []
        lines.reserveCapacity(max(n, 1))
        var buf = [CChar](repeating: 0, count: 1024)
        for i in 0..<n {
            if raw.wrapLineAt(Int32(i), &buf, Int32(buf.count)) {
                let len = buf.firstIndex(of: 0) ?? buf.endIndex
                let bytes = buf[..<len].map { UInt8(bitPattern: $0) }
                lines.append(String(decoding: bytes, as: UTF8.self))
            }
        }
        if lines.isEmpty { lines = [""] }
        return lines
    }

    /// Adds an ellipsis while keeping the visible line within `availWidth`.
    ///
    /// Memoised, because the answer is asked for far more often than it
    /// changes: the draw list re-derives it on every frame for a label whose
    /// layout never measured it, and each derivation walks the string one
    /// grapheme cluster at a time. The individual shaped widths were already
    /// cached, so a single step was cheap — but it was still a whole walk
    /// per label per frame, for a result that only moves when the text or the
    /// box does.
    func ellipsized(_ text: String, availWidth: Float) -> String {
        let key = EllipsisKey(text: text, widthQ: Int((availWidth * 2).rounded()))
        if let hit = ellipsisCache[key] { return hit }
        let result = trimmedToWidth(text, availWidth: availWidth)
        // Bounded exactly as `shapeCache` is, and for the same reason: the key
        // is arbitrary line text, so a view scrolling past thousands of
        // distinct labels would otherwise grow this without limit.
        if ellipsisCache.count >= Self.ellipsisCacheLimit {
            ellipsisCache.removeAll(keepingCapacity: true)
        }
        ellipsisCache[key] = result
        return result
    }

    /// The longest prefix that fits with "…" after it, trailing spaces
    /// dropped — the answer `ellipsizedOneByOne` gives, found differently.
    ///
    /// That one shaped every candidate, one character shorter each time: a
    /// whole HarfBuzz pass and grapheme table per character removed, so a
    /// name cut in half cost as many shapes as it had characters. The cache
    /// above cannot help while a divider is being dragged, because the width
    /// is in its key — and measured in LavaExplorer, this loop was 80% of
    /// layout during such a drag. So the cut is read off the full text's own
    /// advances instead, and shaping only confirms it: a candidate's real
    /// width can differ from the sum (kerning across the cut, a ligature it
    /// breaks), so a couple past the estimate are tried first and anything
    /// over is stepped down from, exactly as before.
    private func trimmedToWidth(_ text: String, availWidth: Float) -> String {
        let suffix = "…"
        // A text that fits is not shortened. Returning it with "…" appended,
        // as this once did, printed a whole name and then claimed it was cut.
        guard advanceWidth(text) > availWidth else { return text }
        let base = text.trimmingSpaces()
        let characters = Array(base)
        let advances = shapedRun(base).characterAdvances
        guard !characters.isEmpty, advances.count == characters.count else {
            return ellipsizedOneByOne(text, availWidth: availWidth)
        }
        let room = availWidth - advanceWidth(suffix)
        // The first candidate is one character short, as it always was.
        var k = characters.count - 1
        var width = advances[..<k].reduce(0, +)
        while k > 0, width > room {
            k -= 1
            width -= advances[k]
        }
        k = min(characters.count - 1, k + 2)
        while k > 0 {
            let result = String(characters[..<k]).trimmingSpaces() + suffix
            if advanceWidth(result) <= availWidth { return result }
            k -= 1
        }
        return suffix
    }

    /// The reference: try every prefix, longest first. Kept for the rare
    /// text whose characters and advances do not line up, and as what the
    /// fast path is tested against.
    func ellipsizedOneByOne(_ text: String, availWidth: Float) -> String {
        let suffix = "…"
        guard advanceWidth(text) > availWidth else { return text }
        var candidate = text.trimmingSpaces()
        while !candidate.isEmpty {
            candidate.removeLast()
            let result = candidate.trimmingSpaces() + suffix
            if advanceWidth(result) <= availWidth { return result }
        }
        return suffix
    }

    /// `shapedRun(text).width` without the grapheme table nothing here reads.
    private func advanceWidth(_ text: String) -> Float {
        shape(text).reduce(0) { $0 + $1.advance }
    }

    /// Uncached `trimmedToWidth`, for tests.
    func ellipsizedUncached(_ text: String, availWidth: Float) -> String {
        trimmedToWidth(text, availWidth: availWidth)
    }
}

// MARK: - Discrete content scale (library-facing)

/// Discrete UI text scale — bitmap fonts re-raster at fixed pixel sizes so
/// Yoga measure and FreeType glyphs stay pixel-aligned (no GPU scale of
/// atlas coverage).
///
/// Intended as a reusable policy object for a future declarative-UI package:
/// apps bind shortcuts to `zoomIn` / `zoomOut`; layout hosts re-run after
/// `FontStore.apply`.
public struct ContentScale: Equatable, Sendable {
    /// Multipliers of the bootstrap base size (e.g. 16 → 12…32).
    public static let defaultMultipliers: [Float] = [0.75, 1.0, 1.25, 1.5, 1.75, 2.0]

    /// The zoom steps, as multipliers of `basePixelSize`, smallest first.
    public let multipliers: [Float]
    /// Index into `multipliers` (clamped).
    public private(set) var index: Int
    /// Face size at multiplier 1.0.
    public let basePixelSize: Float

    /// Creates a scale.
    /// - Parameters:
    /// - basePixelSize: The face size at multiplier 1.
    /// - multipliers: The zoom steps, smallest first.
    /// - index: The starting step, clamped; `nil` starts at the 1.0 step, or the middle one if there is none.
    public init(
        basePixelSize: Float = 16,
        multipliers: [Float] = ContentScale.defaultMultipliers,
        index: Int? = nil
    ) {
        self.basePixelSize = max(1, basePixelSize)
        let m = multipliers.isEmpty ? ContentScale.defaultMultipliers : multipliers
        self.multipliers = m
        if let index {
            self.index = min(max(0, index), m.count - 1)
        } else {
            // Prefer exact 1.0 step when present.
            self.index = m.firstIndex(where: { abs($0 - 1) < 0.001 }) ?? (m.count / 2)
        }
    }

    /// The active step's multiplier.
    public var multiplier: Float { multipliers[index] }

    /// Integer FT pixel size for the active step (min 1).
    public var pixelSize: Float {
        max(1, (basePixelSize * multiplier).rounded())
    }

    /// Whether there is a larger step.
    public var canZoomIn: Bool { index < multipliers.count - 1 }
    /// Whether there is a smaller step.
    public var canZoomOut: Bool { index > 0 }

    /// Moves one step larger. Returns `false` at the largest step.
    @discardableResult
    public mutating func zoomIn() -> Bool {
        guard canZoomIn else { return false }
        index += 1
        return true
    }

    /// Moves one step smaller. Returns `false` at the smallest step.
    @discardableResult
    public mutating func zoomOut() -> Bool {
        guard canZoomOut else { return false }
        index -= 1
        return true
    }

    /// Returns to the 1.0 step (or the first, if there is none). Returns `false`
    /// if it was already there.
    @discardableResult
    public mutating func reset() -> Bool {
        let one = multipliers.firstIndex(where: { abs($0 - 1) < 0.001 }) ?? 0
        guard index != one else { return false }
        index = one
        return true
    }
}

/// A fallback face named rather than loaded.
///
/// The chain a primary consults is spelled as file paths because loading one
/// is the expensive part of starting up, and most of it is never needed:
/// opening a face reads the whole file and hashes it for its content
/// address, which for the two faces a terminal wants — a 12 MiB Nerd Font
/// and a 19 MiB CJK collection — was ~250 ms spent twice, once in the client
/// to shape with and once in the compositor to rasterize with, before the
/// window existed. A shell prompt needs none of it.
///
/// So the chain is names, and `UIFont.fallbackFace` turns one into a face the
/// first time a character misses everything ahead of it. A terminal that
/// never prints braille never loads Iosevka; one that never prints Chinese
/// never loads Noto CJK.
public struct FontFallback: Sendable, Equatable {
    /// The font file.
    public let path: String
    /// The size to load it at, in pixels.
    public let pixelSize: Float

    /// Names a fallback face; nothing is read until a character needs it.
    public init(path: String, pixelSize: Float) {
        self.path = path
        self.pixelSize = pixelSize
    }

    /// Just the file name, for logs.
    public var name: String { FilePath.lastComponent(path) }
}

/// Default UI font when `Text` does not specify one.
///
/// **Swift owns font policy** (face + discrete pixel size). The same
/// `(path, pixelSize)` is registered with the engine so measure and draw
/// share one FreeType face. C++ never picks a default.
///
/// Scale changes re-load/register a face, clear layout caches, and require
/// the app to re-`setRoot` + Yoga (library: call `apply` then dirty layout).
public enum FontStore {
    /// App-wide default face — UI thread only. `Environment.current.font`
    /// falls through to this wherever no `.font(_:)` override is in scope.
    nonisolated(unsafe) public static var `default`: UIFont?

    /// Symbol face for media / geometric glyphs (▶ ⏸ …). Prefer this over
    /// `default` for icon labels; OpenSans does not cover those codepoints.
    nonisolated(unsafe) public static var symbols: UIFont?

    /// Active discrete scale (library state).
    nonisolated(unsafe) public static var scale = ContentScale()

    /// Assets root last used by `bootstrap` / `apply` (needed to reload sizes).
    nonisolated(unsafe) public static var assetsRoot: String?

    /// Broad-coverage system face used as the last fallback tier, when the
    /// machine has one. Never the primary — see `loadSystemFallback`.
    nonisolated(unsafe) public static var system: UIFont?

    /// Bumped whenever the active face changes size, so the run loop knows the
    /// text measurements Yoga cached are stale.
    ///
    /// A counter rather than a callback because the fix has to work for *any*
    /// caller. Invalidating text metrics needs the `LayoutHost`, which only
    /// `LavaApp.run` has — so before this, the one key handler that knew to
    /// call `host.invalidateTextMetrics()` was the only place zoom worked
    /// correctly. A menu item, a button, or an agent script calling
    /// `zoomIn(into:)` changed the font and left the layout measured for the
    /// old one.
    nonisolated(unsafe) public private(set) static var metricsGeneration: UInt64 = 0

    /// Faces already loaded for this process, keyed by rounded pixel size.
    nonisolated(unsafe) private static var faceCache: [Int: UIFont] = [:]
    nonisolated(unsafe) private static var symbolsCache: [Int: UIFont] = [:]
    nonisolated(unsafe) private static var systemCache: [Int: UIFont] = [:]
    nonisolated(unsafe) private static var derivedCache: [String: UIFont] = [:]
    nonisolated(unsafe) private static weak var activeEditor: Editor?

    /// Returns a cached face derived from `base` at `pixelSize`, registered
    /// with the active engine when one is attached. Falls back to `base` if
    /// loading or registration fails (or when no engine is active, e.g. tests).
    public static func derived(from base: UIFont, pixelSize: Float) -> UIFont {
        let clamped = max(8, min(96, pixelSize.rounded()))
        if abs(clamped - base.pixelSize.rounded()) < 0.5 { return base }
        let key = "\(base.path)#\(base.faceIndex)@\(Int(clamped)):\(base.raster.raw)"
        if let cached = derivedCache[key] { return cached }
        guard let editor = activeEditor,
              let face = UIFont(
                path: base.path, pixelSize: clamped,
                faceIndex: base.faceIndex, raster: base.raster
              ),
              face.registerWithEngine(editor)
        else { return base }
        face.useFallbacks(from: base, into: editor)
        derivedCache[key] = face
        return face
    }

    /// Back-compat alias.
    nonisolated(unsafe) public static var ui: UIFont? {
        get { `default` }
        set { `default` = newValue }
    }

    /// Load default + symbols faces under `assetsRoot` and register with the engine.
    @discardableResult
    public static func bootstrap(
        assetsRoot: String,
        pixelSize: Float = 16,
        into editor: Editor? = nil
    ) -> UIFont? {
        self.assetsRoot = assetsRoot
        scale = ContentScale(basePixelSize: pixelSize)
        return apply(scale: scale, into: editor)
    }

    /// Install `scale`'s pixel size as `FontStore.default`, register with the
    /// engine, and drop measure/shape caches that referenced the old size.
    /// Also reloads `symbols` at the same pixel size.
    /// Returns the new default face, or nil on load failure (keeps previous).
    @discardableResult
    public static func apply(scale newScale: ContentScale, into editor: Editor?) -> UIFont? {
        if let editor { activeEditor = editor }
        scale = newScale
        let px = newScale.pixelSize
        let key = Int(px.rounded())

        let font: UIFont?
        if let cached = faceCache[key] {
            font = cached
        } else if let root = assetsRoot, let loaded = UIFont.loadUI(assetsRoot: root, pixelSize: px) {
            faceCache[key] = loaded
            font = loaded
        } else if let path = `default`?.path, let loaded = UIFont(path: path, pixelSize: px) {
            faceCache[key] = loaded
            font = loaded
        } else {
            font = nil
        }

        // Symbols face (Noto Sans Symbols 2 preferred) — independent of UI success.
        if let cached = symbolsCache[key] {
            symbols = cached
        } else if let loaded = UIFont.loadSymbols(assetsRoot: assetsRoot, pixelSize: px) {
            symbolsCache[key] = loaded
            symbols = loaded
        } else if let path = symbols?.path, let loaded = UIFont(path: path, pixelSize: px) {
            symbolsCache[key] = loaded
            symbols = loaded
        }

        if let editor, let symbols {
            symbols.registerWithEngine(editor)
        }

        // Broad-coverage system face, if the machine has one.
        if let cached = systemCache[key] {
            system = cached
        } else if let loaded = UIFont.loadSystemFallback(pixelSize: px) {
            systemCache[key] = loaded
            system = loaded
        }
        if let editor, let system {
            system.registerWithEngine(editor)
        }

        guard let font else { return nil }

        if let editor {
            font.registerWithEngine(editor)
        }

        // Order matters: the symbol face is curated for the icons this
        // codebase draws, the system face is the broad net behind it. Both
        // must already be registered — a fallback glyph carries its own face
        // id into the draw list, and an unregistered face has id 0.
        font.fallbacks = [symbols, system].compactMap { $0 }
        `default` = font
        // Old size's shape cache dies with the old UIFont when unreferenced;
        // shared measure cache keys include font identity — clear to free RAM.
        TextLayoutCache.shared.clear()
        metricsGeneration &+= 1
        return font
    }

    /// Step up one discrete size. `true` if the scale (and face) changed.
    @discardableResult
    public static func zoomIn(into editor: Editor?) -> Bool {
        var s = scale
        guard s.zoomIn() else { return false }
        return apply(scale: s, into: editor) != nil
    }

    /// Step down one discrete size. `true` if the scale (and face) changed.
    @discardableResult
    public static func zoomOut(into editor: Editor?) -> Bool {
        var s = scale
        guard s.zoomOut() else { return false }
        return apply(scale: s, into: editor) != nil
    }

    /// Return to multiplier 1.0. `true` if the scale (and face) changed.
    @discardableResult
    public static func resetScale(into editor: Editor?) -> Bool {
        var s = scale
        guard s.reset() else { return false }
        return apply(scale: s, into: editor) != nil
    }
}

// MARK: - Shape / metrics cache

/// Keyed on (text, font, quantized width, mode). Yoga measure is chatty;
/// this is the main Phase 4 perf lever.
public final class TextLayoutCache: @unchecked Sendable {
    /// The cache text layout goes through.
    public static let shared = TextLayoutCache()

    /// What a cached layout is looked up by: the text, the font's `identity`,
    /// the available width and the Yoga measure mode.
    public struct Key: Hashable {
        var text: String
        var fontId: String
        /// availWidth snapped to 0.5px (or -1 for undefined).
        var widthQ: Int
        var mode: Int
    }

    /// A measured text layout.
    public struct Entry {
        /// Width of the widest line, in pixels.
        public var width: Float
        /// Total height of the lines, in pixels.
        public var height: Float
        /// The text broken into the lines it lays out as.
        public var lines: [String]
    }

    private var map: [Key: Entry] = [:]
    /// Bounded as `UIFont.shapeCache` is, and for the same reason: the key is
    /// arbitrary text. Unbounded, a panel printing the focused window's title
    /// kept every title it had ever shown — a terminal's spinner, every
    /// browser tab — at every width it had been measured at: 250 MB of heap
    /// after two days.
    private static let limit = 4096
    /// Lookups answered from the cache since the last `resetStats()`.
    public private(set) var hits: Int = 0
    /// Lookups that had to measure since the last `resetStats()`.
    public private(set) var misses: Int = 0

    /// Zeroes `hits` and `misses`.
    public func resetStats() {
        hits = 0
        misses = 0
    }

    /// Drops every cached layout and zeroes the statistics.
    public func clear() {
        map.removeAll(keepingCapacity: true)
        resetStats()
    }

    /// Fraction of lookups answered from the cache; 1 when there have been none.
    public var hitRate: Double {
        let t = hits + misses
        return t == 0 ? 1 : Double(hits) / Double(t)
    }

    /// Measures and wraps `text`, from the cache when this exact question was
    /// asked before.
    ///
    /// `mode` is the Yoga measure mode: 0 undefined (one line per `\n`,
    /// `availWidth` ignored), 1 exactly and 2 at most (wrap to `availWidth`).
    /// Widths are compared at half-pixel precision.
    public func layout(
        font: UIFont,
        text: String,
        availWidth: Float,
        mode: Int
    ) -> Entry {
        let wq: Int
        if mode == 0 {
            wq = -1
        } else {
            wq = Int((availWidth * 2).rounded())
        }
        let key = Key(text: text, fontId: font.identity, widthQ: wq, mode: mode)
        if let e = map[key] {
            hits += 1
            return e
        }
        misses += 1

        // Within a pixel of the text's own width is the text's own width.
        // Yoga rounds frames to the pixel grid, so a box sized from a frame
        // it read back can be offered a fraction less than it measured — and
        // the wrapper then breaks at the last space, which takes a whole word
        // off the line. A menu plate laid out at its own size grew a row
        // taller that way, past the frost cut for it. The 8pt margin a text
        // used to carry hid this.
        if mode != 0, !text.isEmpty {
            let natural = layout(font: font, text: text, availWidth: 0, mode: 0)
            if natural.width <= availWidth + Self.wrapTolerance {
                store(natural, for: key)
                return natural
            }
        }

        let metrics = font.measure(text, availWidth: availWidth, mode: mode)
        let lines: [String]
        if mode == 0 || text.isEmpty {
            lines = text.isEmpty ? [""] : text.split(separator: "\n", omittingEmptySubsequences: false).map(String.init)
            // measure(undefined) is single-line shaping; explicit \n still multiplies height via wrap.
            if mode == 0 && text.contains("\n") {
                // measure() single-arg ignores \n for width; use AtMost huge width for lines.
                let wrapped = font.wrapLines(text, availWidth: 1e6)
                let entry = Entry(
                    width: Self.drawnWidth(metrics.width, wrapped, font: font),
                    height: font.lineHeight * Float(max(wrapped.count, 1)),
                    lines: wrapped
                )
                store(entry, for: key)
                return entry
            }
        } else {
            lines = font.wrapLines(text, availWidth: availWidth)
        }

        var width = Self.drawnWidth(metrics.width, lines, font: font)
        // A constrained measure reports at most what it was offered, and a
        // fallback glyph is no reason to stop doing that.
        if mode != 0 { width = min(width, max(metrics.width, availWidth)) }
        let entry = Entry(width: width, height: metrics.height, lines: lines)
        store(entry, for: key)
        return entry
    }

    /// The width the lines are drawn at, which is never less than `measured`.
    ///
    /// `Font::measure` sees the primary face alone, and the draw list paints
    /// `shape`, which substitutes fallback faces for what that face lacks —
    /// so "↑↓ move ↵ open" drew 11pt wider than its box. Shaping here costs
    /// nothing extra: `shape` is cached per line, and these are the lines the
    /// draw is about to ask for.
    private static func drawnWidth(_ measured: Float, _ lines: [String], font: UIFont) -> Float {
        var width = measured
        for line in lines where !line.isEmpty {
            width = max(width, font.shapedRun(line).width)
        }
        return width
    }

    /// How far short of a text's natural width a box can be and still be
    /// drawn on the text's natural lines. One pixel: what rounding can take.
    static let wrapTolerance: Float = 1

    private func store(_ entry: Entry, for key: Key) {
        if map.count >= Self.limit {
            map.removeAll(keepingCapacity: true)
        }
        map[key] = entry
    }
}
