import CLavaForgeCMS
import CLavaForgeRender
import Foundation
import LavaForgeCore
import LavaForgeMath

/// One mesh of a build part, and how it moves.
struct PartPiece {
    enum Motion: Equatable {
        case none
        /// Slides up the part's +Y by the opening times this many metres.
        case panel(Float)
        /// Turns about its own Z.
        case rotor
        /// Shines with the power the part gets.
        case glow
        /// Emissive status indicator bar on `logic.plc` (off / amber / green / red).
        case plcLed
        /// GPU-rendered Canvas touchscreen quad on `logic.hmi`.
        case hmiScreen
    }

    var mesh: Int32
    /// Its place in the part's frame.
    var local: Mat4
    var motion: Motion
    var color: [Float]
    var metallic: Float
    var roughness: Float
}

/// Active LMB drag for bulk placement of simple structural blocks.
struct BuildBulkDrag {
    var start: BuildCandidate
    var plane: BuildBulkPlane
    var plan: BuildBulkPlan
}

// MARK: - Build Mode Controller (Engine Extension)

extension Engine {
    /// The meshes a part is drawn with, uploaded when first asked for.
    func partPieces(_ def: PartDef) -> [PartPiece] {
        if let known = buildPartPieces[def.id] { return known }
        var pieces: [PartPiece] = []
        func add(_ name: String, _ data: MeshData, at local: Mat4 = .identity, _ motion: PartPiece.Motion = .none,
                 color: [Float], metallic: Float, roughness: Float) {
            guard let mesh = try? addMesh("build:\(def.id)\(name)", data, simplerFarAway: true) else { return }
            pieces.append(PartPiece(mesh: mesh, local: local, motion: motion, color: color, metallic: metallic, roughness: roughness))
        }
        let parts = (sceneBaseDir ?? URL(fileURLWithPath: FileManager.default.currentDirectoryPath))
            .appendingPathComponent("Parts", isDirectory: true)
        func addSource(_ name: String, _ source: PartMeshSource, _ motion: PartPiece.Motion, color: [Float], metallic: Float, roughness: Float) {
            switch source {
            case .procedural(let key):
                guard let data = ProceduralPartMeshes.generate(key) else { return }
                add(name, data, motion, color: color, metallic: metallic, roughness: roughness)
            case .gltf(let path, let index):
                let url = path.hasPrefix("/") ? URL(fileURLWithPath: path) : parts.appendingPathComponent(path)
                guard let model = try? GLTFModel.load(contentsOf: url), model.meshes.indices.contains(index) else { return }
                add(name, model.meshes[index].data, motion, color: color, metallic: metallic, roughness: roughness)
            case .model(let file):
                // The scene's own Parts folder first, so that a part can be
                // given another look; then the ones that come with the engine.
                let own = parts.appendingPathComponent(file)
                guard let url = FileManager.default.fileExists(atPath: own.path) ? own
                    : Bundle.module.url(forResource: file, withExtension: nil, subdirectory: "Parts") else {
                    log("no model \(file) for \(def.displayName)")
                    return
                }
                let model: GLTFModel
                do { model = try GLTFModel.load(contentsOf: url) } catch {
                    log("\(file): \(error)")
                    return
                }
                let o = def.modelOrigin * kDefaultBuildCellSize
                var worlds: [Mat4] = []
                for node in model.nodes {
                    let world = (node.parent >= 0 ? worlds[node.parent] : .translation(Vec3(o.x, o.y, o.z))) * node.transform.matrix
                    worlds.append(world)
                    guard let mesh = node.mesh.map({ model.meshes[$0] }) else { continue }
                    let motion: PartPiece.Motion = node.name.hasPrefix("rotor") ? .rotor : node.name.hasPrefix("glow") ? .glow : .none
                    add("/" + node.name, mesh.data, at: world, motion,
                        color: [mesh.color.x, mesh.color.y, mesh.color.z, 1], metallic: mesh.metallic, roughness: mesh.roughness)
                }
            }
        }
        addSource("", def.mesh, .none, color: def.defaultColor, metallic: def.metallic, roughness: def.roughness)
        if let panel = def.panel {
            addSource("#panel", panel.mesh, .panel(Float(panel.travel) * kDefaultBuildCellSize),
                      color: panel.color, metallic: panel.metallic, roughness: panel.roughness)
        }
        if def.id == "logic.plc" {
            addSource("#led", .procedural("logic.plc.led"), .plcLed,
                      color: [0.15, 0.15, 0.18, 1], metallic: 0.1, roughness: 0.2)
        }
        if def.id == "logic.hmi" {
            addSource("#screen", .procedural("logic.hmi.screen"), .hmiScreen,
                      color: [1, 1, 1, 1], metallic: 0.0, roughness: 0.25)
        }
        buildPartPieces[def.id] = pieces
        return pieces
    }

    func setBuildTool(active: Bool, mode: UInt8, partId: String,
                      snapCells: UInt8, rot: UInt8, portIndex: UInt8) {
        let unpackedSnap = max(1, min(snapCells & 0x0F, 8))
        let unpackedMat = BuildMaterial(rawValue: (snapCells >> 4) & 0x0F) ?? .concrete

        // Pressing Tab mid-drag bumps portIndex: cycle the 2D drag plane live
        // (`XZ → XY → ZY`) without cancelling the active bulk drag.
        if var drag = buildBulkDrag,
           active == buildActive,
           min(mode, 4) == buildMode,
           partId == buildPartId,
           unpackedSnap == buildSnapCells,
           unpackedMat == buildMaterial,
           rot == buildRot.rawValue,
           portIndex != buildPortIndex
        {
            buildPortIndex = portIndex
            drag.plane = drag.plane.next
            buildBulkDrag = drag
            if let cursor = lastBuildCursor {
                updateBuildBulkDrag(x: cursor.0, y: cursor.1)
            }
            dirty = true
            return
        }

        buildActive = active
        buildMode = min(mode, 4)
        buildGateHover = nil
        buildBulkDrag = nil
        cableFrom = nil
        cableHover = nil
        if !partId.isEmpty, buildCatalog[partId] != nil {
            buildPartId = partId
        }
        buildSnapCells = unpackedSnap
        buildMaterial = unpackedMat
        buildRot = Orientation24(rawValue: rot % 24) ?? .identity
        buildPortIndex = portIndex
        if active {
            sculptActive = false
            sculptDragging = false
            if buildMode != 1 {
                buildRouteStart = nil
                buildRoutePlan = nil
            }
            if let cursor = lastBuildCursor {
                updateBuildHover(x: cursor.0, y: cursor.1)
            }
        } else {
            buildPreview = nil
            buildDeleteHover = nil
            buildGateHover = nil
            cableFrom = nil
            cableHover = nil
            buildRouteStart = nil
            buildRoutePlan = nil
        }
        dirty = true
    }

    /// The closest placed part under the cursor, across all constructs.
    func buildPartHit(_ worldRay: (origin: SIMD3<Double>, dir: SIMD3<Double>)) -> ConstructPartHit? {
        Dictionary(grouping: constructs(along: worldRay), by: \.hostNodeId).compactMap { hostId, group in
            let r = rayInHostSpace(worldRay: worldRay, hostNodeId: hostId)
            return BuildSnapper.raycastParts(rayOrigin: r.origin, rayDir: r.dir, constructs: group, catalog: buildCatalog)
        }.min { $0.distance < $1.distance }
    }

    /// Resolve the world-space ray from normalized viewport coordinates `(x, y)` in `0...1`.
    func buildWorldRay(x: Float, y: Float) -> (origin: SIMD3<Double>, dir: SIMD3<Double>)? {
        guard let ray = viewportRay(x: x, y: y) else { return nil }
        let dir = ray.direction.normalized
        return (
            SIMD3<Double>(Double(ray.origin.x), Double(ray.origin.y), Double(ray.origin.z)),
            SIMD3<Double>(Double(dir.x), Double(dir.y), Double(dir.z))
        )
    }

    /// Find the closest voxel/planet terrain hit across all Voxel nodes (preferring the selected one).
    private func buildTerrainHit(x: Float, y: Float) -> (hostNodeId: Int32, hostPoint: SIMD3<Double>, isPlanet: Bool)? {
        var candidates: [Int32] = []
        if selected >= 0, scene[selected]?.voxel != nil {
            candidates.append(selected)
        }
        for node in scene.nodes where node.voxel != nil && node.id != selected {
            candidates.append(node.id)
        }
        for nodeId in candidates {
            if let hit = raycastVoxel(nodeID: nodeId, x: x, y: y),
               let voxel = scene[nodeId]?.voxel {
                return (
                    hostNodeId: nodeId,
                    hostPoint: SIMD3<Double>(Double(hit.local.x), Double(hit.local.y), Double(hit.local.z)),
                    // `voxel.isPlanet` is any generated world, flat ones too,
                    // where "up" is not away from the middle.
                    isPlanet: cmsVolumes[nodeId].map { lf_cms_planet_radius($0.vol) > 0 } ?? voxel.isPlanet
                )
            }
        }
        // Fallback: intersect horizontal y = 0 ground plane on empty/flat scenes.
        if let ray = buildWorldRay(x: x, y: y), abs(ray.dir.y) > 1e-5 {
            let t = -ray.origin.y / ray.dir.y
            if t > 0.1 && t < 500.0 {
                let p = ray.origin + ray.dir * t
                return (hostNodeId: -1, hostPoint: p, isPlanet: false)
            }
        }
        return nil
    }

    /// Convert a world-space ray into a construct host node's local space (or world space if hostNodeId == -1).
    func rayInHostSpace(
        worldRay: (origin: SIMD3<Double>, dir: SIMD3<Double>),
        hostNodeId: Int32
    ) -> (origin: SIMD3<Double>, dir: SIMD3<Double>) {
        guard hostNodeId >= 0, let world = worldMatrix(of: hostNodeId), let inv = world.inverse else {
            return worldRay
        }
        let o = inv.transformPoint(Vec3(Float(worldRay.origin.x), Float(worldRay.origin.y), Float(worldRay.origin.z)))
        let d = inv.transformDirection(Vec3(Float(worldRay.dir.x), Float(worldRay.dir.y), Float(worldRay.dir.z))).normalized
        return (
            SIMD3<Double>(Double(o.x), Double(o.y), Double(o.z)),
            SIMD3<Double>(Double(d.x), Double(d.y), Double(d.z))
        )
    }

    func updateBuildHover(x: Float, y: Float) {
        lastBuildCursor = (x, y)
        guard let worldRay = buildWorldRay(x: x, y: y) else {
            buildPreview = nil
            buildDeleteHover = nil
            return
        }

        if buildMode == 1 {
            // Auto-Route mode: if a start port is locked, update the live A* route plan.
            buildPreview = nil
            buildDeleteHover = nil
            if let start = buildRouteStart,
               let construct = scene.constructs.first(where: { $0.id == start.constructId }) {
                let r = rayInHostSpace(worldRay: worldRay, hostNodeId: construct.hostNodeId)
                var plan = computeRoutePlan(construct: construct, start: start, ray: r, x: x, y: y)
                if let up = start.upgrade {
                    plan.upgrades.insert(up, at: 0)
                }
                if plan != buildRoutePlan {
                    buildRoutePlan = plan
                    dirty = true
                }
            }
            return
        }

        if buildMode == 2 {
            // Delete mode: raycast placed parts across all constructs.
            buildPreview = nil
            let bestHit = buildPartHit(worldRay)
            if bestHit != buildDeleteHover {
                buildDeleteHover = bestHit
                dirty = true
            }
            return
        }

        buildDeleteHover = nil
        if buildMode == 3 {
            buildPreview = nil
            let hit = operableHit(worldRay)
            let screen = hit.flatMap { hmi.screenPixel(worldRay: worldRay, hit: $0, engine: self) }
            hmi.hover(screen == nil ? nil : hit?.ref, at: screen.map { SIMD2($0.px, $0.py) }, pointing: false, engine: self)
            if hit != buildGateHover {
                buildGateHover = hit
                dirty = true
            }
            return
        }
        if buildMode == 4 {
            buildPreview = nil
            hoverCable(buildPartHit(worldRay))
            return
        }
        let terrain = buildTerrainHit(x: x, y: y)
        let hostId = terrain?.hostNodeId ?? -1
        let r = rayInHostSpace(worldRay: worldRay, hostNodeId: hostId)
        let hostConstructs = constructs(along: worldRay, ports: true).filter { $0.hostNodeId == hostId }
        let candidate = BuildSnapper.snap(
            partId: buildPartId,
            requestedRot: buildRot,
            portIndex: buildPortIndex,
            snapCells: Int32(buildSnapCells),
            rayOrigin: r.origin,
            rayDir: r.dir,
            constructs: hostConstructs,
            catalog: buildCatalog,
            terrainHit: terrain,
            around: placedParts(of:from:to:)
        )
        if candidate != buildPreview {
            buildPreview = candidate
            dirty = true
        }
    }

    /// The nearest part along the ray, if it is one to operate.
    func operableHit(_ worldRay: (origin: SIMD3<Double>, dir: SIMD3<Double>)) -> ConstructPartHit? {
        buildPartHit(worldRay).flatMap { gate($0) == nil && !isTurbine($0) && !isPLC($0) && !isHMI($0) ? nil : $0 }
    }

    /// A press on a part that does something. A gate is held from then on:
    /// `releaseGate` ends it.
    func operate(_ hit: ConstructPartHit, x: Float, y: Float) {
        if isHMI(hit) {
            if let worldRay = buildWorldRay(x: x, y: y),
               let at = hmi.screenPixel(worldRay: worldRay, hit: hit, engine: self) {
                hmi.press(hit.ref, at: SIMD2(at.px, at.py), engine: self)
            }
        } else if isPLC(hit) {
            let cid = hit.ref.label
            outbox?.sendUnreliable { $0.openPlc(controllerId: cid) }
        } else if isTurbine(hit) {
            toggleTurbine(hit.ref)
        } else if let (construct, part, _) = gate(hit) {
            gateDrag = (hit, construct.gateOpening(of: part, catalog: buildCatalog) ?? 0,
                        heightAtGate(hit, x: x, y: y) ?? 0, Authoring(scene: authored, selected: selected))
        }
    }

    func buildClick(x: Float, y: Float) {
        updateBuildHover(x: x, y: y)

        if buildMode == 1 {
            handleRouteClick(x: x, y: y)
            return
        }

        if buildMode == 4 {
            clickCable()
            return
        }

        if buildMode == 3 {
            if let hit = buildGateHover { operate(hit, x: x, y: y) }
            return
        }

        if buildMode == 2 {
            guard let hit = buildDeleteHover else { return }
            let before = Authoring(scene: authored, selected: selected)
            authored.updateConstruct(hit.constructId) { c in
                _ = c.remove(partInstanceId: hit.partInstanceId)
            }
            // Drop empty constructs so the scene stays clean.
            if let idx = authored.constructIndex(of: hit.constructId), authored.constructs[idx].parts.isEmpty {
                authored.removeConstruct(hit.constructId)
            }
            authored.pruneCables()
            scene.constructs = authored.constructs
            scene.cables = authored.cables
            syncConstructPipesToFloods()
            history.record(
                before: before,
                after: Authoring(scene: authored, selected: selected),
                label: "Delete Part",
                now: ProcessInfo.processInfo.systemUptime
            )
            buildDeleteHover = nil
            updateBuildHover(x: x, y: y)
            dirty = true
            return
        }

        guard let candidate = buildPreview, candidate.isValid else { return }

        // Simple structural blocks (cubes, foundations, dam walls) enter
        // drag-to-bulk-place on LMB down and commit on LMB up; a quick click
        // still places a single block.
        if let def = buildCatalog[candidate.partId], def.isBulkPlaceable {
            let existing: Construct? = switch candidate.anchor {
            case .existingConstruct(let cid): scene.constructs.first { $0.id == cid }
            case .newConstruct: nil
            }
            if let plan = BuildBulkPlan.plan(
                partId: candidate.partId,
                startCell: candidate.cell,
                endCell: candidate.cell,
                rot: candidate.rot,
                cellSize: candidate.cellSize,
                construct: existing,
                catalog: buildCatalog
            ) {
                buildBulkDrag = BuildBulkDrag(
                    start: candidate,
                    plane: BuildBulkPlane.forSnapFace(candidate.snapFace),
                    plan: plan
                )
                dirty = true
                return
            }
        }

        let before = Authoring(scene: authored, selected: selected)
        switch candidate.anchor {
        case .existingConstruct(let cid):
            authored.updateConstruct(cid) { c in
                _ = c.place(partId: candidate.partId, at: candidate.cell, rot: candidate.rot, catalog: buildCatalog)
            }
        case .newConstruct(let hostNodeId, let origin, let orientation):
            let cid = authored.addConstruct(
                name: "Construct \(authored.constructs.count + 1)",
                hostNodeId: hostNodeId,
                origin: origin,
                orientation: orientation,
                cellSize: candidate.cellSize
            )
            authored.updateConstruct(cid) { c in
                _ = c.place(partId: candidate.partId, at: candidate.cell, rot: candidate.rot, catalog: buildCatalog)
            }
        }
        scene.constructs = authored.constructs
        syncConstructPipesToFloods()
        history.record(
            before: before,
            after: Authoring(scene: authored, selected: selected),
            label: "Place Part",
            now: ProcessInfo.processInfo.systemUptime
        )
        updateBuildHover(x: x, y: y)
        dirty = true
    }

    // MARK: - Bulk Placement Drag

    /// Reference construct frame (existing or virtual new construct) for `candidate`.
    private func bulkRefConstruct(for candidate: BuildCandidate) -> (construct: Construct, existing: Construct?) {
        switch candidate.anchor {
        case .existingConstruct(let cid):
            if let existing = scene.constructs.first(where: { $0.id == cid }) {
                return (existing, existing)
            }
            let fallback = Construct(
                id: cid, hostNodeId: -1, origin: candidate.hostPreviewCenter,
                orientation: candidate.hostConstructOrientation, cellSize: candidate.cellSize
            )
            return (fallback, nil)
        case .newConstruct(let hostNodeId, let origin, let orientation):
            let virtual = Construct(
                id: 0, hostNodeId: hostNodeId, origin: origin,
                orientation: orientation, cellSize: candidate.cellSize
            )
            return (virtual, nil)
        }
    }

    func updateBuildBulkDrag(x: Float, y: Float) {
        lastBuildCursor = (x, y)
        guard var drag = buildBulkDrag,
              let def = buildCatalog[drag.start.partId],
              let worldRay = buildWorldRay(x: x, y: y)
        else { return }

        let (ref, existing) = bulkRefConstruct(for: drag.start)
        let rHost = rayInHostSpace(worldRay: worldRay, hostNodeId: ref.hostNodeId)
        let localOrigin = ref.rotateToLocal(rHost.origin - ref.originVec)
        let localDir = ref.rotateToLocal(rHost.dir)

        let endCell = BuildBulkPlan.targetCell(
            startCell: drag.start.cell,
            rot: drag.start.rot,
            cellSize: drag.start.cellSize,
            part: def,
            plane: drag.plane,
            localRayOrigin: localOrigin,
            localRayDir: localDir
        )
        guard let nextPlan = BuildBulkPlan.plan(
            partId: drag.start.partId,
            startCell: drag.start.cell,
            endCell: endCell,
            rot: drag.start.rot,
            cellSize: drag.start.cellSize,
            construct: existing,
            catalog: buildCatalog
        ) else { return }

        if nextPlan != drag.plan {
            drag.plan = nextPlan
            buildBulkDrag = drag
            dirty = true
        }
    }

    func commitBuildBulkDrag() {
        guard let drag = buildBulkDrag else { return }
        buildBulkDrag = nil
        let validItems = drag.plan.items.filter(\.isValid)
        guard !validItems.isEmpty else {
            dirty = true
            return
        }

        let before = Authoring(scene: authored, selected: selected)
        let cid: UInt32
        switch drag.start.anchor {
        case .existingConstruct(let existingId):
            cid = existingId
        case .newConstruct(let hostNodeId, let origin, let orientation):
            cid = authored.addConstruct(
                name: "Construct \(authored.constructs.count + 1)",
                hostNodeId: hostNodeId,
                origin: origin,
                orientation: orientation,
                cellSize: drag.start.cellSize
            )
        }

        let matState: PartState? = buildMaterial == .concrete ? nil : PartState(material: buildMaterial.rawValue)
        var placedCount = 0
        authored.updateConstruct(cid) { c in
            placedCount = c.placeBulk(
                partId: drag.plan.partId,
                cells: validItems.map(\.cell),
                rot: drag.plan.rot,
                state: matState,
                catalog: buildCatalog
            )
        }
        guard placedCount > 0 else {
            dirty = true
            return
        }

        scene.constructs = authored.constructs
        syncConstructPipesToFloods()
        history.record(
            before: before,
            after: Authoring(scene: authored, selected: selected),
            label: placedCount == 1 ? "Place Part" : "Place \(placedCount) Parts",
            now: ProcessInfo.processInfo.systemUptime
        )
        if let cursor = lastBuildCursor {
            updateBuildHover(x: cursor.0, y: cursor.1)
        }
        dirty = true
    }

    // MARK: - Instanced Rendering & Ghost Preview Overlay

    /// Where a part is in the world, from `eye`.
    func partMatrix(_ part: PlacedPart, in construct: Construct, relativeTo eye: SIMD3<Double>) -> Mat4 {
        let host = construct.hostNodeId >= 0 ? (worldMatrix(of: construct.hostNodeId) ?? .identity) : .identity
        if host == .identity { return construct.partMatrixRelative(to: eye, part: part) }
        return (host * construct.partMatrixRelative(to: .zero, part: part)).relative(to: eye)
    }

    /// The build parts that are not in the renderer's groups (`syncParts`),
    /// and the live ghost preview when Build mode is active.
    func appendConstructInstances(
        relative: Bool,
        origin: SIMD3<Double>,
        into instances: inout [LFInstance]
    ) {
        let eye = relative ? origin : .zero
        func placed(_ part: PlacedPart, in construct: Construct) -> Mat4 {
            partMatrix(part, in: construct, relativeTo: eye)
        }
        func add(_ piece: PartPiece, _ model: Mat4, _ change: (inout LFInstance) -> Void) {
            guard let handle = meshHandles[piece.mesh] else { return }
            var inst = LFInstance()
            setModel(&inst, model)
            inst.mesh = handle
            inst.color = (piece.color[0], piece.color[1], piece.color[2], piece.color[3])
            inst.metallic = piece.metallic
            inst.roughness = piece.roughness
            change(&inst)
            instances.append(inst)
        }

        appendPartsApart(eye: eye, into: &instances)
        appendCableGhost(eye: eye, into: &instances)

        // Multi-block ghost preview while dragging bulk structural placement.
        if buildActive, buildMode == 0, let drag = buildBulkDrag, let def = buildCatalog[drag.plan.partId] {
            let (ref, _) = bulkRefConstruct(for: drag.start)
            let pieces = partPieces(def)
            for item in drag.plan.items {
                let base = placed(
                    PlacedPart(id: 0, partId: drag.plan.partId, cell: item.cell, rot: drag.plan.rot),
                    in: ref
                )
                for piece in pieces {
                    add(piece, base * piece.local) { inst in
                        inst.color = item.isValid ? (0.25, 0.88, 0.52, 0.85) : (0.95, 0.25, 0.22, 0.85)
                        inst.emissive = 0.25
                        inst.metallic = 0.1
                        inst.roughness = 0.5
                    }
                }
            }
        } else if buildActive, buildMode == 0, let preview = buildPreview, let def = buildCatalog[preview.partId] {
            let hostId: Int32 = switch preview.anchor {
            case .existingConstruct(let cid): scene.constructs.first { $0.id == cid }?.hostNodeId ?? -1
            case .newConstruct(let id, _, _): id
            }
            let hostMat = hostId >= 0 ? (worldMatrix(of: hostId) ?? .identity) : .identity
            let q = (preview.hostConstructOrientation * preview.rot.quat).normalized
            let pos = hostMat == .identity ? preview.hostPreviewCenter - eye : preview.hostPreviewCenter
            var base = Mat4.translation(Vec3(Float(pos.x), Float(pos.y), Float(pos.z))) * q.matrix
            if hostMat != .identity {
                base = hostMat * base
                if relative { base = base.relative(to: eye) }
            }
            for piece in partPieces(def) {
                add(piece, base * piece.local) { inst in
                    inst.color = preview.isValid ? (0.25, 0.88, 0.52, 0.85) : (0.95, 0.25, 0.22, 0.85)
                    inst.emissive = 0.25
                    inst.metallic = 0.1
                    inst.roughness = 0.5
                }
            }
        }

        // Multi-segment ghost preview while Auto-Routing pipes.
        if buildActive, buildMode == 1, let plan = buildRoutePlan, plan.isValid,
           let construct = scene.constructs.first(where: { $0.id == plan.constructId }) {
            for p in plan.placements + plan.upgrades.flatMap(\.replacements) {
                guard let def = buildCatalog[p.partId] else { continue }
                let base = placed(PlacedPart(id: 0, partId: p.partId, cell: p.cell, rot: p.rot), in: construct)
                for piece in partPieces(def) {
                    add(piece, base * piece.local) { inst in
                        inst.color = (0.22, 0.85, 0.95, 0.85)
                        inst.emissive = 0.28
                        inst.metallic = 0.15
                        inst.roughness = 0.45
                    }
                }
            }
        }
    }

    func setModel(_ inst: inout LFInstance, _ model: Mat4) {
        let floats = model.floats
        withUnsafeMutableBytes(of: &inst.model) { dst in
            floats.withUnsafeBytes { src in dst.copyMemory(from: src) }
        }
    }

    /// Append wireframe cell bounds and open-port indicators while Build mode is active.
    func appendBuildOverlay(into depthLines: inout [LFOverlayVertex]) {
        guard buildActive else { return }

        depthLines += finder.portMarks ?? portMarks()

        // Draw overall wireframe box around bulk placement drag preview.
        if buildMode == 0, let drag = buildBulkDrag {
            let plan = drag.plan
            let valid = plan.validCount
            let wireColor: (Float, Float, Float, Float) = valid == plan.items.count
                ? (0.20, 0.95, 0.55, 0.95)
                : valid > 0 ? (0.98, 0.78, 0.20, 0.95) : (1.0, 0.25, 0.20, 0.95)
            let (ref, _) = bulkRefConstruct(for: drag.start)
            let cs = Double(plan.cellSize)
            let half = cs * 0.5
            let lo = plan.boundsMin, hi = plan.boundsMax
            let localCenter = SIMD3<Double>(
                (Double(lo.x + hi.x) * 0.5 + 0.5) * cs,
                (Double(lo.y + hi.y) * 0.5 + 0.5) * cs,
                (Double(lo.z + hi.z) * 0.5 + 0.5) * cs
            )
            let center = ref.originVec + ref.rotateToHost(localCenter)
            let ax = ref.rotateToHost(SIMD3(half * Double(hi.x - lo.x + 1), 0, 0))
            let ay = ref.rotateToHost(SIMD3(0, half * Double(hi.y - lo.y + 1), 0))
            let az = ref.rotateToHost(SIMD3(0, 0, half * Double(hi.z - lo.z + 1)))
            let corners: [SIMD3<Double>] = [
                center - ax - ay - az, center + ax - ay - az,
                center + ax + ay - az, center - ax + ay - az,
                center - ax - ay + az, center + ax - ay + az,
                center + ax + ay + az, center - ax + ay + az,
            ]
            let edges: [(Int, Int)] = [
                (0,1),(1,2),(2,3),(3,0),
                (4,5),(5,6),(6,7),(7,4),
                (0,4),(1,5),(2,6),(3,7),
            ]
            for (i, j) in edges {
                let p0 = corners[i], p1 = corners[j]
                depthLines.append(LFOverlayVertex(position: (Float(p0.x), Float(p0.y), Float(p0.z)), color: wireColor))
                depthLines.append(LFOverlayVertex(position: (Float(p1.x), Float(p1.y), Float(p1.z)), color: wireColor))
            }
        } else if buildMode == 0, let preview = buildPreview, let def = buildCatalog[preview.partId] {
            let wireColor: (Float, Float, Float, Float) = preview.isValid
                ? (0.20, 0.95, 0.45, 0.95)
                : (1.0, 0.25, 0.20, 0.95)
            let cs = Double(preview.cellSize)
            let half = cs * 0.5
            let q = preview.hostConstructOrientation
            let temp = Construct(id: 0, origin: preview.hostPreviewCenter, orientation: q, cellSize: preview.cellSize)
            // Of a wall its solid boxes: its hundreds of cells hide it.
            var boxes = def.solids ?? def.footprint.map { CellBox($0, $0) }
            if let panel = def.panel { boxes.append(panel.cells) }
            for cells in boxes {
                let a = preview.rot.rotate(cells.lo), b = preview.rot.rotate(cells.hi)
                let center = preview.hostPreviewCenter + temp.rotateToHost(
                    SIMD3<Double>(Double(a.x + b.x), Double(a.y + b.y), Double(a.z + b.z)) * half
                )
                let ax = temp.rotateToHost(SIMD3(half * Double(abs(a.x - b.x) + 1), 0, 0))
                let ay = temp.rotateToHost(SIMD3(0, half * Double(abs(a.y - b.y) + 1), 0))
                let az = temp.rotateToHost(SIMD3(0, 0, half * Double(abs(a.z - b.z) + 1)))
                let corners: [SIMD3<Double>] = [
                    center - ax - ay - az, center + ax - ay - az,
                    center + ax + ay - az, center - ax + ay - az,
                    center - ax - ay + az, center + ax - ay + az,
                    center + ax + ay + az, center - ax + ay + az,
                ]
                let edges: [(Int, Int)] = [
                    (0,1),(1,2),(2,3),(3,0),
                    (4,5),(5,6),(6,7),(7,4),
                    (0,4),(1,5),(2,6),(3,7),
                ]
                for (i, j) in edges {
                    let p0 = corners[i], p1 = corners[j]
                    depthLines.append(LFOverlayVertex(position: (Float(p0.x), Float(p0.y), Float(p0.z)), color: wireColor))
                    depthLines.append(LFOverlayVertex(position: (Float(p1.x), Float(p1.y), Float(p1.z)), color: wireColor))
                }
            }
        }
    }

    /// Cyan crosses on the open ports, so that it is clear where a part snaps
    /// to. Kept until something is built.
    private func portMarks() -> [LFOverlayVertex] {
        var marks: [LFOverlayVertex] = []
        let portColor: (Float, Float, Float, Float) = (0.20, 0.85, 1.0, 0.9)
        for construct in scene.constructs {
            let cs = Double(construct.cellSize)
            let half = cs * 0.5
            let r = cs * 0.28
            for open in openPorts(of: construct) {
                let c = construct.cellCenterInHost(open.cell)
                let d = SIMD3<Double>(Double(open.dir.vector.x), Double(open.dir.vector.y), Double(open.dir.vector.z))
                let p = c + construct.rotateToHost(d * half)
                let ref: SIMD3<Double> = abs(d.y) < 0.9 ? SIMD3(0, 1, 0) : SIMD3(1, 0, 0)
                let u = construct.rotateToHost(SIMD3(
                    ref.y * d.z - ref.z * d.y,
                    ref.z * d.x - ref.x * d.z,
                    ref.x * d.y - ref.y * d.x
                )) * r
                let v = construct.rotateToHost(SIMD3(
                    d.y * (ref.x * d.y - ref.y * d.x) - d.z * (ref.z * d.x - ref.x * d.z),
                    d.z * (ref.y * d.z - ref.z * d.y) - d.x * (ref.x * d.y - ref.y * d.x),
                    d.x * (ref.z * d.x - ref.x * d.z) - d.y * (ref.y * d.z - ref.z * d.y)
                )) * r
                let a0 = p - u, a1 = p + u
                let b0 = p - v, b1 = p + v
                marks.append(LFOverlayVertex(position: (Float(a0.x), Float(a0.y), Float(a0.z)), color: portColor))
                marks.append(LFOverlayVertex(position: (Float(a1.x), Float(a1.y), Float(a1.z)), color: portColor))
                marks.append(LFOverlayVertex(position: (Float(b0.x), Float(b0.y), Float(b0.z)), color: portColor))
                marks.append(LFOverlayVertex(position: (Float(b1.x), Float(b1.y), Float(b1.z)), color: portColor))
            }
        }
        finder.portMarks = marks
        return marks
    }

    // MARK: - Auto-Route Helpers

    private func handleRouteClick(x: Float, y: Float) {
        guard let worldRay = buildWorldRay(x: x, y: y) else { return }

        // Second click: commit the active route plan as one atomic Undo step.
        if let plan = buildRoutePlan, plan.isValid {
            let before = Authoring(scene: authored, selected: selected)
            var applied = false
            authored.updateConstruct(plan.constructId) { c in
                applied = c.applyRoute(plan, catalog: buildCatalog)
            }
            if applied {
                scene.constructs = authored.constructs
                syncConstructPipesToFloods()
                history.record(
                    before: before,
                    after: Authoring(scene: authored, selected: selected),
                    label: "Route Pipe",
                    now: ProcessInfo.processInfo.systemUptime
                )
            }
            buildRouteStart = nil
            buildRoutePlan = nil
            dirty = true
            return
        }

        // First click: pick an open water port or tap into the side of an existing straight pipe/tee.
        var bestPort: (construct: Construct, port: WorldPort, dist: Double)?
        for construct in scene.constructs where !construct.parts.isEmpty {
            let r = rayInHostSpace(worldRay: worldRay, hostNodeId: construct.hostNodeId)
            let cs = Double(construct.cellSize)
            for open in openPorts(of: construct, kind: .water) {
                let p = construct.cellCenterInHost(open.cell) + construct.rotateToHost(
                    SIMD3<Double>(Double(open.dir.vector.x), Double(open.dir.vector.y), Double(open.dir.vector.z)) * (cs * 0.5)
                )
                let toP = p - r.origin
                let t = toP.x * r.dir.x + toP.y * r.dir.y + toP.z * r.dir.z
                guard t > 0.05 && t < 120.0 else { continue }
                let diff = p - (r.origin + r.dir * t)
                let d = sqrt(diff.x * diff.x + diff.y * diff.y + diff.z * diff.z)
                guard d <= max(cs * 1.15, t * 0.025) else { continue }
                if bestPort == nil || d < bestPort!.dist {
                    bestPort = (construct, open, d)
                }
            }
        }
        if let bp = bestPort {
            buildRouteStart = (bp.construct.id, bp.port.neighborCell, bp.port.dir, nil)
            buildRoutePlan = nil
            dirty = true
            return
        }

        // Otherwise check if clicking the side of an existing straight pipe or tee to branch off.
        let hostGroups = Dictionary(grouping: constructs(along: worldRay), by: \.hostNodeId)
        for (hostId, group) in hostGroups {
            let r = rayInHostSpace(worldRay: worldRay, hostNodeId: hostId)
            if let hit = BuildSnapper.raycastParts(rayOrigin: r.origin, rayDir: r.dir, constructs: group, catalog: buildCatalog),
               let construct = scene.constructs.first(where: { $0.id == hit.constructId }),
               let up = PipeRouter.planTapUpgrade(
                   in: construct,
                   partInstanceId: hit.partInstanceId,
                   tapCell: hit.cell,
                   branchDir: hit.faceNormal,
                   catalog: buildCatalog
               ) {
                buildRouteStart = (construct.id, hit.cell + hit.faceNormal.delta, hit.faceNormal, up)
                buildRoutePlan = nil
                dirty = true
                return
            }
        }
    }

    private func computeRoutePlan(
        construct: Construct,
        start: (constructId: UInt32, startCell: Cell3, startDir: CardinalDir, upgrade: JunctionUpgrade?),
        ray: (origin: SIMD3<Double>, dir: SIMD3<Double>),
        x: Float,
        y: Float
    ) -> PipeRoutePlan {
        let cs = Double(construct.cellSize)

        // 1. Check if hovering another open water port on this construct.
        var bestPort: (port: WorldPort, dist: Double)?
        for open in openPorts(of: construct, kind: .water) {
            if open.neighborCell == start.startCell && open.dir == start.startDir { continue }
            let p = construct.cellCenterInHost(open.cell) + construct.rotateToHost(
                SIMD3<Double>(Double(open.dir.vector.x), Double(open.dir.vector.y), Double(open.dir.vector.z)) * (cs * 0.5)
            )
            let toP = p - ray.origin
            let t = toP.x * ray.dir.x + toP.y * ray.dir.y + toP.z * ray.dir.z
            guard t > 0.05 && t < 120.0 else { continue }
            let diff = p - (ray.origin + ray.dir * t)
            let d = sqrt(diff.x * diff.x + diff.y * diff.y + diff.z * diff.z)
            guard d <= max(cs * 1.15, t * 0.025) else { continue }
            if bestPort == nil || d < bestPort!.dist {
                bestPort = (open, d)
            }
        }
        if let target = bestPort?.port {
            return PipeRouter.route(
                in: construct,
                startCell: start.startCell,
                startDir: start.startDir,
                goalCell: target.neighborCell,
                goalExitDir: target.dir.opposite,
                catalog: buildCatalog
            )
        }

        // 2. Check if hovering the side of a straight pipe/tee to auto-tee into it.
        if let hit = BuildSnapper.raycastParts(rayOrigin: ray.origin, rayDir: ray.dir, constructs: [construct], catalog: buildCatalog),
           let goalUp = PipeRouter.planTapUpgrade(
               in: construct,
               partInstanceId: hit.partInstanceId,
               tapCell: hit.cell,
               branchDir: hit.faceNormal,
               catalog: buildCatalog
           ) {
            var plan = PipeRouter.route(
                in: construct,
                startCell: start.startCell,
                startDir: start.startDir,
                goalCell: hit.cell + hit.faceNormal.delta,
                goalExitDir: hit.faceNormal.opposite,
                catalog: buildCatalog
            )
            if plan.isValid {
                plan.upgrades.append(goalUp)
            }
            return plan
        }

        // 3. Fallback: intersect horizontal plane through `start.startCell` in construct-local space.
        let startHost = construct.cellCenterInHost(start.startCell)
        let upHost = construct.rotateToHost(SIMD3<Double>(0, 1, 0))
        let denom = ray.dir.x * upHost.x + ray.dir.y * upHost.y + ray.dir.z * upHost.z
        var goalCell = start.startCell
        if abs(denom) > 1e-4 {
            let diff = startHost - ray.origin
            let t = (diff.x * upHost.x + diff.y * upHost.y + diff.z * upHost.z) / denom
            if t > 0.1 && t < 80.0 {
                let pt = ray.origin + ray.dir * t
                goalCell = construct.hostPointToCell(pt)
                // Keep y locked to startCell.y on the horizontal routing plane.
                goalCell.y = start.startCell.y
            }
        }
        return PipeRouter.route(
            in: construct,
            startCell: start.startCell,
            startDir: start.startDir,
            goalCell: goalCell,
            goalExitDir: nil,
            catalog: buildCatalog
        )
    }

    // MARK: - Gates

    private func gate(_ hit: ConstructPartHit) -> (Construct, PlacedPart, SlidingPanel)? {
        guard let construct = scene.constructs.first(where: { $0.id == hit.constructId }),
              let part = construct.parts.first(where: { $0.id == hit.partInstanceId }),
              let panel = buildCatalog[part.partId]?.panel else { return nil }
        return (construct, part, panel)
    }

    /// How far up the gate's own axis the cursor points, in metres.
    private func heightAtGate(_ hit: ConstructPartHit, x: Float, y: Float) -> Double? {
        guard let worldRay = buildWorldRay(x: x, y: y), let (construct, part, _) = gate(hit) else { return nil }
        let r = rayInHostSpace(worldRay: worldRay, hostNodeId: construct.hostNodeId)
        let v = part.rot.rotate(CardinalDir.posY).vector
        let up = construct.rotateToHost(SIMD3(Double(v.x), Double(v.y), Double(v.z)))
        // Where the axis through the point first touched passes the ray closest.
        let w = hit.hostPoint - r.origin
        let along = (r.dir * up).sum(), across = 1 - along * along
        guard across > 1e-3 else { return nil } // looking down the axis
        return ((w * r.dir).sum() * along - (w * up).sum()) / across
    }

    func dragGate(x: Float, y: Float) {
        guard let drag = gateDrag, let (_, _, panel) = gate(drag.hit),
              let height = heightAtGate(drag.hit, x: x, y: y) else { return }
        let travel = Double(panel.travel) * Double(kDefaultBuildCellSize)
        let opening = Double(drag.opening) + (height - drag.height) / travel
        setGate(drag.hit.constructId, drag.hit.partInstanceId, Float((opening * 20).rounded() / 20))
    }

    /// A click without a drag opens a shut gate, and shuts one open at all.
    func releaseGate(clicked: Bool) {
        guard let drag = gateDrag else { return }
        gateDrag = nil
        if clicked { setGate(drag.hit.constructId, drag.hit.partInstanceId, drag.opening > 0 ? 0 : 1) }
        let after = Authoring(scene: authored, selected: selected)
        guard after != drag.before else { return }
        history.record(before: drag.before, after: after, label: "Move Gate", now: ProcessInfo.processInfo.systemUptime)
    }

    /// Opens a gate that is shut, or shuts it. False when `ref` is none.
    func turnGate(_ ref: PartRef) -> Bool {
        guard let (construct, part) = scene.part(ref), let opening = construct.gateOpening(of: part, catalog: buildCatalog) else { return false }
        let before = Authoring(scene: authored, selected: selected)
        guard setGate(ref.construct, ref.part, opening > 0 ? 0 : 1) else { return false }
        history.record(before: before, after: Authoring(scene: authored, selected: selected), label: "Move Gate",
                       now: ProcessInfo.processInfo.systemUptime)
        return true
    }

    /// Sets where a gate goes; moveGates takes it there.
    @discardableResult
    func setGate(_ constructId: UInt32, _ partId: UInt32, _ opening: Float) -> Bool {
        var found = false
        authored.updateConstruct(constructId) { c in
            guard let k = c.parts.firstIndex(where: { $0.id == partId }), buildCatalog[c.parts[k].partId]?.panel != nil
            else { return }
            found = true
            var state = c.parts[k].state ?? PartState()
            state.openFraction = min(max(opening, 0), 1)
            c.parts[k].state = state
        }
        if found {
            scene.constructs = authored.constructs
            dirty = true
        }
        return found
    }

    /// Moves the panels towards where the scene sets them. One not seen
    /// before, on opening a scene or placing a gate, is there already.
    func moveGates(_ delta: Double) {
        guard gatesMoving || gatesOf != scene.constructs else { return }
        gatesOf = scene.constructs
        gatesMoving = false
        var at: GateOpenings = [:]
        for construct in scene.constructs {
            for part in construct.parts {
                guard let panel = buildCatalog[part.partId]?.panel,
                      let set = construct.gateOpening(of: part, catalog: buildCatalog) else { continue }
                let was = gatesAt[construct.id]?[part.id] ?? set
                // 0.5 m/s, as heavy as it looks and slow enough to watch.
                let step = Float(0.5 * delta) / (Float(panel.travel) * construct.cellSize)
                let now = abs(set - was) <= step ? set : was + (set > was ? step : -step)
                at[construct.id, default: [:]][part.id] = now
                if now != set { gatesMoving = true }
                if now != was { dirty = true }
            }
        }
        gatesAt = at
    }

    /// Where the water takes the panels to be: in steps of an eighth of a
    /// metre while they move, as each is an edit it has to work through.
    private var gatesInWater: GateOpenings {
        guard gatesMoving else { return gatesAt }
        var out = gatesAt
        for construct in scene.constructs where out[construct.id] != nil {
            for part in construct.parts {
                guard let at = out[construct.id]?[part.id], let panel = buildCatalog[part.partId]?.panel,
                      at != construct.gateOpening(of: part, catalog: buildCatalog) else { continue }
                let steps = Float(panel.travel) * construct.cellSize * 8
                out[construct.id]?[part.id] = (at * steps).rounded() / steps
            }
        }
        return out
    }

    // MARK: - Structures in the Water

    /// Tell each volume's water which structures stand on it, whenever they
    /// changed: by the build tool, an undo, an agent, or a scene opening.
    /// Called every frame, which costs an array's identity check: the scene's
    /// constructs keep their storage until something changes them.
    func followStructures() {
        guard Self.hybridWater else { return }
        let gates = gatesInWater
        // Pipes and turbines too: opening a scene or an agent's edit built
        // them without anyone telling the water. (Not by `structuresTold`:
        // a volume is told of its structures as it loads, before its flood.)
        let volumes = cmsVolumes.filter { !$0.value.loadFailed }.mapValues(\.vol)
        if pipesTold.volumes != volumes || pipesTold.constructs != scene.constructs {
            pipesTold = (volumes, scene.constructs)
            syncConstructPipesToFloods()
        }
        for (id, entry) in cmsVolumes where !entry.loadFailed {
            guard structuresTold[id]?.vol != entry.vol || structuresTold[id]?.constructs != scene.constructs
                || structuresTold[id]?.gates != gates else { continue }
            tellStructures(id, entry.vol)
        }
    }

    func tellStructures(_ id: Int32, _ vol: OpaquePointer) {
        guard Self.hybridWater else { return }
        let gates = gatesInWater
        structuresTold[id] = (vol, scene.constructs, gates)
        let solids = scene.constructs.filter { $0.hostNodeId == id }.flatMap {
            $0.solidBoxes(catalog: buildCatalog, openings: gates[$0.id] ?? [:])
        }.map { box in
            func f(_ v: SIMD3<Double>) -> (Float, Float, Float) { (Float(v.x), Float(v.y), Float(v.z)) }
            return LFCmsSolid(centre: (box.centre.x, box.centre.y, box.centre.z),
                              axes: (f(box.axes[0]), f(box.axes[1]), f(box.axes[2])), half: f(box.half))
        }
        if lf_cms_set_solids(vol, solids, UInt32(solids.count)) != 0 {
            wakeFloodForEdit(id)
            dirty = true
        }
    }

    // MARK: - Live PipeNetwork Coupling & Ballistic Stream Overlay

    /// Compile constructs hosted on each active or pipe-bearing voxel/planet node and push topology to `CLavaForgeCMS`.
    func syncConstructPipesToFloods() {
        var hostIds = Set(floods.keys)
        for c in scene.constructs where c.hostNodeId >= 0 {
            hostIds.insert(c.hostNodeId)
        }
        for nodeId in hostIds {
            guard let entry = cmsVolumes[nodeId] else { continue }
            let hostConstructs = scene.constructs.filter { $0.hostNodeId == nodeId }
            let planetRadius = lf_cms_planet_radius(entry.vol)
            let isPlanet = planetRadius > 0.0
            let compiled = PipeNetworkCompiler.compile(
                constructs: hostConstructs,
                catalog: buildCatalog,
                isPlanet: isPlanet,
                planetRadius: planetRadius
            )
            // Spin up and wake the flood automatically when a hydraulic pipe network exists.
            let floodHandle: OpaquePointer
            if let existing = floods[nodeId] {
                floodHandle = existing.handle
            } else if !compiled.isEmpty, let created = ensureFlood(nodeId) {
                floodHandle = created
            } else {
                continue
            }
            let cNodes: [LFCmsPipeNode] = compiled.nodes.map { n in
                LFCmsPipeNode(
                    id: n.id,
                    kind: n.kind,
                    pos: (n.pos.x, n.pos.y, n.pos.z),
                    nozzle_dir: (n.nozzleDir.x, n.nozzleDir.y, n.nozzleDir.z),
                    tank_area: n.tankArea,
                    tank_base_elev: n.tankBaseElev,
                    tank_top_elev: n.tankTopElev,
                    cap_quanta: n.capQuanta,
                    nozzle_diameter: n.nozzleDiameter
                )
            }
            let cEdges: [LFCmsPipeEdge] = compiled.edges.map { e in
                LFCmsPipeEdge(
                    id: e.id,
                    u: e.u,
                    v: e.v,
                    kind: e.kind,
                    length: e.length,
                    diameter: e.diameter,
                    roughness: e.roughness,
                    minor_loss_k: e.minorLossK,
                    open_fraction: e.openFraction,
                    check_valve: e.checkValve ? 1 : 0,
                    pump_enabled: e.pumpEnabled ? 1 : 0,
                    pump_max_head: e.pumpMaxHead,
                    pump_max_flow: e.pumpMaxFlow,
                    share: e.share
                )
            }
            cNodes.withUnsafeBufferPointer { nb in
                cEdges.withUnsafeBufferPointer { eb in
                    lf_cms_flood_set_pipes(
                        floodHandle,
                        nb.baseAddress, UInt32(nb.count),
                        eb.baseAddress, UInt32(eb.count)
                    )
                }
            }
            if !compiled.isEmpty {
                wakeFlood(nodeId)
            }
        }
    }

    /// Render active open-air outlet ballistic water arcs as bright cyan-blue stream lines.
    func appendBallisticStreamOverlay(into depthLines: inout [LFOverlayVertex]) {
        let streamColor: (Float, Float, Float, Float) = (0.18, 0.72, 0.98, 0.92)
        var xyz = [Float](repeating: 0, count: 64 * 3)
        var rad = [Float](repeating: 0, count: 64)
        for (nodeId, flood) in floods {
            let count = lf_cms_flood_pipe_stream_count(flood.handle)
            guard count > 0 else { continue }
            let world = worldMatrix(of: nodeId) ?? .identity
            for i in 0..<count {
                let n = Int(lf_cms_flood_pipe_stream_points(flood.handle, i, &xyz, &rad, 64))
                guard n >= 2 else { continue }
                for k in 0..<(n - 1) {
                    let a = world.transformPoint(Vec3(xyz[k * 3], xyz[k * 3 + 1], xyz[k * 3 + 2]))
                    let b = world.transformPoint(Vec3(xyz[(k + 1) * 3], xyz[(k + 1) * 3 + 1], xyz[(k + 1) * 3 + 2]))
                    depthLines.append(LFOverlayVertex(position: (a.x, a.y, a.z), color: streamColor))
                    depthLines.append(LFOverlayVertex(position: (b.x, b.y, b.z), color: streamColor))
                }
            }
        }
    }
}
