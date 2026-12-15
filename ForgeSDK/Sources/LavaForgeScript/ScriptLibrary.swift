import CLavaForgeScriptABI

#if canImport(Glibc)
import Glibc
#elseif canImport(Darwin)
import Darwin
#endif

/// The table a project's library hands the engine.
///
/// The project exports it from its one entry point:
///
/// ```swift
/// @_cdecl("lava_forge_scripts")
/// public func scripts() -> UnsafeRawPointer {
///     ScriptLibrary.export(Spin.self, Bob.self)
/// }
/// ```
///
/// Each build of the library is a separate image with its own copy of this
/// file, so the registry below is that build's alone: an old build the
/// engine still holds keeps answering for the instances it made.
public enum ScriptLibrary {
    nonisolated(unsafe) private static var types: [any NodeScript.Type] = []
    nonisolated(unsafe) private static var names: [UnsafeMutablePointer<CChar>] = []
    /// Per script, its fields as JSON, or why its declaration is wrong.
    nonisolated(unsafe) private static var fieldTexts: [UnsafeMutablePointer<CChar>] = []
    nonisolated(unsafe) private static var declarationErrors: [String?] = []
    nonisolated(unsafe) private static var table: UnsafeMutablePointer<LFScriptLibrary>?

    /// Builds the table once; later calls return the same one.
    public static func export(_ scripts: any NodeScript.Type...) -> UnsafeRawPointer {
        if let table { return UnsafeRawPointer(table) }
        types = scripts
        names = scripts.map { strdup($0.name)! }
        for type in scripts {
            do {
                fieldTexts.append(strdup(try describeFields(of: type.init()))!)
                declarationErrors.append(nil)
            } catch {
                fieldTexts.append(strdup("[]")!)
                declarationErrors.append("\(type.name) declares its fields wrongly: \(error)")
            }
        }
        let made = UnsafeMutablePointer<LFScriptLibrary>.allocate(capacity: 1)
        made.initialize(to: LFScriptLibrary(
            abi: UInt32(LF_SCRIPT_ABI),
            count: UInt32(scripts.count),
            name: { index in
                index < ScriptLibrary.names.count ? UnsafePointer(ScriptLibrary.names[Int(index)]) : nil
            },
            fields: { index in
                index < ScriptLibrary.fieldTexts.count ? UnsafePointer(ScriptLibrary.fieldTexts[Int(index)]) : nil
            },
            create: { index, parameters, error, capacity in
                ScriptLibrary.create(index, parameters, error, capacity)
            },
            update: { instance, id, node, authored, time, delta, engine in
                guard let instance, let node, let authored else { return }
                let box = Unmanaged<Instance>.fromOpaque(instance).takeUnretainedValue()
                var value = Node(node.pointee, authored: authored.pointee)
                value.id = NodeID(id)
                box.script.update(&value, Frame(time: time, delta: delta, engine: Engine(engine)))
                node.pointee = value.c
            },
            destroy: { instance in
                guard let instance else { return }
                Unmanaged<Instance>.fromOpaque(instance).release()
            }
        ))
        table = made
        return UnsafeRawPointer(made)
    }

    private final class Instance {
        var script: any NodeScript
        init(_ script: any NodeScript) { self.script = script }
    }

    private static func create(
        _ index: UInt32, _ parameters: UnsafePointer<CChar>?,
        _ error: UnsafeMutablePointer<CChar>?, _ capacity: Int
    ) -> UnsafeMutableRawPointer? {
        func fail(_ message: String) -> UnsafeMutableRawPointer? {
            if let error, capacity > 0 {
                let bytes = Array(message.utf8.prefix(capacity - 1))
                for (i, byte) in bytes.enumerated() { error[i] = CChar(bitPattern: byte) }
                error[bytes.count] = 0
            }
            return nil
        }
        guard Int(index) < types.count else { return fail("no script \(index)") }
        let type = types[Int(index)]
        if let declared = declarationErrors[Int(index)] { return fail(declared) }
        do {
            let text = parameters.map { String(cString: $0) } ?? ""
            var script = type.init()
            try applyFields(Parameters(parsing: text), to: script)
            try script.validate()
            return Unmanaged.passRetained(Instance(script)).toOpaque()
        } catch {
            return fail("\(error)")
        }
    }
}

extension Node {
    init(_ c: LFScriptNode, authored a: LFScriptNode) {
        let raw = Node.Authored(
            position: SIMD3(c.position.0, c.position.1, c.position.2),
            rotation: SIMD3(c.rotation.0, c.rotation.1, c.rotation.2),
            scale: SIMD3(c.scale.0, c.scale.1, c.scale.2),
            color: SIMD4(c.color.0, c.color.1, c.color.2, c.color.3)
        )
        self.init(
            position: raw.position, rotation: raw.rotation, scale: raw.scale, color: raw.color,
            authored: Node.Authored(
                position: SIMD3(a.position.0, a.position.1, a.position.2),
                rotation: SIMD3(a.rotation.0, a.rotation.1, a.rotation.2),
                scale: SIMD3(a.scale.0, a.scale.1, a.scale.2),
                color: SIMD4(a.color.0, a.color.1, a.color.2, a.color.3)
            )
        )
    }

    var c: LFScriptNode {
        LFScriptNode(
            position: (position.x, position.y, position.z),
            rotation: (rotation.x, rotation.y, rotation.z),
            scale: (scale.x, scale.y, scale.z),
            color: (color.x, color.y, color.z, color.w)
        )
    }
}
