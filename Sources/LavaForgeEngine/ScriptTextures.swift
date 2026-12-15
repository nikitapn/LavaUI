import CLavaForgeRender
import CLavaForgeScriptABI
import Foundation

/// Textures scripts gave nodes, through `LFScriptEngine.write_texture`.
///
/// The engine's, not the scripts': a script instance is dropped on every
/// reload, and if it owned its textures each rebuild would leak a bindless
/// slot or leave one dangling. Named by (node, slot) instead, so the next
/// build's `write_texture` finds and rewrites the same one.
///
/// The pixels are kept on the CPU as well, because a device replacement
/// (`Engine.setRayTracing`) makes a new renderer and must fill it without
/// asking scripts, which may be paused or not run that frame.
final class ScriptTextures {
    struct Key: Hashable {
        var node: Int32
        var slot: UInt32
    }

    private struct Entry {
        /// The node whose script wrote it: the texture lasts as long as that
        /// node has a script.
        var owner: Int32
        var width: UInt32
        var height: UInt32
        var srgb: Bool
        var pixels: [UInt8]
        var index: Int32
        /// Its owner's binding changed since it was written: dropped after
        /// the owner's next update unless that writes it again.
        var stale = false
    }

    /// The largest side a script may ask for. Bigger is a mistake in a
    /// prototype, and a per-frame stall in the loop thread.
    static let maxSide: UInt32 = 4096

    private var entries: [Key: Entry] = [:]
    /// Per node, the slots overridden: what `TextureCache` merges.
    private var sets: [Int32: MeshTextureSet] = [:]

    var isEmpty: Bool { entries.isEmpty }

    /// The node's overridden maps, -1 where it keeps its own.
    func overrides(for node: Int32) -> MeshTextureSet? { sets[node] }

    /// Makes (or remakes, at a new size) node `key.node`'s texture in
    /// `key.slot`, or rewrites it in place.
    func write(
        _ key: Key, owner: Int32, width: UInt32, height: UInt32, pixels: UnsafeBufferPointer<UInt8>,
        renderer: OpaquePointer?
    ) throws {
        guard key.slot < UInt32(LF_SCRIPT_TEXTURE_SLOT_COUNT.rawValue) else {
            throw ScriptTextureError("no texture slot \(key.slot)")
        }
        guard width > 0, height > 0, width <= Self.maxSide, height <= Self.maxSide else {
            throw ScriptTextureError("\(width)×\(height) is not a size between 1 and \(Self.maxSide)")
        }
        guard pixels.count == Int(width) * Int(height) * 4, let base = pixels.baseAddress else {
            throw ScriptTextureError("\(width)×\(height) RGBA8 is \(Int(width) * Int(height) * 4) bytes, not \(pixels.count)")
        }
        guard let renderer else { throw ScriptTextureError("the renderer has not started") }
        var error = [CChar](repeating: 0, count: 256)

        if var entry = entries[key], entry.width == width, entry.height == height {
            guard lf_renderer_update_texture_rgba8(renderer, entry.index, base, width, height,
                                                   &error, error.count) == 0 else {
                throw ScriptTextureError(cText(error))
            }
            entry.owner = owner
            entry.pixels = Array(pixels)
            entry.stale = false
            entries[key] = entry
            return
        }

        let srgb = Self.isColour(key.slot)
        let index = lf_renderer_create_texture_rgba8(renderer, base, width, height, srgb ? 1 : 0,
                                                     &error, error.count)
        guard index >= 0 else { throw ScriptTextureError(cText(error)) }
        if let old = entries[key] { lf_renderer_destroy_texture(renderer, old.index) }
        entries[key] = Entry(owner: owner, width: width, height: height, srgb: srgb,
                             pixels: Array(pixels), index: index)
        refreshSet(key.node)
    }

    /// Marks what `owner`'s script wrote, to see what it writes again.
    func markStale(owner: Int32) {
        for (key, entry) in entries where entry.owner == owner { entries[key]?.stale = true }
    }

    /// Drops what `owner`'s script wrote and did not write again since
    /// `markStale`: a texture for a node it no longer targets.
    func sweepStale(owner: Int32, renderer: OpaquePointer?) {
        for (key, entry) in entries where entry.owner == owner && entry.stale {
            clear(key, renderer: renderer)
        }
    }

    func clear(_ key: Key, renderer: OpaquePointer?) {
        guard let entry = entries.removeValue(forKey: key) else { return }
        if let renderer { lf_renderer_destroy_texture(renderer, entry.index) }
        refreshSet(key.node)
    }

    /// Drops every texture `keep` refuses, given its owner and its node.
    func retain(renderer: OpaquePointer?, where keep: (_ owner: Int32, _ node: Int32) -> Bool) {
        for (key, entry) in entries where !keep(entry.owner, key.node) {
            clear(key, renderer: renderer)
        }
    }

    /// Uploads every texture to `renderer`, a replacement not yet in use.
    /// Nothing changes here until `adopt`; a throw leaves `renderer` to be
    /// destroyed with whatever this put in it.
    func upload(to renderer: OpaquePointer) throws -> [Key: Int32] {
        var indices: [Key: Int32] = [:]
        for (key, entry) in entries {
            var error = [CChar](repeating: 0, count: 256)
            let index = entry.pixels.withUnsafeBufferPointer {
                lf_renderer_create_texture_rgba8(renderer, $0.baseAddress, entry.width, entry.height,
                                                 entry.srgb ? 1 : 0, &error, error.count)
            }
            guard index >= 0 else {
                throw ScriptTextureError("could not restore a script texture: \(cText(error))")
            }
            indices[key] = index
        }
        return indices
    }

    /// Switches to the indices `upload` made; the old renderer's go with it.
    func adopt(_ indices: [Key: Int32]) {
        for (key, index) in indices { entries[key]?.index = index }
        for node in Set(entries.keys.map(\.node)) { refreshSet(node) }
    }

    private func refreshSet(_ node: Int32) {
        var set = MeshTextureSet()
        var any = false
        for slot in 0..<UInt32(LF_SCRIPT_TEXTURE_SLOT_COUNT.rawValue) {
            guard let entry = entries[Key(node: node, slot: slot)] else { continue }
            any = true
            switch slot {
            case UInt32(LF_SCRIPT_TEXTURE_ALBEDO.rawValue): set.albedo = entry.index
            case UInt32(LF_SCRIPT_TEXTURE_NORMAL.rawValue): set.normal = entry.index
            case UInt32(LF_SCRIPT_TEXTURE_METALLIC_ROUGHNESS.rawValue): set.metallicRoughness = entry.index
            default: set.emissive = entry.index
            }
        }
        sets[node] = any ? set : nil
    }

    /// Colour maps are sRGB; normal and metallic-roughness are data.
    private static func isColour(_ slot: UInt32) -> Bool {
        slot == UInt32(LF_SCRIPT_TEXTURE_ALBEDO.rawValue) || slot == UInt32(LF_SCRIPT_TEXTURE_EMISSIVE.rawValue)
    }
}

struct ScriptTextureError: Error, CustomStringConvertible {
    var description: String
    init(_ description: String) { self.description = description }
}
