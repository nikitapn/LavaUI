import CLavaForgeRender
import Foundation
import LavaForgeCore
import LavaForgeMath

/// What is built, as the renderer keeps it: the parts of each construct in
/// cubes of 16 m or so, each cube a group of instances (lf_renderer_add_group)
/// that is made again only when something in it changes. What turns all the
/// time, is see-through or under the cursor is not in the groups but drawn
/// anew every frame, and there is little of that.
final class PlacedParts {
    /// Cells along the side of a cube.
    static let cube: Int32 = 64

    /// How a part looks now, beyond how it was built.
    struct Look: Equatable {
        /// Of its gate, 0...1.
        var opening: Float = 0
        /// Of its lamp, in steps: a change too small to see is none.
        var glow: Float = 0
        /// Of a `logic.plc` status LED: 0 = off, 1 = amber, 2 = green, 3 = red.
        var plcLed: UInt8 = 0
        /// Unlit `LFMaterial` handle for a `logic.hmi` Canvas screen quad.
        var hmiMaterial: UInt32 = 0
        /// Drawn every frame, by itself.
        var apart = false
    }

    struct Cluster {
        var parts: [PlacedPart]
        /// By index in `parts`, for those that have more than one look.
        var looks: [Int: Look] = [:]
        var changeable: [Int] = []
        /// Parts with a piece that is drawn every frame.
        var loose: [Int] = []
        var lamps: [Lamp] = []
        var group: UInt32 = 0
        var mergedMeshes: [UInt32] = []
        var made = false
    }

    struct Lamp {
        var part: PartRef
        /// Just under the bulb, out of its own mesh.
        var at: SIMD3<Double>
    }

    struct Built {
        var construct: Construct
        var host: Mat4
        var clusters: [Cell3: Cluster]
    }

    struct Cable {
        var ends: [SIMD3<Double>]
        var group: UInt32
    }

    var built: [UInt32: Built] = [:]
    var cables: [PowerCable: Cable] = [:]
    /// Procedural PBR material handles (`LFMaterial`) for greedy-meshed block materials.
    var blockMaterials: [BuildMaterial: UInt32] = [:]

    // What it was last brought up to date with. Comparing a value with its
    // own copy is one pointer comparison, so nothing here costs much until
    // something changes.
    var renderer: OpaquePointer?
    var constructs: [Construct] = []
    var tied: [PowerCable] = []
    var hosts: [Int32: Mat4] = [:]
    var gates: Engine.GateOpenings = [:]
    var levels: [PartRef: Float] = [:]
    var plcLeds: [PartRef: UInt8] = [:]
    var hmiMaterials: [PartRef: UInt32] = [:]
    var apart: Set<PartRef> = []

    /// The parts to draw by themselves, and the lamps that shine.
    var loose: [(construct: UInt32, part: PlacedPart)] = []
    var lit: [(lamp: Lamp, glow: Float)] = []
}

extension Engine {
    /// The parts under the cursor of the build tool, which are drawn lit up.
    private var partsApart: Set<PartRef> {
        guard buildActive else {
            return walk?.aiming == true ? Set([buildGateHover?.ref].compactMap { $0 }) : []
        }
        func ref(_ hit: ConstructPartHit?) -> PartRef? { hit.map { PartRef(construct: $0.constructId, part: $0.partInstanceId) } }
        switch buildMode {
        case 2: return Set([ref(buildDeleteHover)].compactMap { $0 })
        case 3: return Set([ref(buildGateHover)].compactMap { $0 })
        case 4: return Set([cableFrom?.part, cableHover?.part].compactMap { $0 })
        default: return []
        }
    }

    private func host(_ construct: Construct) -> Mat4 {
        construct.hostNodeId >= 0 ? (worldMatrix(of: construct.hostNodeId) ?? .identity) : .identity
    }

    /// Brings the renderer's groups up to date with the scene.
    func syncParts(_ renderer: OpaquePointer) {
        let placed = placedParts
        if placed.renderer != renderer {
            // The groups went with the renderer they were in.
            placed.renderer = renderer
            placed.built = [:]
            placed.cables = [:]
            placed.blockMaterials = [:]
            placed.constructs = []
            placed.tied = []
        }
        let apart = partsApart
        let moved = placed.hosts.contains { id, at in (worldMatrix(of: id) ?? .identity) != at }
        let edited = moved || placed.constructs != scene.constructs
        let relit = placed.levels != power.level
        let plcLeds = plc.ledStates()
        let plcChanged = placed.plcLeds != plcLeds
        let hmiMats = hmi.materialMap()
        let hmiChanged = placed.hmiMaterials != hmiMats
        if edited { placeParts(renderer) }
        if edited || relit || plcChanged || hmiChanged || placed.gates != gatesAt || placed.apart != apart {
            placed.gates = gatesAt
            placed.levels = power.level
            placed.plcLeds = plcLeds
            placed.hmiMaterials = hmiMats
            placed.apart = apart
            updateLooks(renderer)
        }
        if edited || placed.tied != scene.cables {
            placed.tied = scene.cables
            placeCables(renderer)
        }
    }

    /// Sorts the parts into their clusters; those that are as they were keep
    /// their group.
    private func placeParts(_ renderer: OpaquePointer) {
        let placed = placedParts
        placed.constructs = scene.constructs
        placed.hosts = Dictionary(scene.constructs.map { ($0.hostNodeId, host($0)) }, uniquingKeysWith: { a, _ in a })
        placed.hosts[-1] = nil
        var gone = placed.built
        for construct in scene.constructs {
            let at = placed.hosts[construct.hostNodeId] ?? .identity
            let old = gone.removeValue(forKey: construct.id)
            if let old, old.host == at, old.construct == construct { continue }
            var kept: [Cell3: PlacedParts.Cluster] = [:]
            if let old {
                if old.host == at, old.construct.origin == construct.origin, old.construct.orientation == construct.orientation,
                   old.construct.cellSize == construct.cellSize {
                    kept = old.clusters
                } else {
                    drop(old, renderer)
                }
            }
            var clusters: [Cell3: PlacedParts.Cluster] = [:]
            for part in construct.parts {
                func cube(_ v: Int32) -> Int32 { Int32((Float(v) / Float(PlacedParts.cube)).rounded(.down)) }
                clusters[Cell3(cube(part.cell.x), cube(part.cell.y), cube(part.cell.z)), default: .init(parts: [])].parts.append(part)
            }
            var dirtyKeys: Set<Cell3> = []
            for (key, cluster) in clusters {
                if let known = kept.removeValue(forKey: key) {
                    if known.parts == cluster.parts {
                        clusters[key] = known
                        continue
                    }
                    dropCluster(known, renderer)
                }
                dirtyKeys.insert(key)
                clusters[key] = inspected(cluster, construct, at)
            }
            for (key, cluster) in kept {
                dirtyKeys.insert(key)
                dropCluster(cluster, renderer)
            }
            // Invalidate 6-connected neighbor clusters so cross-cluster greedy
            // face culling stays airtight when a block changes at a chunk edge.
            for key in dirtyKeys {
                for dir in CardinalDir.allCases {
                    let neighbor = key + dir.delta
                    if clusters[neighbor]?.made == true {
                        clusters[neighbor]?.made = false
                    }
                }
            }
            placed.built[construct.id] = .init(construct: construct, host: at, clusters: clusters)
        }
        for (id, old) in gone {
            drop(old, renderer)
            placed.built[id] = nil
        }
    }

    private func dropCluster(_ cluster: PlacedParts.Cluster, _ renderer: OpaquePointer) {
        if cluster.group != 0 { lf_renderer_remove_group(renderer, cluster.group) }
        for handle in cluster.mergedMeshes where handle != 0 {
            lf_renderer_destroy_mesh(renderer, handle)
        }
    }

    private func drop(_ built: PlacedParts.Built, _ renderer: OpaquePointer) {
        for cluster in built.clusters.values { dropCluster(cluster, renderer) }
    }

    /// Notes which parts of a new cluster can change, and where its lamps are.
    private func inspected(_ cluster: PlacedParts.Cluster, _ construct: Construct, _ host: Mat4) -> PlacedParts.Cluster {
        var out = cluster
        for (i, part) in cluster.parts.enumerated() {
            guard let def = buildCatalog[part.partId] else { continue }
            let pieces = partPieces(def)
            if pieces.contains(where: { isLoose($0, of: part) }) { out.loose.append(i) }
            if pieces.contains(where: { if case .panel = $0.motion { true } else { $0.motion == .glow || $0.motion == .plcLed || $0.motion == .hmiScreen } }) { out.changeable.append(i) }
            guard case .load = def.power?.role else { continue }
            for piece in pieces where piece.motion == .glow {
                let bulb = meshData[piece.mesh]?.bounds ?? Box(min: .zero, max: .zero)
                let under = Vec3((bulb.min.x + bulb.max.x) / 2, bulb.min.y - 0.08, (bulb.min.z + bulb.max.z) / 2)
                // From the part itself, for the planet's sake.
                let from = construct.cellCenterInHost(part.cell)
                let world = partMatrix(part, in: construct, relativeTo: host == .identity ? from : .zero) * piece.local
                let at = SIMD3<Double>(world.transformPoint(under)) + (host == .identity ? from : .zero)
                out.lamps.append(.init(part: PartRef(construct: construct.id, part: part.id), at: at))
            }
        }
        return out
    }

    private func isLoose(_ piece: PartPiece, of part: PlacedPart) -> Bool {
        piece.motion == .rotor || color(piece, of: part).3 < 0.999
    }

    private func color(_ piece: PartPiece, of part: PlacedPart) -> (Float, Float, Float, Float) {
        let own = piece.motion == .none ? part.state?.color : nil
        let c = own?.count == 4 ? own! : piece.color
        return (c[0], c[1], c[2], c[3])
    }

    /// Makes the group of every cluster that looks different now.
    private func updateLooks(_ renderer: OpaquePointer) {
        let placed = placedParts
        placed.loose.removeAll(keepingCapacity: true)
        placed.lit.removeAll(keepingCapacity: true)
        let apart = Dictionary(grouping: placed.apart, by: \.construct)
        var batched = false
        defer { if batched { lf_renderer_end_mesh_batch(renderer) } }
        for id in Array(placed.built.keys) {
            let construct = placed.built[id]!.construct
            let openings = placed.gates[id]
            let apartIds = Set((apart[id] ?? []).map(\.part))
            for key in Array(placed.built[id]!.clusters.keys) {
                let cluster = placed.built[id]!.clusters[key]!
                var looks: [Int: PlacedParts.Look] = [:]
                for i in cluster.changeable {
                    let part = cluster.parts[i]
                    let ref = PartRef(construct: id, part: part.id)
                    looks[i] = .init(
                        opening: openings?[part.id] ?? construct.gateOpening(of: part, catalog: buildCatalog) ?? 0,
                        glow: (lampGlow(ref) * 32).rounded() / 32,
                        plcLed: placed.plcLeds[ref] ?? 0,
                        hmiMaterial: placed.hmiMaterials[ref] ?? 0
                    )
                }
                if let here = apart[id] {
                    for (i, part) in cluster.parts.enumerated() where here.contains(where: { $0.part == part.id }) {
                        looks[i, default: .init()].apart = true
                    }
                }
                for i in cluster.loose where looks[i]?.apart != true { placed.loose.append((id, cluster.parts[i])) }
                for lamp in cluster.lamps {
                    let glow = lampGlow(lamp.part)
                    if glow > 0.002 { placed.lit.append((lamp, glow)) }
                }
                guard !cluster.made || looks != cluster.looks else { continue }
                dropCluster(cluster, renderer)
                if !batched {
                    lf_renderer_begin_mesh_batch(renderer)
                    batched = true
                }
                let built = makeGroup(renderer, construct, cluster.parts, looks, apartIds: apartIds)
                placed.built[id]!.clusters[key]!.made = true
                placed.built[id]!.clusters[key]!.looks = looks
                placed.built[id]!.clusters[key]!.group = built.group
                placed.built[id]!.clusters[key]!.mergedMeshes = built.mergedMeshes
            }
        }
    }

    private func makeGroup(
        _ renderer: OpaquePointer,
        _ construct: Construct,
        _ parts: [PlacedPart],
        _ looks: [Int: PlacedParts.Look],
        apartIds: Set<UInt32>
    ) -> (group: UInt32, mergedMeshes: [UInt32]) {
        guard let first = parts.first else { return (0, []) }
        // Near the parts, in the world's doubles.
        let start = partMatrix(first, in: construct, relativeTo: .zero).c3
        let origin = placedParts.hosts[construct.hostNodeId] ?? .identity == .identity
            ? construct.cellCenterInHost(first.cell) : SIMD3(Double(start.x), Double(start.y), Double(start.z))

        var instances: [LFInstance] = []
        instances.reserveCapacity(parts.count)
        var greedyParts: [PlacedPart] = []

        for (i, part) in parts.enumerated() where looks[i]?.apart != true {
            guard let def = buildCatalog[part.partId] else { continue }
            let alpha = (part.state?.color?.count == 4 ? part.state!.color![3] : (def.defaultColor.count > 3 ? def.defaultColor[3] : 1.0))
            if def.isGreedyMeshable && alpha >= 0.999 {
                greedyParts.append(part)
                continue
            }
            let base = partMatrix(part, in: construct, relativeTo: origin)
            for piece in partPieces(def) where !isLoose(piece, of: part) {
                appendPiece(piece, of: part, at: base, looks[i] ?? .init(), into: &instances)
            }
        }

        var mergedMeshes: [UInt32] = []
        if !greedyParts.isEmpty {
            let batches = GreedyBlockMesher.mesh(
                parts: greedyParts,
                in: construct,
                excluding: apartIds,
                originCell: first.cell,
                catalog: buildCatalog
            )
            let base = partMatrix(
                PlacedPart(id: 0, partId: "", cell: first.cell, rot: .identity),
                in: construct,
                relativeTo: origin
            )
            for batch in batches {
                guard let handle = uploadGreedyMesh(batch.mesh, to: renderer) else { continue }
                mergedMeshes.append(handle)
                let bMat = BuildMaterial(rawValue: batch.material.materialId) ?? .concrete
                let matHandle = blockMaterialHandle(bMat, renderer: renderer)
                var inst = LFInstance()
                setModel(&inst, base)
                inst.mesh = handle
                inst.material = matHandle
                inst.color = matHandle != 0 ? (1, 1, 1, 1) : batch.material.colorTuple
                inst.metallic = batch.material.metallicFloat
                inst.roughness = batch.material.roughnessFloat
                instances.append(inst)
            }
        }

        let group = lf_renderer_add_group(renderer, [origin.x, origin.y, origin.z], instances, UInt32(instances.count))
        return (group, mergedMeshes)
    }

    private func blockMaterialHandle(_ material: BuildMaterial, renderer: OpaquePointer) -> UInt32 {
        if let cached = placedParts.blockMaterials[material] { return cached }
        let texSize = 256
        let (albedo, normal) = material.generateTextures(size: texSize)
        var error = [CChar](repeating: 0, count: 256)
        let albedoTex: Int32 = albedo.withUnsafeBufferPointer { buf in
            lf_renderer_create_texture_rgba8(renderer, buf.baseAddress, UInt32(texSize), UInt32(texSize), 1, &error, error.count)
        }
        let normalTex: Int32 = normal.withUnsafeBufferPointer { buf in
            lf_renderer_create_texture_rgba8(renderer, buf.baseAddress, UInt32(texSize), UInt32(texSize), 0, &error, error.count)
        }
        var mat = LFMaterial()
        mat.color = (1, 1, 1, 1)
        mat.metallic = material.metallic
        mat.roughness = material.roughness
        mat.emissive = 0
        mat.normal_strength = 1.0
        mat.shading_model = LF_SHADING_PBR
        mat.albedo_tex = albedoTex
        mat.normal_tex = normalTex
        mat.mr_tex = -1
        mat.emissive_tex = -1
        let handle = lf_renderer_create_material(renderer, &mat, &error, error.count)
        if handle != 0 { placedParts.blockMaterials[material] = handle }
        return handle
    }

    private func uploadGreedyMesh(_ data: MeshData, to renderer: OpaquePointer) -> UInt32? {
        guard data.isValid else { return nil }
        var vertices = [LFVertex](repeating: LFVertex(), count: data.positions.count)
        for i in vertices.indices {
            let p = data.positions[i], n = data.normals[i], uv = data.uvs[i]
            vertices[i].position = (p.x, p.y, p.z)
            vertices[i].normal = (n.x, n.y, n.z)
            vertices[i].uv = (uv.x, uv.y)
        }
        var error = [CChar](repeating: 0, count: 256)
        let handle = vertices.withUnsafeBufferPointer { v in
            data.indices.withUnsafeBufferPointer { idx in
                lf_renderer_create_mesh(
                    renderer, v.baseAddress, UInt32(v.count), idx.baseAddress, UInt32(idx.count),
                    &error, error.count
                )
            }
        }
        return handle != 0 ? handle : nil
    }

    private func appendPiece(_ piece: PartPiece, of part: PlacedPart, at base: Mat4, _ look: PlacedParts.Look,
                             angle: Double = 0, into instances: inout [LFInstance]) {
        guard let handle = meshHandles[piece.mesh] else { return }
        var inst = LFInstance()
        switch piece.motion {
        case .none: setModel(&inst, base * piece.local)
        case .panel(let travel): setModel(&inst, base * Mat4.translation(Vec3(0, look.opening * travel, 0)) * piece.local)
        case .rotor: setModel(&inst, base * piece.local * Mat4.rotationZ(Float(angle)))
        case .glow:
            setModel(&inst, base * piece.local)
            inst.emissive = look.glow
            inst.color = color(piece, of: part)
        case .plcLed:
            setModel(&inst, base * piece.local)
            switch look.plcLed {
            case 2: // RUNNING: bright green
                inst.color = (0.16, 0.94, 0.40, 1.0)
                inst.emissive = 1.0
            case 3: // FAULT / COMPILE ERROR: bright red
                inst.color = (0.96, 0.22, 0.20, 1.0)
                inst.emissive = 1.0
            case 1: // STOPPED (powered): amber
                inst.color = (0.95, 0.68, 0.14, 1.0)
                inst.emissive = 0.85
            default: // NO POWER: dark
                inst.color = (0.14, 0.15, 0.18, 1.0)
                inst.emissive = 0
            }
        case .hmiScreen:
            setModel(&inst, base * piece.local)
            inst.material = look.hmiMaterial
            inst.color = (1, 1, 1, 1)
            inst.emissive = look.hmiMaterial != 0 ? 1.0 : 0.0
        }
        inst.mesh = handle
        if piece.motion != .glow && piece.motion != .plcLed && piece.motion != .hmiScreen {
            inst.color = color(piece, of: part)
        }
        inst.metallic = piece.metallic
        inst.roughness = piece.roughness
        instances.append(inst)
    }

    /// The instances of what is not in the groups.
    func appendPartsApart(eye: SIMD3<Double>, into instances: inout [LFInstance]) {
        let placed = placedParts
        for (id, part) in placed.loose {
            guard let construct = placed.built[id]?.construct, let def = buildCatalog[part.partId] else { continue }
            let base = partMatrix(part, in: construct, relativeTo: eye)
            let angle = rotorAt[PartRef(construct: id, part: part.id)]?.angle ?? 0
            for piece in partPieces(def) where isLoose(piece, of: part) {
                appendPiece(piece, of: part, at: base, .init(), angle: angle, into: &instances)
            }
        }
        for ref in placed.apart {
            guard let construct = placed.built[ref.construct]?.construct, let part = construct.parts.first(where: { $0.id == ref.part }),
                  let def = buildCatalog[part.partId] else { continue }
            let base = partMatrix(part, in: construct, relativeTo: eye)
            let look = PlacedParts.Look(
                opening: gatesAt[ref.construct]?[ref.part] ?? construct.gateOpening(of: part, catalog: buildCatalog) ?? 0,
                glow: lampGlow(ref),
                plcLed: placed.plcLeds[ref] ?? 0,
                hmiMaterial: placed.hmiMaterials[ref] ?? 0
            )
            for piece in partPieces(def) {
                let k = instances.count
                appendPiece(piece, of: part, at: base, look, angle: rotorAt[ref]?.angle ?? 0, into: &instances)
                guard instances.count > k else { continue }
                if buildMode == 2 {
                    instances[k].color = (0.95, 0.22, 0.18, 1.0)
                    instances[k].selected = 1
                    instances[k].emissive = 0.35
                } else {
                    // Of a gate only its panel lights up, which is what moves.
                    let shows: Bool = if case .panel = piece.motion { true } else { def.panel == nil }
                    if shows { instances[k].emissive = max(instances[k].emissive, 0.3) }
                }
            }
        }
    }

    /// The shining lamps nearest the eye, as many as the renderer still takes.
    func appendLampLights(eye: SIMD3<Double>, origin: SIMD3<Double>, into lights: inout [LFLight]) {
        let room = max(0, 64 - lights.count)
        var lit = placedParts.lit
        if lit.count > room {
            func far(_ p: SIMD3<Double>) -> Double { ((p - eye) * (p - eye)).sum() }
            lit = Array(lit.map { (far($0.lamp.at), $0) }.sorted { $0.0 < $1.0 }.prefix(room).map(\.1))
        }
        for (lamp, glow) in lit {
            let at = lamp.at - origin
            var light = LFLight()
            light.kind = LF_LIGHT_POINT
            light.position = (Float(at.x), Float(at.y), Float(at.z))
            light.direction = (0, -1, 0)
            light.range = 16
            light.color = (1.0, 0.82, 0.56)
            light.intensity = 14 * glow
            light.radius = 0.15
            lights.append(light)
        }
    }

    /// Hangs the cables anew whose ends moved.
    private func placeCables(_ renderer: OpaquePointer) {
        let placed = placedParts
        guard !scene.cables.isEmpty || !placed.cables.isEmpty else { return }
        // Each part once, rather than a search for every end.
        var wanted = Set<PartRef>()
        for cable in scene.cables { wanted.formUnion([cable.from.part, cable.to.part]) }
        let ids = Set(wanted.map(\.construct))
        var found: [PartRef: (Construct, PlacedPart)] = [:]
        for construct in scene.constructs where ids.contains(construct.id) {
            for part in construct.parts {
                let ref = PartRef(construct: construct.id, part: part.id)
                if wanted.contains(ref) { found[ref] = (construct, part) }
            }
        }
        var gone = placed.cables
        for cable in scene.cables {
            guard let from = found[cable.from.part], let to = found[cable.to.part] else { continue }
            let pairs = wires(terminal(cable.from, from), terminal(cable.to, to))
            let ends = pairs.flatMap { [$0.0, $0.1] }
            if let old = gone.removeValue(forKey: cable) {
                if old.ends == ends { continue }
                if old.group != 0 { lf_renderer_remove_group(renderer, old.group) }
            }
            var group: UInt32 = 0
            if let origin = ends.first {
                var instances: [LFInstance] = []
                appendWires(pairs, up: up(of: from.0), color: (0.06, 0.06, 0.07, 1), emissive: 0, eye: origin, into: &instances)
                group = lf_renderer_add_group(renderer, [origin.x, origin.y, origin.z], instances, UInt32(instances.count))
            }
            placed.cables[cable] = .init(ends: ends, group: group)
        }
        for (cable, old) in gone {
            if old.group != 0 { lf_renderer_remove_group(renderer, old.group) }
            placed.cables[cable] = nil
        }
    }
}
