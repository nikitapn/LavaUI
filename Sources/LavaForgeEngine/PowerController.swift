import CLavaForgeCMS
import CLavaForgeRender
import Foundation
import LavaForgeCore
import LavaForgeMath

// MARK: - Turbines, cables and lamps

extension Engine {
    private func turbineSpec(_ part: PlacedPart) -> Bool {
        if case .turbine = buildCatalog[part.partId]?.power?.role { true } else { false }
    }

    /// The wires' ends at a terminal in world space, or none.
    private func terminal(_ ref: TerminalRef) -> [SIMD3<Double>] {
        scene.part(ref.part).map { terminal(ref, $0) } ?? []
    }

    func terminal(_ ref: TerminalRef, _ at: (Construct, PlacedPart)) -> [SIMD3<Double>] {
        let (construct, part) = at
        let points = construct.terminal(of: part, side: ref.side, catalog: buildCatalog)
        guard construct.hostNodeId >= 0, let host = worldMatrix(of: construct.hostNodeId), host != .identity else { return points }
        return points.map { p in
            let w = host.transformPoint(Vec3(Float(p.x), Float(p.y), Float(p.z)))
            return SIMD3(Double(w.x), Double(w.y), Double(w.z))
        }
    }

    private func length(_ v: SIMD3<Double>) -> Double { (v * v).sum().squareRoot() }

    private func apart(_ a: TerminalRef, _ b: TerminalRef) -> Double? {
        let x = terminal(a), y = terminal(b)
        guard !x.isEmpty, !y.isEmpty else { return nil }
        return length(x[x.count / 2] - y[y.count / 2])
    }

    /// The wires between two terminals: as many as both have, or one from
    /// the middle, and not crossing when the parts face different ways.
    func wires(_ x: [SIMD3<Double>], _ y: [SIMD3<Double>]) -> [(SIMD3<Double>, SIMD3<Double>)] {
        guard let x0 = x.first, let y0 = y.first else { return [] }
        guard x.count == y.count, x.count > 1 else { return [(x[x.count / 2], y[y.count / 2])] }
        let straight = length(x0 - y0) + length(x[x.count - 1] - y[y.count - 1])
        let crossed = length(x0 - y[y.count - 1]) + length(x[x.count - 1] - y0)
        return Array(zip(x, straight <= crossed ? y : y.reversed()))
    }

    /// What the water does at the turbines, the rotors with it, and ten
    /// times a second the electricity.
    func advancePower(_ ticks: Range<Int>) {
        let delta = Double(ticks.count) * SimClock.step
        // Just before the controllers, which scan at the same ticks.
        if powerDue || SimClock.due(every: 6, in: ticks) {
            powerDue = false
            readTurbines()
            let before = power
            if turbines.isEmpty && scene.cables.isEmpty {
                power = PowerState()
            } else {
                power = PowerState.solve(
                    scene: scene, catalog: buildCatalog,
                    water: turbines.mapValues { 1000 * $0.gravity * $0.flow * $0.head }, apart: apart
                )
            }
            if power != before { dirty = true }
        }
        for (ref, t) in turbines {
            var r = rotorAt[ref] ?? (0, 0)
            // Its governor holds the speed over a wide range of flows; under
            // that it just follows the water. Tonnes, so it takes seconds.
            let wanted = 2.4 * .pi * min(1, t.flow / 0.4)
            r.speed += (wanted - r.speed) * (1 - exp(-delta / 1.5))
            if wanted == 0, r.speed < 0.01 { r.speed = 0 }
            if r.speed > 0 {
                r.angle = (r.angle + r.speed * delta).truncatingRemainder(dividingBy: 2 * .pi)
                dirty = true
            }
            rotorAt[ref] = r
        }
        if rotorAt.count > turbines.count { rotorAt = rotorAt.filter { turbines[$0.key] != nil } }
    }

    private func readTurbines() {
        var found: [PartRef: (flow: Double, head: Double, gravity: Double)] = [:]
        var edges: [Int32: [UInt32: LFCmsTurbine]] = [:]
        for device in devices.turbines {
            let host = device.host, ref = device.ref
            if edges[host] == nil {
                // A flood asleep is one that settled: its water runs on
                // as it did, and the turbines in it.
                var out: [LFCmsTurbine] = []
                if let flood = floods[host] {
                    let n = lf_cms_flood_turbines(flood.handle, nil, 0)
                    out = [LFCmsTurbine](repeating: LFCmsTurbine(), count: Int(n))
                    let now = lf_cms_flood_turbines(flood.handle, &out, n)
                    out.removeLast(max(0, out.count - Int(now)))
                }
                edges[host] = Dictionary(out.map { ($0.edge, $0) }, uniquingKeysWith: { a, _ in a })
            }
            var flow = 0.0, power = 0.0
            for lane in 0..<2 {
                guard let e = edges[host]?[PipeNetworkCompiler.turbineEdge(ref.construct, ref.part, lane)] else { continue }
                flow += Double(e.flow)
                power += Double(e.flow) * Double(e.head)
            }
            found[ref] = (flow, flow > 0 ? power / flow : 0, Double(scene[host]?.voxel?.surfaceGravity ?? VoxelConfig.earthGravity))
        }
        turbines = found
    }

    func isTurbine(_ hit: ConstructPartHit) -> Bool {
        scene.part(PartRef(construct: hit.constructId, part: hit.partInstanceId)).map { turbineSpec($0.1) } ?? false
    }

    func isPLC(_ hit: ConstructPartHit) -> Bool {
        scene.part(PartRef(construct: hit.constructId, part: hit.partInstanceId)).map { $0.1.partId == "logic.plc" } ?? false
    }

    func isHMI(_ hit: ConstructPartHit) -> Bool {
        scene.part(PartRef(construct: hit.constructId, part: hit.partInstanceId)).map { $0.1.partId == "logic.hmi" } ?? false
    }

    func toggleTurbine(_ ref: PartRef) {
        editPower("Switch Turbine") { scene in
            scene.updateConstruct(ref.construct) { c in
                guard let k = c.parts.firstIndex(where: { $0.id == ref.part }) else { return }
                var state = c.parts[k].state ?? PartState()
                state.enabled = !(state.enabled ?? true)
                c.parts[k].state = state
            }
        }
    }

    private func editPower(_ label: String, _ change: (inout Scene) -> Void) {
        let before = Authoring(scene: authored, selected: selected)
        change(&authored)
        scene.constructs = authored.constructs
        scene.cables = authored.cables
        history.record(before: before, after: Authoring(scene: authored, selected: selected), label: label,
                       now: ProcessInfo.processInfo.systemUptime)
        powerDue = true
        dirty = true
    }

    // MARK: Cables

    func hoverCable(_ hit: ConstructPartHit?) {
        var ref: TerminalRef?
        if let hit, let construct = scene.constructs.first(where: { $0.id == hit.constructId }),
           let part = construct.parts.first(where: { $0.id == hit.partInstanceId }), let power = buildCatalog[part.partId]?.power {
            // The side nearest the cursor.
            let at = construct.cellCenterInHost(hit.cell)
            let side = power.terminals.indices.min { x, y in
                func far(_ s: Int) -> Double { construct.terminal(of: part, side: s, catalog: buildCatalog).map { length($0 - at) }.min() ?? 1e9 }
                return far(x) < far(y)
            }
            ref = TerminalRef(PartRef(construct: hit.constructId, part: hit.partInstanceId), side: side ?? 0)
        }
        guard ref != cableHover else { return }
        cableHover = ref
        dirty = true
    }

    func clickCable() {
        defer { dirty = true }
        guard let to = cableHover, let from = cableFrom, to.part != from.part else {
            cableFrom = cableHover == cableFrom ? nil : cableHover
            return
        }
        if let error = tieCable(from, to) {
            outbox?.send("Failed") { try await $0.failed(message: error) }
            return
        }
        // On to the next pole.
        cableFrom = authored.cables.contains { $0.joins(from, to) } ? to : nil
    }

    /// Ties a cable, or takes away the one there; says why it cannot.
    func tieCable(_ a: TerminalRef, _ b: TerminalRef) -> String? {
        if let problem = cableProblem(a, b) { return problem }
        editPower("Cable") { $0.toggleCable(a, b) }
        return nil
    }

    private func cableProblem(_ a: TerminalRef, _ b: TerminalRef) -> String? {
        if scene.cables.contains(where: { $0.joins(a, b) }) { return nil } // taking it away
        return scene.cableProblem(a, b, metres: apart(a, b) ?? 0, catalog: buildCatalog)
    }

    /// Straight pieces of a hanging cable: a parabola, which one this taut is.
    private func hanging(_ a: SIMD3<Double>, _ b: SIMD3<Double>, up: SIMD3<Double>) -> [SIMD3<Double>] {
        let d = b - a, span = length(d)
        let n = min(24, max(4, Int(span)))
        return (0...n).map { k in
            let t = Double(k) / Double(n)
            return a + d * t - up * (4 * PowerCable.sag * span * t * (1 - t))
        }
    }

    func up(of construct: Construct) -> SIMD3<Double> {
        let u = construct.rotateToHost(SIMD3(0, 1, 0))
        guard construct.hostNodeId >= 0, let host = worldMatrix(of: construct.hostNodeId) else { return u }
        let w = host.transformDirection(Vec3(Float(u.x), Float(u.y), Float(u.z))).normalized
        return SIMD3(Double(w.x), Double(w.y), Double(w.z))
    }

    /// The cable that a click would tie, green, or red where it cannot be.
    func appendCableGhost(eye: SIMD3<Double>, into instances: inout [LFInstance]) {
        guard buildActive, buildMode == 4, let from = cableFrom, let to = cableHover, from.part != to.part,
              let (construct, _) = scene.part(from.part) else { return }
        let no = scene.cables.contains { $0.joins(from, to) } || cableProblem(from, to) != nil
        appendWires(wires(terminal(from), terminal(to)), up: up(of: construct),
                    color: no ? (0.95, 0.25, 0.22, 1) : (0.25, 0.88, 0.52, 1), emissive: 0.4, eye: eye, into: &instances)
    }

    /// Wires hanging between pairs of points, from `eye`.
    func appendWires(_ pairs: [(SIMD3<Double>, SIMD3<Double>)], up: SIMD3<Double>, color: (Float, Float, Float, Float),
                     emissive: Float, eye: SIMD3<Double>, into instances: inout [LFInstance]) {
        if cableMesh == nil { cableMesh = ProceduralPartMeshes.cable().flatMap { try? addMesh("build:cable", $0) } }
        guard let handle = cableMesh.flatMap({ meshHandles[$0] }) else { return }
        for (a, b) in pairs {
            let points = hanging(a, b, up: up)
            for (p, q) in zip(points, points.dropFirst()) {
                let at = p - eye, d = q - p
                let along = Vec3(Float(d.x), Float(d.y), Float(d.z)), dir = along.normalized
                let side = dir.cross(abs(dir.y) < 0.9 ? Vec3(0, 1, 0) : Vec3(1, 0, 0)).normalized
                let other = side.cross(dir)
                let r: Float = emissive > 0 ? 0.035 : 0.022
                var inst = LFInstance()
                setModel(&inst, Mat4(
                    Vec4(side.x * r, side.y * r, side.z * r, 0), Vec4(along.x, along.y, along.z, 0),
                    Vec4(other.x * r, other.y * r, other.z * r, 0), Vec4(Float(at.x), Float(at.y), Float(at.z), 1)
                ))
                inst.mesh = handle
                inst.color = color
                inst.emissive = emissive
                inst.metallic = 0.1
                inst.roughness = 0.6
                instances.append(inst)
            }
        }
    }

    // MARK: Lamps

    /// How bright a lamp is: a filament's light falls much faster than its
    /// power does.
    func lampGlow(_ ref: PartRef) -> Float {
        let level = min(max(power.level[ref] ?? 0, 0), 1.1)
        return min(1, level * level * level)
    }
}
