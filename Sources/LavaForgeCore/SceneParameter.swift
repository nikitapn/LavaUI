import Foundation

/// Applies named realtime parameters from a `BakedScene` host onto a `Scene`.
///
/// Resolves friendly names declared in `SceneDocument.parameters` (e.g. `"heater"` →
/// `"fluid.heaterPower"`) and also accepts direct dotted paths (`"fluid.<prop>"`,
/// `"<NodeName>.<prop>"`). Returns the node IDs whose GPU fluid params changed so the
/// runner can push updated uniforms cleanly.
public struct SceneParameterBinder: Sendable {
    public var bindings: [String: SceneDocument.ParameterRecord]

    public init(parameters: [SceneDocument.ParameterRecord] = []) {
        var map: [String: SceneDocument.ParameterRecord] = [:]
        for p in parameters { map[p.name] = p }
        self.bindings = map
    }

    private func resolve(_ name: String) -> (target: String, min: Float?, max: Float?) {
        if let record = bindings[name] {
            return (record.target, record.min, record.max)
        }
        return (name, nil, nil)
    }

    private func clamp(_ value: Float, min lo: Float?, max hi: Float?) -> Float {
        var v = value
        if let lo { v = Swift.max(lo, v) }
        if let hi { v = Swift.min(hi, v) }
        return v
    }

    /// Applies a float parameter. Returns the affected volume node ID if fluid params changed.
    @discardableResult
    public func setFloat(_ name: String, value raw: Float, in scene: inout Scene) -> Int32? {
        let (target, lo, hi) = resolve(name)
        let v = clamp(raw, min: lo, max: hi)
        let parts = target.split(separator: ".", maxSplits: 1).map(String.init)
        guard parts.count == 2 else { return nil }
        let subject = parts[0]
        let prop = parts[1]

        if subject == "fluid" {
            // Apply to the first fluid volume node in the scene.
            guard let id = scene.nodes.first(where: { $0.volume != nil })?.id else { return nil }
            return applyFluidFloat(prop, value: v, nodeId: id, in: &scene)
        }

        guard let node = scene.nodes.first(where: { $0.name == subject }) else { return nil }
        let id = node.id
        if prop.hasPrefix("fluid."), node.volume != nil {
            let fluidProp = String(prop.dropFirst("fluid.".count))
            return applyFluidFloat(fluidProp, value: v, nodeId: id, in: &scene)
        }
        scene.update(id) { n in
            switch prop {
            case "emissive":
                n.emissive = Swift.max(0, v)
            case "alpha":
                n.color.w = Swift.min(1, Swift.max(0, v))
            case "fov", "fovDegrees":
                if var cam = n.camera {
                    cam.fovDegrees = Swift.min(120, Swift.max(10, v))
                    n.camera = cam
                }
            case "scale":
                let s = Swift.max(0.001, v)
                n.transform.scale = Vec3(s, s, s)
            case "rotY":
                n.transform.rotation = .axisAngle(Vec3(0, 1, 0), v * .pi / 180)
            default:
                break
            }
        }
        return nil
    }

    /// Applies a vec4 / RGBA color parameter.
    public func setVec4(_ name: String, _ value: Vec4, in scene: inout Scene) {
        let (target, _, _) = resolve(name)
        let parts = target.split(separator: ".", maxSplits: 1).map(String.init)
        guard parts.count == 2 else { return }
        let subject = parts[0]
        let prop = parts[1]
        guard let id = scene.nodes.first(where: { $0.name == subject })?.id else { return }
        scene.update(id) { n in
            switch prop {
            case "color":
                n.color = value
            case "position":
                n.transform.position = Vec3(value.x, value.y, value.z)
            default:
                break
            }
        }
    }

    /// Applies a boolean parameter (e.g. `"Camera.transparent"`).
    public func setBool(_ name: String, _ value: Bool, in scene: inout Scene) {
        let (target, _, _) = resolve(name)
        let parts = target.split(separator: ".", maxSplits: 1).map(String.init)
        guard parts.count == 2 else { return }
        let subject = parts[0]
        let prop = parts[1]
        guard let id = scene.nodes.first(where: { $0.name == subject })?.id else { return }
        scene.update(id) { n in
            switch prop {
            case "transparent":
                if var cam = n.camera {
                    cam.transparent = value
                    n.camera = cam
                }
            default:
                break
            }
        }
    }

    private func applyFluidFloat(
        _ prop: String, value v: Float, nodeId id: Int32, in scene: inout Scene
    ) -> Int32? {
        guard var vol = scene[id]?.volume else { return nil }
        switch prop {
        case "steps":                vol.fluid.steps = UInt32(Swift.max(0, Swift.min(16, Int(v.rounded()))))
        case "heaterPower":          vol.fluid.heaterPower = v
        case "glassCooling":         vol.fluid.glassCooling = v
        case "roomTemp":             vol.fluid.roomTemp = v
        case "buoyancy":             vol.fluid.buoyancy = v
        case "crossoverTemp":        vol.fluid.crossoverTemp = v
        case "surfaceTension":       vol.fluid.surfaceTension = v
        case "hotWaxDrag":           vol.fluid.hotWaxDrag = v
        case "viscositySensitivity": vol.fluid.viscositySensitivity = v
        case "liquidDrag":           vol.fluid.liquidDrag = v
        case "waxHeatDiffusion":     vol.fluid.waxHeatDiffusion = v
        case "cohesion":             vol.fluid.cohesion = v
        default: return nil
        }
        scene.update(id) { $0.volume = vol }
        return id
    }
}
