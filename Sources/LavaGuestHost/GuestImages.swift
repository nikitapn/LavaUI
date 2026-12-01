import Dispatch
import Foundation
import LavaUI

/// What the editor answers a LavaUI guest's image calls with (`lava_ui_v1`):
/// file-backed images shipped inside the extension bundle (`/extension/…`) or
/// LavaUI's resources (`/lavaui/…`).
///
/// The guest sends only a path; the host (`GPUResourceHost`) decodes/rasterizes
/// the image once — locally on Vulkan in standalone mode (`LAVA_CLIENT=0`), or
/// on the compositor in client mode (`LAVA_CLIENT=1`) — and hands back a handle
/// mapped via `imageMap` at replay time (`DrawList.drawEmbedded`).
public final class GuestImages: @unchecked Sendable {
    public static let maximumImages = 64
    public static let maximumDimension: UInt32 = 4096

    private struct Entry {
        let id: UInt32
        let guestPath: String
        let dedupKey: String
        let image: UIImage
    }

    private let roots: [(guest: String, host: String, resolvedHost: String)]
    private let resourceHost: (any GPUResourceHost)?
    private var nextID: UInt32 = 1
    private var live: [UInt32: Entry] = [:]
    private var fileLookup: [String: UInt32] = [:]

    /// - Parameters:
    ///   - resources: Host directory exposed to the guest as `/lavaui`.
    ///   - extensionBundle: Optional host directory of the extension bundle,
    ///     exposed to the guest as `/extension`.
    ///   - resourceHost: The editor's `GPUResourceHost` (standalone `Editor`
    ///     or compositor client). When `nil` (headless unit tests), falls back
    ///     to probing dimensions via `Editor.decodeImage`.
    public init(
        resources: String = LavaResources.root,
        extensionBundle: String? = nil,
        resourceHost: (any GPUResourceHost)? = nil
    ) {
        self.resourceHost = resourceHost
        var pairs: [(String, String)] = [("/lavaui", resources)]
        if let extensionBundle, !extensionBundle.isEmpty {
            pairs.append(("/extension", extensionBundle))
        }
        self.roots = pairs.map { guest, host in
            let resolved = URL(fileURLWithPath: host).resolvingSymlinksInPath().standardizedFileURL.path
            return (guest, host, resolved)
        }
    }

    deinit {
        guard let host = resourceHost, !live.isEmpty else { return }
        let keys = live.values.map(\.image.cacheKey)
        MainQueue.async {
            for key in keys { host.releaseImage(key: key) }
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

    /// `resource_register_image`: resolves `path`, asks `resourceHost` (or the
    /// engine decoder in tests) to load the image once, and returns the guest
    /// texture id + decoded size, or nil when refused/invalid.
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

        let cappedMax = maxPixelSize == 0 ? Self.maximumDimension : min(maxPixelSize, Self.maximumDimension)
        let dedupKey = "\(hostPath)#\(cappedMax)#\(turn)"
        if let existingID = fileLookup[dedupKey], let entry = live[existingID] {
            return (entry.id, entry.image.pixelWidth, entry.image.pixelHeight)
        }
        guard live.count < Self.maximumImages else { return nil }

        guard let loaded = loadImage(hostPath: hostPath, maxPixelSize: cappedMax, turn: imageTurn),
              loaded.pixelWidth > 0, loaded.pixelHeight > 0
        else { return nil }

        let id = nextID
        nextID &+= 1
        live[id] = Entry(id: id, guestPath: guestPath, dedupKey: dedupKey, image: loaded)
        fileLookup[dedupKey] = id
        return (id, loaded.pixelWidth, loaded.pixelHeight)
    }

    private func loadImage(hostPath: String, maxPixelSize: UInt32, turn: ImageTurn) -> UIImage? {
        if let host = resourceHost {
            // `ViewGuest` runs on a background queue; `registerImageAsync`
            // decodes on a worker and uploads on the main thread in standalone
            // mode, or sends the path directly to the compositor in client mode.
            let done = DispatchSemaphore(value: 0)
            let box = ImageResultBox()
            host.registerImageAsync(path: hostPath, maxPixelSize: maxPixelSize, turn: turn) { image in
                box.set(image)
                done.signal()
            }
            guard done.wait(timeout: .now() + 10) == .success else { return nil }
            return box.get()
        }
        // Headless fallback (unit tests without a GPU/compositor).
        guard let decoded = Editor.decodeImage(path: hostPath, maxPixelSize: maxPixelSize, turn: turn),
              decoded.width > 0, decoded.height > 0,
              decoded.width <= Self.maximumDimension, decoded.height <= Self.maximumDimension
        else { return nil }
        return UIImage(
            path: hostPath,
            cacheKey: ImageStore.key(path: hostPath, maxPixelSize: maxPixelSize, turn: turn),
            textureId: 0,
            pixelWidth: Float(decoded.width),
            pixelHeight: Float(decoded.height)
        )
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
        var keysToRelease: [String] = []
        for id in doomedIDs {
            if let removed = live.removeValue(forKey: id) {
                fileLookup.removeValue(forKey: removed.dedupKey)
                keysToRelease.append(removed.image.cacheKey)
            }
        }
        if let host = resourceHost, !keysToRelease.isEmpty {
            let keys = keysToRelease
            MainQueue.async {
                for key in keys { host.releaseImage(key: key) }
            }
        }
    }

    /// Every live guest image by the guest's texture id, ready to pass straight
    /// to `DrawList.drawEmbedded(_:in:font:fonts:images:)`.
    public var imageMap: [UInt32: UIImage] {
        live.mapValues(\.image)
    }
}

private final class ImageResultBox: @unchecked Sendable {
    private let lock = NSLock()
    private var image: UIImage?
    func set(_ value: UIImage?) { lock.withLock { image = value } }
    func get() -> UIImage? { lock.withLock { image } }
}
