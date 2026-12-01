#if os(WASI)
import CLavaUIHost

// The guest's font engine: `canvas.Font` with the methods LavaUI's
// `UIFont` calls, each answered by the editor through `lava_ui_v1` imports.
// LavaUI's Font.swift compiles against this unchanged.

extension canvas {
    public struct PositionedGlyph {
        public var glyphId: UInt32 = 0
        public var cluster: UInt32 = 0
        public var x: Float = 0
        public var y: Float = 0
        public var advance: Float = 0
        public init() {}
    }

    public struct FontMetrics {
        public var width: Float = 0
        public var height: Float = 0
        public var ascent: Float = 0
        public var descent: Float = 0
    }

    /// What `loadFace` returns: natively a `Result`, read with `has_value()`.
    public struct LoadResult {
        let ok: Bool
        public func has_value() -> Bool { ok }
    }

    public struct Font {
        private var handle: Int32 = -1
        private var shaped: [PositionedGlyph] = []
        private var lines: [[UInt8]] = []

        public init() {}

        public mutating func loadFace(_ path: std.string, _ size26_6: UInt32, _ faceIndex: UInt32,
                                      _ raster: UInt32) -> LoadResult {
            var bytes = Array(path.value.utf8)
            handle = bytes.withUnsafeMutableBytes {
                lava_font_load($0.baseAddress, UInt32($0.count), size26_6, faceIndex, raster)
            }
            return LoadResult(ok: handle >= 0)
        }

        public func isLoaded() -> Bool { handle >= 0 }

        /// What identifies the face's bytes: the hash of its file, which only
        /// the host can read.
        public func contentDigest() -> std.string {
            var out = [UInt8](repeating: 0, count: 64)
            let length = out.withUnsafeMutableBytes { lava_font_digest(handle, $0.baseAddress, UInt32($0.count)) }
            guard length >= 0, Int(length) <= out.count else { return std.string("") }
            return std.string(String(decoding: out.prefix(Int(length)), as: UTF8.self))
        }

        public mutating func setFeatures(_ features: std.string) -> Bool {
            var bytes = Array(features.value.utf8)
            return bytes.withUnsafeMutableBytes {
                lava_font_set_features(handle, $0.baseAddress, UInt32($0.count))
            } == 0
        }

        public mutating func setTracking(_ tracking: Float) {
            lava_font_set_tracking(handle, tracking)
        }

        public func measure(_ text: std.string) -> FontMetrics {
            measure(text, 0, 0)
        }

        public func measure(_ text: std.string, _ availWidth: Float, _ mode: Int32) -> FontMetrics {
            var bytes = Array(text.value.utf8)
            var out = [Float](repeating: 0, count: 4)
            bytes.withUnsafeMutableBytes { text in
                out.withUnsafeMutableBufferPointer {
                    lava_font_measure(handle, text.baseAddress, UInt32(text.count), availWidth, mode, $0.baseAddress!)
                }
            }
            return FontMetrics(width: out[0], height: out[1], ascent: out[2], descent: out[3])
        }

        public mutating func prepareShape(_ text: std.string) -> Int32 {
            var bytes = Array(text.value.utf8)
            var capacity = max(bytes.count + 8, 16)
            while true {
                var words = [UInt32](repeating: 0, count: capacity * 5)
                let count = bytes.withUnsafeMutableBytes { text in
                    words.withUnsafeMutableBytes {
                        lava_font_shape(handle, text.baseAddress, UInt32(text.count), $0.baseAddress, Int32(capacity))
                    }
                }
                if count > capacity {
                    capacity = Int(count)
                    continue
                }
                shaped = (0..<max(Int(count), 0)).map { index in
                    var glyph = PositionedGlyph()
                    glyph.glyphId = words[index * 5]
                    glyph.cluster = words[index * 5 + 1]
                    glyph.x = Float(bitPattern: words[index * 5 + 2])
                    glyph.y = Float(bitPattern: words[index * 5 + 3])
                    glyph.advance = Float(bitPattern: words[index * 5 + 4])
                    return glyph
                }
                return Int32(shaped.count)
            }
        }

        public func copyShapedGlyphs(_ out: UnsafeMutablePointer<PositionedGlyph>?, _ count: Int32) -> Int32 {
            guard let out else { return 0 }
            let n = min(Int(count), shaped.count)
            for index in 0..<n { out[index] = shaped[index] }
            return Int32(n)
        }

        public mutating func prepareWrap(_ text: std.string, _ availWidth: Float) -> Int32 {
            var input = Array(text.value.utf8)
            var capacity = input.count + 16
            while true {
                var out = [UInt8](repeating: 0, count: capacity)
                let needed = input.withUnsafeMutableBytes { text in
                    out.withUnsafeMutableBytes {
                        lava_font_wrap(handle, text.baseAddress, UInt32(text.count), availWidth, $0.baseAddress,
                                       UInt32($0.count))
                    }
                }
                guard needed >= 0 else {
                    lines = [[]]
                    return 1
                }
                if Int(needed) > capacity {
                    capacity = Int(needed)
                    continue
                }
                lines = out.prefix(Int(needed)).split(separator: 0, omittingEmptySubsequences: false)
                    .dropLast().map(Array.init)
                if lines.isEmpty { lines = [[]] }
                return Int32(lines.count)
            }
        }

        public func wrapLineAt(_ index: Int32, _ out: UnsafeMutablePointer<CChar>?, _ capacity: Int32) -> Bool {
            guard let out, index >= 0, Int(index) < lines.count, capacity > 0 else { return false }
            let line = lines[Int(index)]
            let n = min(line.count, Int(capacity) - 1)
            for offset in 0..<n { out[offset] = CChar(bitPattern: line[offset]) }
            out[n] = 0
            return true
        }
    }
}

#endif
