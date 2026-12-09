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
    }

    private struct Library {
        var table: LFScriptLibrary
        var names: [String: UInt32]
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
    /// By node id: the instance, made by `library`'s table.
    private var instances: [Int32: UnsafeMutableRawPointer] = [:]
    private var problems: [String] = []
    private var copies = 0

    var report: Report {
        Report(
            version: version,
            names: library.map { $0.names.sorted { $0.value < $1.value }.map(\.key) } ?? [],
            problems: problems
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

        destroyInstances()
        library = Library(table: table, names: names, stamp: stamp)
        version += 1
        bind(scene)
        return report
    }

    /// Makes every bound node's instance anew from its parameters.
    func bind(_ scene: Scene) {
        destroyInstances()
        problems = []
        guard let library else { return }
        for node in scene.nodes {
            guard let binding = node.script else { continue }
            guard let index = library.names[binding.name] else {
                problems.append("\(node.name): no script named \(binding.name)")
                continue
            }
            var error = [CChar](repeating: 0, count: 512)
            if let instance = library.table.create(index, binding.parameters, &error, error.count) {
                instances[node.id] = instance
            } else {
                problems.append("\(node.name): \(binding.name) refused “\(binding.parameters)”: \(cText(error))")
            }
        }
    }

    /// One frame of every instance, parents first as the scene lists them.
    func run(_ scene: inout Scene, authored: Scene, time: Double, delta: Double) {
        guard let library, !instances.isEmpty else { return }
        for node in scene.nodes {
            guard let instance = instances[node.id] else { continue }
            let rest = authored[node.id] ?? node
            scene.update(node.id) { node in
                var state = LFScriptNode(node)
                var original = LFScriptNode(rest)
                library.table.update(instance, &state, &original, time, delta)
                state.apply(to: &node)
            }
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
