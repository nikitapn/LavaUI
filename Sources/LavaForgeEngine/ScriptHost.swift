import CLavaForgeScriptABI
import Foundation
import LavaForgeCore

/// The project's scripts, loaded from the library the app built.
///
/// Three rules, each from something that would otherwise go wrong:
///
///   * **A library is loaded from a copy with a name of its own.** glibc
///     answers a second `dlopen` of a path it already has with the image it
///     already has, however much the file changed. The copy is unlinked once
///     mapped, so a killed engine leaves nothing in the temporary folder.
///   * **No library is ever unloaded.** The Swift runtime registers every
///     image's type metadata and conformances and never forgets them; after
///     a `dlclose` its caches point at unmapped memory, and the next dynamic
///     cast anywhere in the process can fault. A reload therefore costs the
///     old image's memory until the engine restarts — a few hundred KB for a
///     development loop, and the app restarts engines freely.
///   * **Instances never cross a reload.** Each was made by one image's code
///     and only that image knows its layout, so every one is destroyed by the
///     table that made it and the new table makes them again. Script state is
///     dropped on purpose; what must survive is on the node.
///
/// Images are loaded `RTLD_LOCAL`: two builds define the same symbols, and
/// each must bind to its own.
final class ScriptHost {
    struct Report {
        var version: UInt32
        var names: [String]
        var problems: [String]
        /// Per name, the script's fields as JSON (`LFScriptLibrary.fields`).
        var fields: [String]
    }

    private struct Library {
        var table: LFScriptLibrary
        var names: [String: UInt32]
        /// By index, as the library describes its scripts' fields.
        var fields: [String]
        var stamp: Stamp
    }

    /// Which file a library was loaded from, to skip loading it again.
    private struct Stamp: Equatable {
        var device: UInt64
        var inode: UInt64
        var size: Int64
        var modified: Int
        var modifiedNanoseconds: Int
    }

    private var library: Library?
    private var version: UInt32 = 0
    /// What scripts gave nodes through `LFScriptEngine`; outlives libraries.
    let textures = ScriptTextures()
    /// The renderer `textures` live on; the engine sets it.
    var renderer: OpaquePointer?
    /// Lent to every `update`, pointing back here. Allocated once so its
    /// address is stable for the C side.
    private lazy var engineTable: UnsafeMutablePointer<LFScriptEngine> = makeEngineTable()
    /// During `run`, the scene being played, moved here from the engine's
    /// `inout` for the frame. A callback cannot reach the caller's `inout`,
    /// so scripts read and write this. Each `update` is made outside any
    /// access to it, so a callback touching it is never an overlapping one.
    private var working = Scene()
    private var authoredScene = Scene()
    /// Where each node is in `working.nodes`, and the first node of each
    /// name, as the frame began. A script cannot add or remove nodes.
    private var nodeIndex: [Int32: Int] = [:]
    private var nodeNames: [String: Int32] = [:]
    /// World matrices of `working`, made on the first ask after a write.
    private var worlds: [Mat4]?
    /// The node whose script is running, so its writes are owned by it.
    private var running: Int32 = -1
    /// The last refusal said for each texture, so a script that asks every
    /// frame logs once.
    private var said: [ScriptTextures.Key: String] = [:]
    /// By node id: the instance, made by `library`'s table.
    private var instances: [Int32: UnsafeMutableRawPointer] = [:]
    /// Bindings that did not take, by node, in scene order. Each line
    /// starts with the node's name; the editor shows a node's own under its
    /// Script section.
    private var problems: [(node: Int32, text: String)] = []
    /// Which script each node was last bound to: a texture outlives a
    /// reload of the same script, not a change to another.
    private var boundNames: [Int32: String] = [:]
    /// Scripts whose stale textures go after their next update.
    private var sweepAfterUpdate: Set<Int32> = []
    private var copies = 0

    var report: Report {
        let ordered = library.map { $0.names.sorted { $0.value < $1.value } } ?? []
        return Report(
            version: version,
            names: ordered.map(\.key),
            problems: problems.map(\.text),
            fields: ordered.map { library!.fields[Int($0.value)] }
        )
    }

    /// Loads `path` unless it is the file already loaded, and binds `scene`.
    func load(_ path: String, binding scene: Scene) throws -> Report {
        let stamp = try Self.stamp(path)
        if let library, library.stamp == stamp { return report }

        copies += 1
        let copy = FileManager.default.temporaryDirectory
            .appendingPathComponent("lava-forge-\(getpid())-\(copies).so").path
        try? FileManager.default.removeItem(atPath: copy)
        do {
            try FileManager.default.copyItem(atPath: path, toPath: copy)
        } catch {
            throw ScriptLoadError("Could not copy \(path): \(error.localizedDescription)")
        }
        let handle = dlopen(copy, RTLD_NOW | RTLD_LOCAL)
        unlink(copy)
        guard let handle else {
            throw ScriptLoadError(dlerror().map { String(cString: $0) } ?? "dlopen failed")
        }
        // From here the image stays, loaded or refused: see above.
        guard let symbol = dlsym(handle, LF_SCRIPT_ENTRY) else {
            throw ScriptLoadError("\((path as NSString).lastPathComponent) exports no \(LF_SCRIPT_ENTRY)")
        }
        let entry = unsafeBitCast(symbol, to: LFScriptEntry.self)
        guard let pointer = entry() else { throw ScriptLoadError("\(LF_SCRIPT_ENTRY) returned nothing") }
        let table = pointer.pointee
        guard table.abi == UInt32(LF_SCRIPT_ABI) else {
            throw ScriptLoadError(
                "The library was built against script ABI \(table.abi); this engine speaks \(LF_SCRIPT_ABI). Rebuild it."
            )
        }
        var names: [String: UInt32] = [:]
        for index in 0..<table.count {
            guard let name = table.name(index) else { continue }
            names[String(cString: name)] = index
        }

        let fields = (0..<table.count).map { index in
            table.fields(index).map { String(cString: $0) } ?? "[]"
        }

        destroyInstances()
        library = Library(table: table, names: names, fields: fields, stamp: stamp)
        version += 1
        bind(scene)
        return report
    }

    /// Why node `id`'s binding did not take, if it did not.
    func problem(for id: Int32) -> String? {
        problems.first { $0.node == id }?.text
    }

    /// Makes node `id`'s instance anew, and no other: binding a script to
    /// one node does not start every other script over. Drops its
    /// textures when it no longer has a script.
    func rebind(_ id: Int32, in scene: Scene) {
        if let instance = instances.removeValue(forKey: id), let library {
            library.table.destroy(instance)
        }
        problems.removeAll { $0.node == id }
        let name = scene[id]?.script?.name
        if name != boundNames[id] {
            textures.retain(renderer: renderer) { owner, _ in owner != id }
            said = said.filter { $0.key.node != id }
        } else {
            // Same script, new parameters: keep what it rewrites (no
            // flicker while a slider drags), drop what it stops writing.
            textures.markStale(owner: id)
            sweepAfterUpdate.insert(id)
        }
        boundNames[id] = name
        guard let node = scene[id], node.script != nil else { return }
        guard library != nil else { return }
        // In scene order, so the list reads as the scene does.
        let order = Dictionary(uniqueKeysWithValues: scene.nodes.enumerated().map { ($1.id, $0) })
        instantiate(node)
        problems.sort { (order[$0.node] ?? .max) < (order[$1.node] ?? .max) }
    }

    /// Makes every bound node's instance anew from its parameters.
    func bind(_ scene: Scene) {
        destroyInstances()
        problems = []
        // A texture lasts while the node that made it keeps the same script
        // (whether or not the library has it: it may be mid-rebuild) and
        // the node it is on exists.
        let names = Dictionary(uniqueKeysWithValues: scene.nodes.compactMap { n in n.script.map { (n.id, $0.name) } })
        if !textures.isEmpty {
            let present = Set(scene.nodes.map(\.id))
            let kept = Set(names.keys.filter { names[$0] == boundNames[$0] })
            textures.retain(renderer: renderer) { kept.contains($0) && present.contains($1) }
            said = said.filter { kept.contains($0.key.node) }
            // Every instance is new: what each writes again on its first
            // update stays, what it no longer writes (another target, a
            // slot it stopped using) goes.
            for owner in kept {
                textures.markStale(owner: owner)
                sweepAfterUpdate.insert(owner)
            }
        }
        boundNames = names
        guard library != nil else { return }
        for node in scene.nodes { instantiate(node) }
    }

    private func instantiate(_ node: SceneNode) {
        guard let library, let binding = node.script else { return }
        guard let index = library.names[binding.name] else {
            problems.append((node.id, "\(node.name): no script named \(binding.name)"))
            return
        }
        var error = [CChar](repeating: 0, count: 512)
        if let instance = library.table.create(index, binding.parameters, &error, error.count) {
            instances[node.id] = instance
        } else {
            problems.append((node.id, "\(node.name): \(binding.name) refused “\(binding.parameters)”: \(cText(error))"))
        }
    }

    /// One frame of every instance, parents first as the scene lists them.
    func run(_ scene: inout Scene, authored: Scene, time: Double, delta: Double) {
        guard let library, !instances.isEmpty else { return }
        // Moved, not copied: the engine's `scene` is empty until it is
        // given back, so writes here copy no storage.
        swap(&working, &scene)
        authoredScene = authored
        defer {
            swap(&working, &scene)
            working = Scene()
            authoredScene = Scene()
            worlds = nil
            running = -1
        }
        nodeIndex.removeAll(keepingCapacity: true)
        nodeNames.removeAll(keepingCapacity: true)
        for (i, node) in working.nodes.enumerated() {
            nodeIndex[node.id] = i
            if nodeNames[node.name] == nil { nodeNames[node.name] = node.id }
        }
        worlds = nil
        let engine = UnsafePointer(engineTable)
        for i in working.nodes.indices {
            let id = working.nodes[i].id
            guard let instance = instances[id] else { continue }
            running = id
            var state = LFScriptNode(working.nodes[i])
            var original = LFScriptNode(authoredScene[id] ?? working.nodes[i])
            library.table.update(instance, id, &state, &original, time, delta, engine)
            working.update(at: i) { state.apply(to: &$0) }
            worlds = nil
            if sweepAfterUpdate.remove(id) != nil { textures.sweepStale(owner: id, renderer: renderer) }
        }
    }

    // MARK: - What scripts may ask (LFScriptEngine)

    private func makeEngineTable() -> UnsafeMutablePointer<LFScriptEngine> {
        let table = UnsafeMutablePointer<LFScriptEngine>.allocate(capacity: 1)
        // Unretained: the host lives as long as the engine, and the table is
        // only lent during `run`.
        table.initialize(to: LFScriptEngine(
            context: Unmanaged.passUnretained(self).toOpaque(),
            find_node: { context, name in
                guard let context, let name else { return -1 }
                return ScriptHost.from(context).nodeNames[String(cString: name)] ?? -1
            },
            write_texture: { context, node, slot, width, height, rgba, count, error, capacity in
                guard let context else { return -1 }
                let message = ScriptHost.from(context).writeTexture(
                    node, slot, width, height, UnsafeBufferPointer(start: rgba, count: rgba == nil ? 0 : count)
                )
                guard let message else { return 0 }
                if let error, capacity > 0 {
                    let bytes = Array(message.utf8.prefix(capacity - 1))
                    for (i, byte) in bytes.enumerated() { error[i] = CChar(bitPattern: byte) }
                    error[bytes.count] = 0
                }
                return -1
            },
            clear_texture: { context, node, slot in
                guard let context else { return }
                let host = ScriptHost.from(context)
                host.textures.clear(ScriptTextures.Key(node: node, slot: slot), renderer: host.renderer)
            },
            get_node: { context, node, out, authored in
                guard let context else { return -1 }
                let host = ScriptHost.from(context)
                guard let i = host.nodeIndex[node] else { return -1 }
                let live = host.working.nodes[i]
                out?.pointee = LFScriptNode(live)
                authored?.pointee = LFScriptNode(host.authoredScene[node] ?? live)
                return 0
            },
            set_node: { context, node, value in
                guard let context, let value else { return -1 }
                let host = ScriptHost.from(context)
                guard let i = host.nodeIndex[node] else { return -1 }
                let written = value.pointee
                guard written.isFinite else { return -1 }
                host.working.update(at: i) { written.apply(to: &$0) }
                host.worlds = nil
                return 0
            },
            parent: { context, node in
                guard let context else { return -1 }
                let host = ScriptHost.from(context)
                return host.nodeIndex[node].map { host.working.nodes[$0].parent } ?? -1
            },
            children: { context, node, out, capacity in
                guard let context else { return 0 }
                let host = ScriptHost.from(context)
                guard host.nodeIndex[node] != nil else { return 0 }
                var count: UInt32 = 0
                for child in host.working.nodes where child.parent == node {
                    if let out, count < capacity { out[Int(count)] = child.id }
                    count += 1
                }
                return count
            },
            world_matrix: { context, node, out in
                guard let context, let out else { return -1 }
                let host = ScriptHost.from(context)
                guard let i = host.nodeIndex[node] else { return -1 }
                if host.worlds == nil { host.worlds = host.working.worldMatrices() }
                let floats = host.worlds![i].floats
                for k in 0..<16 { out[k] = floats[k] }
                return 0
            }
        ))
        return table
    }

    private static func from(_ context: UnsafeMutableRawPointer) -> ScriptHost {
        Unmanaged<ScriptHost>.fromOpaque(context).takeUnretainedValue()
    }

    /// Nil, or why not (said in the log once per texture and reason).
    private func writeTexture(
        _ node: Int32, _ slot: UInt32, _ width: UInt32, _ height: UInt32, _ pixels: UnsafeBufferPointer<UInt8>
    ) -> String? {
        let key = ScriptTextures.Key(node: node, slot: slot)
        do {
            guard nodeIndex[node] != nil else { throw ScriptTextureError("no node \(node)") }
            try textures.write(key, owner: running, width: width, height: height, pixels: pixels,
                               renderer: renderer)
            said[key] = nil
            return nil
        } catch {
            let message = "\(error)"
            if said[key] != message {
                said[key] = message
                log("script on node \(running): texture for node \(node) slot \(slot) refused: \(message)")
            }
            return message
        }
    }

    private func destroyInstances() {
        if let library {
            for instance in instances.values { library.table.destroy(instance) }
        }
        instances = [:]
    }

    private static func stamp(_ path: String) throws -> Stamp {
        var info = stat()
        guard stat(path, &info) == 0 else {
            throw ScriptLoadError("No script library at \(path): \(String(cString: strerror(errno)))")
        }
        return Stamp(
            device: UInt64(info.st_dev), inode: UInt64(info.st_ino), size: Int64(info.st_size),
            modified: info.st_mtim.tv_sec, modifiedNanoseconds: info.st_mtim.tv_nsec
        )
    }
}

struct ScriptLoadError: Error, CustomStringConvertible {
    var description: String
    init(_ description: String) { self.description = description }
}

extension LFScriptNode {
    /// A script's NaN would spread into every matrix under the node.
    var isFinite: Bool {
        let values = [position.0, position.1, position.2, rotation.0, rotation.1, rotation.2,
                      scale.0, scale.1, scale.2, color.0, color.1, color.2, color.3]
        return values.allSatisfy(\.isFinite)
    }

    init(_ node: SceneNode) {
        let t = node.transform
        let euler = t.eulerAngles
        self.init(
            position: (t.position.x, t.position.y, t.position.z),
            rotation: (euler.x, euler.y, euler.z),
            scale: (t.scale.x, t.scale.y, t.scale.z),
            color: (node.color.x, node.color.y, node.color.z, node.color.w)
        )
    }

    func apply(to node: inout SceneNode) {
        node.transform.position = Vec3(position.0, position.1, position.2)
        node.transform.eulerAngles = Vec3(rotation.0, rotation.1, rotation.2)
        node.transform.scale = Vec3(scale.0, scale.1, scale.2)
        node.color = Vec4(color.0, color.1, color.2, color.3)
    }
}
