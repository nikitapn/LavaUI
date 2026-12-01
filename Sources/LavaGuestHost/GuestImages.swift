import Foundation
import LavaUI

/// What the editor answers a LavaUI guest's image calls with (`lava_ui_v1`):
/// file-backed images under the extension's bundle (`/extension/…`) or LavaUI's
/// resources (`/lavaui/…`), and guest-rasterized pixel buffers (`uploadPixels`).
///
/// No WebAssembly runtime and no GPU device calls here: `ViewGuest` runs on a
/// background queue, validates/measures images through `GuestImages`, and hands
/// the snapshot of active entries (`entries`) to the UI loop to register or
/// upload on `GPUResourceHost` during replay (`DrawList.drawEmbedded`).
public final class GuestImages: @unchecked Sendable {
    public static let maximumImages = 64
    public static let maximumDimension: UInt32 = 4096
    public static let maximumDecodedBytes = 16 << 20

    public enum Source: Equatable, Sendable {
        case file(path: String, maxPixelSize: UInt32, turn: ImageTurn)
        case pixels(rgba: [UInt8], width: UInt32, height: UInt32)
    }

    public struct Entry: Equatable, Sendable {
        public let id: UInt32
        public let guestPath: String
        public let width: UInt32
        public let height: UInt32
        public let byteCount: Int
        public let source: Source

        public var key: String { "guest-image:\(id)" }
    }

    private let roots: [(guest: String, host: String, resolvedHost: String)]
    private var nextID: UInt32 = 1
    private var live: [UInt32: Entry] = [:]
    private var fileLookup: [String: UInt32] = [:]
    private var totalBytes = 0

    /// - Parameters:
    ///   - resources: Host directory exposed to the guest as `/lavaui`.
    ///   - extensionBundle: Optional host directory of the extension bundle,
    ///     exposed to the guest as `/extension`.
    public init(resources: String = LavaResources.root, extensionBundle: String? = nil) {
        var pairs: [(String, String)] = [("/lavaui", resources)]
        if let extensionBundle, !extensionBundle.isEmpty {
            pairs.append(("/extension", extensionBundle))
        }
        self.roots = pairs.map { guest, host in
            let resolved = URL(fileURLWithPath: host).resolvingSymlinksInPath().standardizedFileURL.path
            return (guest, host, resolved)
        }
    }

    /// Resolves `guestPath` under an allowed root, rejecting relative paths,
    /// NUL bytes, `.`/`..` traversal, and symlinks that escape the root.
    public func resolve(_ guestPath: String) -> String? {
        guard guestPath.hasPrefix("/"), !guestPath.utf8.contains(0) else { return nil }
        let parts = guestPath.split(separator: "/", omittingEmptySubsequences: true)
        guard !parts.contains(where: { $0 == "." || $0 == ".." }) else { return nil }
        for root in roots {
            let prefix = root.guest.split(separator: "/", omittingEmptySubsequences: true)
            guard parts.count > prefix.count, Array(parts.prefix(prefix.count)) == prefix else { continue }
            let candidate = ([root.host] + parts.dropFirst(prefix.count).map(String.init)).joined(separator: "/")
            let resolved = URL(fileURLWithPath: candidate).resolvingSymlinksInPath().standardizedFileURL.path
            let base = root.resolvedHost.hasSuffix("/") ? root.resolvedHost : root.resolvedHost + "/"
            guard resolved.hasPrefix(base) else { return nil }
            return resolved
        }
        return nil
    }

    /// `resource_register_image`: decodes the file's dimensions (applying EXIF
    /// orientation and `turn` identically to the renderer) and returns a guest
    /// texture id + size, or nil when refused/invalid.
    public func registerFile(
        path: [UInt8],
        maxPixelSize: UInt32,
        turn: UInt32
    ) -> (id: UInt32, width: Float, height: Float)? {
        guard path.count <= GuestFonts.maximumTextBytes,
              let guestPath = String(validating: path, as: UTF8.self),
              let hostPath = resolve(guestPath),
              let imageTurn = ImageTurn(rawValue: turn)
        else { return nil }

        let dedupKey = "\(hostPath)#\(maxPixelSize)#\(turn)"
        if let existingID = fileLookup[dedupKey], let entry = live[existingID] {
            return (entry.id, Float(entry.width), Float(entry.height))
        }
        guard live.count < Self.maximumImages else { return nil }

        let cappedMax = maxPixelSize == 0 ? Self.maximumDimension : min(maxPixelSize, Self.maximumDimension)
        guard let decoded = Editor.decodeImage(path: hostPath, maxPixelSize: cappedMax, turn: imageTurn),
              decoded.width > 0, decoded.height > 0,
              decoded.width <= Self.maximumDimension, decoded.height <= Self.maximumDimension
        else { return nil }

        let byteCount = Int(decoded.width) * Int(decoded.height) * 4
        guard totalBytes + byteCount <= Self.maximumDecodedBytes else { return nil }

        let id = nextID
        nextID &+= 1
        let entry = Entry(
            id: id,
            guestPath: guestPath,
            width: decoded.width,
            height: decoded.height,
            byteCount: byteCount,
            source: .file(path: hostPath, maxPixelSize: cappedMax, turn: imageTurn)
        )
        live[id] = entry
        fileLookup[dedupKey] = id
        totalBytes += byteCount
        return (id, Float(decoded.width), Float(decoded.height))
    }

    /// `resource_upload_pixels`: validates and normalizes guest-rasterized
    /// pixel bytes into tightly packed RGBA8, returning a guest texture id or 0.
    public func registerPixels(
        bytes: [UInt8],
        width: UInt32,
        height: UInt32,
        stride: UInt32,
        format: UInt32
    ) -> UInt32 {
        guard live.count < Self.maximumImages,
              width > 0, height > 0,
              width <= Self.maximumDimension, height <= Self.maximumDimension,
              let pixelFormat = PixelFormat(rawValue: format)
        else { return 0 }

        let rowBytes = Int(width) * 4
        let strideBytes = Int(stride)
        guard strideBytes >= rowBytes else { return 0 }
        let requiredBytes = (Int(height) - 1) * strideBytes + rowBytes
        guard bytes.count >= requiredBytes else { return 0 }

        let tightBytes = rowBytes * Int(height)
        guard totalBytes + tightBytes <= Self.maximumDecodedBytes else { return 0 }

        var rgba = [UInt8](repeating: 0, count: tightBytes)
        for row in 0..<Int(height) {
            let srcStart = row * strideBytes
            let dstStart = row * rowBytes
            switch pixelFormat {
            case .rgba8:
                rgba.replaceSubrange(dstStart..<(dstStart + rowBytes), with: bytes[srcStart..<(srcStart + rowBytes)])
            case .rgbx8:
                for px in 0..<Int(width) {
                    let s = srcStart + px * 4
                    let d = dstStart + px * 4
                    rgba[d] = bytes[s]
                    rgba[d + 1] = bytes[s + 1]
                    rgba[d + 2] = bytes[s + 2]
                    rgba[d + 3] = 255
                }
            case .bgra8:
                for px in 0..<Int(width) {
                    let s = srcStart + px * 4
                    let d = dstStart + px * 4
                    rgba[d] = bytes[s + 2]
                    rgba[d + 1] = bytes[s + 1]
                    rgba[d + 2] = bytes[s]
                    rgba[d + 3] = bytes[s + 3]
                }
            case .bgrx8:
                for px in 0..<Int(width) {
                    let s = srcStart + px * 4
                    let d = dstStart + px * 4
                    rgba[d] = bytes[s + 2]
                    rgba[d + 1] = bytes[s + 1]
                    rgba[d + 2] = bytes[s]
                    rgba[d + 3] = 255
                }
            }
        }

        let id = nextID
        nextID &+= 1
        let entry = Entry(
            id: id,
            guestPath: "guest-image:\(id)",
            width: width,
            height: height,
            byteCount: tightBytes,
            source: .pixels(rgba: rgba, width: width, height: height)
        )
        live[id] = entry
        totalBytes += tightBytes
        return id
    }

    /// `resource_release_image`: releases an entry by its `guest-image:<id>`
    /// cache key or original guest path.
    public func release(key: [UInt8]) {
        guard key.count <= GuestFonts.maximumTextBytes,
              let text = String(validating: key, as: UTF8.self)
        else { return }
        let doomedIDs: [UInt32]
        if text.hasPrefix("guest-image:"), let id = UInt32(text.dropFirst("guest-image:".count)) {
            doomedIDs = live[id] != nil ? [id] : []
        } else {
            doomedIDs = live.values.filter { $0.guestPath == text }.map(\.id)
        }
        for id in doomedIDs {
            if let removed = live.removeValue(forKey: id) {
                totalBytes = max(0, totalBytes - removed.byteCount)
                fileLookup = fileLookup.filter { $0.value != id }
            }
        }
    }

    /// Snapshot of currently live guest images, keyed by guest texture id.
    public var entries: [UInt32: Entry] { live }
}
