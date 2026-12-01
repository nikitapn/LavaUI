#if os(WASI)
import CLavaUIHost
import LavaUI

/// The editor's fonts, as a guest sees them.
public enum HostFonts {
    /// The editor's face for this view: what the guest's text is drawn with
    /// when it names no face of its own (slot 0), so the one it must lay
    /// out with. Nil when the editor's face is not one a guest can open.
    public static func viewport() -> UIFont? {
        var capacity = 256
        while true {
            var path = [UInt8](repeating: 0, count: capacity)
            var params = [UInt32](repeating: 0, count: 3)
            let length = path.withUnsafeMutableBytes { bytes in
                params.withUnsafeMutableBufferPointer {
                    lava_font_viewport(bytes.baseAddress, UInt32(bytes.count), $0.baseAddress!)
                }
            }
            guard length >= 0 else { return nil }
            if Int(length) > capacity {
                capacity = Int(length)
                continue
            }
            guard let hinting = FontHinting(rawValue: params[2] & 0xF) else { return nil }
            return UIFont(path: String(decoding: path.prefix(Int(length)), as: UTF8.self),
                          pixelSize: Float(params[0]) / 64, faceIndex: params[1],
                          raster: FontRasterFlags(hinting: hinting, forceAutohint: params[2] & 0x10 != 0))
        }
    }

    /// The editor's fallback chain at `pixelSize`, for `UIFont.useFallbacks`.
    /// Natively an app builds its chain from the files it finds; a guest has
    /// no filesystem, so the editor names the faces, and the guest loads and
    /// registers each only when a character reaches it.
    public static func fallbacks(pixelSize: Float) -> [FontFallback] {
        var capacity = 256
        while true {
            var out = [UInt8](repeating: 0, count: capacity)
            let needed = out.withUnsafeMutableBytes { lava_font_fallbacks($0.baseAddress, UInt32($0.count)) }
            guard needed >= 0 else { return [] }
            if Int(needed) > capacity {
                capacity = Int(needed)
                continue
            }
            return out.prefix(Int(needed)).split(separator: 0)
                .map { FontFallback(path: String(decoding: $0, as: UTF8.self), pixelSize: pixelSize) }
        }
    }
}
#endif
