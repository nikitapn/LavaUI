#if !os(WASI)
import CxxCanvas
import Foundation

// The editor's own resources: fonts and images registered with this
// process's engine. Apart from `ResourceHost.swift`, the protocol, so a build
// with no engine (a WASI guest) can be given another host of it.

// ─── Built-in renderer ───────────────────────────────────────────────────────
extension Editor: GPUResourceHost {
    public func registerImage(
        path: String, maxPixelSize: UInt32, turn: ImageTurn
    ) -> UIImage? {
        // Native size with nothing to turn has a shorter path: the engine
        // opens, decodes and uploads in one call, and the cache key is the
        // bare path.
        if maxPixelSize == 0, turn == .none { return loadImage(path: path) }
        guard let decoded = Editor.decodeImage(
            path: path, maxPixelSize: maxPixelSize, turn: turn
        ) else { return nil }
        return uploadImage(
            key: ImageStore.key(path: path, maxPixelSize: maxPixelSize, turn: turn),
            path: path,
            pixels: decoded.pixels, width: decoded.width, height: decoded.height
        )
    }

    /// Decode on a worker, upload on the main thread.
    ///
    /// The split is not an optimization, it is a requirement in both
    /// directions: decoding a JPEG is tens of milliseconds and would stall the
    /// frame, and uploading touches the Vulkan device, which is the main
    /// thread's alone.
    public func registerImageAsync(
        path: String, maxPixelSize: UInt32, turn: ImageTurn,
        completion: @escaping @Sendable (UIImage?) -> Void
    ) {
        Thread.detachNewThread {
            let decoded = Editor.decodeImage(
                path: path, maxPixelSize: maxPixelSize, turn: turn
            )
            MainQueue.async {
                guard let decoded else {
                    completion(nil)
                    return
                }
                completion(self.uploadImage(
                    key: ImageStore.key(
                        path: path, maxPixelSize: maxPixelSize, turn: turn
                    ),
                    path: path,
                    pixels: decoded.pixels,
                    width: decoded.width, height: decoded.height
                ))
            }
        }
    }

    public func registerImage(data: [UInt8], maxPixelSize: UInt32) -> UIImage? {
        guard let decoded = Editor.decodeImageData(
            bytes: data, maxPixelSize: maxPixelSize
        ) else { return nil }
        // Content-addressed for the same reason the compositor does it: bytes
        // with no path have no name, and the caller should not have to invent
        // one to get the second registration deduplicated. Spelled the same
        // way on both sides so a key means one thing.
        let key = ImageStore.contentKey(data: data, maxPixelSize: maxPixelSize)
        return uploadImage(
            key: key, path: key,
            pixels: decoded.pixels, width: decoded.width, height: decoded.height
        )
    }

    public func uploadPixels(
        _ pixels: UnsafeRawBufferPointer, width: UInt32, height: UInt32,
        stride: UInt32, format: PixelFormat
    ) -> UIImage? {
        // A client has no device. Unlike `uploadImage`, nothing here needs
        // encoding first: the compositor takes the pixels as they are.
        if let remote = remoteResources {
            return remote.uploadPixels(
                pixels, width: width, height: height, stride: stride, format: format
            )
        }
        var layout = canvas.ipc.PixelLayout()
        layout.offset = 0
        layout.width = width
        layout.height = height
        layout.stride = stride
        layout.format = canvas.ipc.PixelFormat(rawValue: format.rawValue)!
        // The same check the compositor makes against its arena, here against
        // the caller's buffer, so the two hosts refuse the same calls.
        guard let base = pixels.baseAddress?.assumingMemoryBound(to: UInt8.self),
              canvas.ipc.checkPixelLayout(layout, UInt64(pixels.count)) == nil
        else { return nil }

        let key = ImageStore.pixelKey()
        let packed = format == .rgba8 && UInt64(stride) == UInt64(width) * 4
        let id: Int32
        if packed {
            id = uploadTexture(key: key, rgba: base, width: width, height: height)
        } else {
            var rgba = [UInt8](repeating: 0, count: Int(width) * Int(height) * 4)
            id = rgba.withUnsafeMutableBufferPointer { out in
                canvas.ipc.packRgba(base, layout, out.baseAddress!)
                return uploadTexture(
                    key: key, rgba: UnsafePointer(out.baseAddress!),
                    width: width, height: height
                )
            }
        }
        guard id > 0 else { return nil }
        return UIImage(
            path: key, cacheKey: key, textureId: UInt32(id),
            pixelWidth: Float(width), pixelHeight: Float(height)
        )
    }

    public func releaseImage(key: String) {
        // Freed outright: see `uploadPixels`. Dormant, it would sit in the
        // cache under a name nothing will say again until the budget noticed.
        if ImageStore.isPixelKey(key) {
            discardImage(key: key)
        } else {
            unloadImage(path: key)
        }
    }

    /// Who names GPU resources for the frames this editor produces.
    ///
    /// Itself, unless told otherwise — which is what makes an ordinary app
    /// unaware that this question exists. A client under a shared renderer
    /// assigns the compositor here, once, at startup:
    ///
    /// ```swift
    /// guard let editor = LavaClient.open(title: "My App") else { exit(1) }
    /// editor.resources = compositor      // ids now come from the renderer
    /// ```
    ///
    /// Set before loading anything. Ids already stamped into a `UIFont` or a
    /// `UIImage` are not revisited, so a switch after the fact leaves the
    /// resources loaded before it naming things in the wrong process.
    public var resources: any GPUResourceHost {
        get { remoteResources ?? self }
        set { remoteResources = newValue === self ? nil : newValue }
    }
}
#endif
