import CLavaForgeRender
import Foundation
import LavaForgeCore
import LavaForgeMath

// MARK: - Build Mode Controller (Engine Extension)

extension Engine {
    /// Lazily upload and cache the GPU mesh handle for a catalog part.
    func ensureBuildPartMeshHandle(_ partId: String) -> UInt32? {
        if let meshId = buildPartMeshIDs[partId], let handle = meshHandles[meshId] {
            return handle
        }
        guard let def = buildCatalog[partId] else { return nil }
        switch def.mesh {
        case .procedural(let key):
            guard let data = ProceduralPartMeshes.generate(key) else { return nil }
            guard let meshId = try? addMesh("build:\(partId)", data) else { return nil }
            buildPartMeshIDs[partId] = meshId
            return meshHandles[meshId]
        case .gltf:
            // External glTF part packs are loaded in Phase B5.
            return nil
        }
    }

    func setBuildTool(active: Bool, mode: UInt8, partId: String,
                      snapCells: UInt8, rot: UInt8, portIndex: UInt8) {
        buildActive = active
        buildMode = min(mode, 2)
        if !partId.isEmpty, buildCatalog[partId] != nil {
            buildPartId = partId
        }
        buildSnapCells = max(1, min(snapCells, 8))
        buildRot = Orientation24(rawValue: rot % 24) ?? .identity
        buildPortIndex = portIndex
        if active {
            sculptActive = false
            sculptDragging = false
            if let cursor = lastBuildCursor {
                updateBuildHover(x: cursor.0, y: cursor.1)
            }
        } else {
            buildPreview = nil
            buildDeleteHover = nil
        }
        dirty = true
    }

    /// Resolve the world-space ray from normalized viewport coordinates `(x, y)` in `0...1`.
    private func buildWorldRay(x: Float, y: Float) -> (origin: SIMD3<Double>, dir: SIMD3<Double>)? {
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
                    isPlanet: voxel.isPlanet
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
    private func rayInHostSpace(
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

        if buildMode == 2 {
            // Delete mode: raycast placed parts across all constructs.
            buildPreview = nil
            var bestHit: ConstructPartHit?
            let hostGroups = Dictionary(grouping: scene.constructs, by: \.hostNodeId)
            for (hostId, group) in hostGroups {
                let r = rayInHostSpace(worldRay: worldRay, hostNodeId: hostId)
                if let hit = BuildSnapper.raycastParts(
                    rayOrigin: r.origin, rayDir: r.dir,
                    constructs: group, catalog: buildCatalog
                ) {
                    if bestHit == nil || hit.distance < bestHit!.distance {
                        bestHit = hit
                    }
                }
            }
            if bestHit != buildDeleteHover {
                buildDeleteHover = bestHit
                dirty = true
            }
            return
        }

        buildDeleteHover = nil
        let terrain = buildTerrainHit(x: x, y: y)
        let hostId = terrain?.hostNodeId ?? -1
        let r = rayInHostSpace(worldRay: worldRay, hostNodeId: hostId)
        let hostConstructs = scene.constructs.filter { $0.hostNodeId == hostId }
        let candidate = BuildSnapper.snap(
            partId: buildPartId,
            requestedRot: buildRot,
            portIndex: buildPortIndex,
            snapCells: Int32(buildSnapCells),
            rayOrigin: r.origin,
            rayDir: r.dir,
            constructs: hostConstructs,
            catalog: buildCatalog,
            terrainHit: terrain
        )
        if candidate != buildPreview {
            buildPreview = candidate
            dirty = true
        }
    }

    func buildClick(x: Float, y: Float) {
        updateBuildHover(x: x, y: y)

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
            scene.constructs = authored.constructs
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
        history.record(
            before: before,
            after: Authoring(scene: authored, selected: selected),
            label: "Place Part",
            now: ProcessInfo.processInfo.systemUptime
        )
        updateBuildHover(x: x, y: y)
        dirty = true
    }

    // MARK: - Instanced Rendering & Ghost Preview Overlay

    /// Append instanced `LFInstance` entries for every placed part across `scene.constructs`
    /// plus the live ghost preview when Build mode is active.
    func appendConstructInstances(
        relative: Bool,
        origin: SIMD3<Double>,
        into instances: inout [LFInstance]
    ) {
        let eye = relative ? origin : .zero
        for construct in scene.constructs {
            let hostMat = construct.hostNodeId >= 0 ? (worldMatrix(of: construct.hostNodeId) ?? .identity) : .identity
            let hostIsIdentity = construct.hostNodeId < 0 || hostMat == .identity
            for part in construct.parts {
                guard let def = buildCatalog[part.partId],
                      let handle = ensureBuildPartMeshHandle(part.partId)
                else { continue }
                let model: Mat4
                if hostIsIdentity {
                    model = construct.partMatrixRelative(to: eye, part: part)
                } else {
                    let localModel = construct.partMatrixRelative(to: .zero, part: part)
                    let full = hostMat * localModel
                    model = relative ? full.relative(to: eye) : full
                }
                var inst = LFInstance()
                let floats = model.floats
                withUnsafeMutableBytes(of: &inst.model) { dst in
                    floats.withUnsafeBytes { src in dst.copyMemory(from: src) }
                }
                let isDeleteTarget = buildActive && buildMode == 2
                    && buildDeleteHover?.constructId == construct.id
                    && buildDeleteHover?.partInstanceId == part.id
                let col: [Float]
                if isDeleteTarget {
                    col = [0.95, 0.22, 0.18, 1.0]
                } else if let custom = part.state?.color, custom.count == 4 {
                    col = custom
                } else {
                    col = def.defaultColor
                }
                inst.color = (col[0], col[1], col[2], col[3])
                inst.mesh = handle
                inst.selected = isDeleteTarget ? 1 : 0
                inst.emissive = isDeleteTarget ? 0.35 : 0
                inst.metallic = def.metallic
                inst.roughness = def.roughness
                instances.append(inst)
            }
        }

        // Translucent / highlighted ghost mesh preview while placing.
        if buildActive, buildMode == 0, let preview = buildPreview,
           let handle = ensureBuildPartMeshHandle(preview.partId) {
            let pos = preview.hostPreviewCenter - eye
            let q = (preview.hostConstructOrientation * preview.rot.quat).normalized
            var model = Mat4.translation(Vec3(Float(pos.x), Float(pos.y), Float(pos.z))) * q.matrix
            if case .existingConstruct(let cid) = preview.anchor,
               let c = scene.constructs.first(where: { $0.id == cid }),
               c.hostNodeId >= 0, let hostMat = worldMatrix(of: c.hostNodeId), hostMat != .identity {
                let absPos = preview.hostPreviewCenter
                let localM = Mat4.translation(Vec3(Float(absPos.x), Float(absPos.y), Float(absPos.z))) * q.matrix
                let full = hostMat * localM
                model = relative ? full.relative(to: eye) : full
            } else if case .newConstruct(let hostId, _, _) = preview.anchor,
                      hostId >= 0, let hostMat = worldMatrix(of: hostId), hostMat != .identity {
                let absPos = preview.hostPreviewCenter
                let localM = Mat4.translation(Vec3(Float(absPos.x), Float(absPos.y), Float(absPos.z))) * q.matrix
                let full = hostMat * localM
                model = relative ? full.relative(to: eye) : full
            }
            var inst = LFInstance()
            let floats = model.floats
            withUnsafeMutableBytes(of: &inst.model) { dst in
                floats.withUnsafeBytes { src in dst.copyMemory(from: src) }
            }
            inst.color = preview.isValid ? (0.25, 0.88, 0.52, 0.85) : (0.95, 0.25, 0.22, 0.85)
            inst.mesh = handle
            inst.emissive = 0.25
            inst.metallic = 0.1
            inst.roughness = 0.5
            instances.append(inst)
        }
    }

    /// Append wireframe cell bounds and open-port indicators while Build mode is active.
    func appendBuildOverlay(into depthLines: inout [LFOverlayVertex]) {
        guard buildActive else { return }

        // Draw cyan crosshairs on open water ports of nearby constructs so snap targets are clear.
        let portColor: (Float, Float, Float, Float) = (0.20, 0.85, 1.0, 0.9)
        for construct in scene.constructs {
            let cs = Double(construct.cellSize)
            let half = cs * 0.5
            let r = cs * 0.28
            for open in construct.openPorts(catalog: buildCatalog) {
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
                depthLines.append(LFOverlayVertex(position: (Float(a0.x), Float(a0.y), Float(a0.z)), color: portColor))
                depthLines.append(LFOverlayVertex(position: (Float(a1.x), Float(a1.y), Float(a1.z)), color: portColor))
                depthLines.append(LFOverlayVertex(position: (Float(b0.x), Float(b0.y), Float(b0.z)), color: portColor))
                depthLines.append(LFOverlayVertex(position: (Float(b1.x), Float(b1.y), Float(b1.z)), color: portColor))
            }
        }

        // Draw wireframe box around ghost preview footprint.
        if buildMode == 0, let preview = buildPreview, let def = buildCatalog[preview.partId] {
            let wireColor: (Float, Float, Float, Float) = preview.isValid
                ? (0.20, 0.95, 0.45, 0.95)
                : (1.0, 0.25, 0.20, 0.95)
            let cs = Double(preview.cellSize)
            let half = cs * 0.5
            let q = preview.hostConstructOrientation
            let temp = Construct(id: 0, origin: preview.hostPreviewCenter, orientation: q, cellSize: preview.cellSize)
            for local in def.footprint {
                let offset = preview.rot.rotate(local)
                let center = preview.hostPreviewCenter + temp.rotateToHost(
                    SIMD3<Double>(Double(offset.x) * cs, Double(offset.y) * cs, Double(offset.z) * cs)
                )
                let ax = temp.rotateToHost(SIMD3(half, 0, 0))
                let ay = temp.rotateToHost(SIMD3(0, half, 0))
                let az = temp.rotateToHost(SIMD3(0, 0, half))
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
}
