import Foundation
import LavaForgeMath
import XCTest

@testable import LavaForgeCore

final class PowerGridTests: XCTestCase {
    func testVoltsFallAlongALineAsOhmHasIt() {
        var g = PowerGrid()
        let a = g.addNode(), b = g.addNode(), loose = g.addNode()
        g.addSource(a, volts: 400, ohms: 0.5, maxWatts: 1e9)
        g.addLine(a, b, ohms: 1.5)
        g.addLoad(b, ohms: 8)
        let s = g.solve()
        XCTAssertEqual(s.volts[a], 400 * 9.5 / 10, accuracy: 1e-5)
        XCTAssertEqual(s.volts[b], 400 * 8 / 10, accuracy: 1e-5)
        XCTAssertEqual(s.volts[loose], 0)
        XCTAssertEqual(s.given[0], 380 * 40, accuracy: 1e-3)
    }

    /// Any grid, against Kirchhoff: what flows into each node flows out.
    func testCurrentsBalanceInAnyGrid() {
        var rng = SystemRandomNumberGenerator()
        for _ in 0..<50 {
            var g = PowerGrid()
            let n = Int.random(in: 2...60, using: &rng)
            for _ in 0..<n { _ = g.addNode() }
            for i in 1..<n { g.addLine(i, Int.random(in: 0..<i, using: &rng), ohms: .random(in: 0.01...5, using: &rng)) }
            for _ in 0..<(n / 3) {
                g.addLine(.random(in: 0..<n, using: &rng), .random(in: 0..<n, using: &rng), ohms: .random(in: 0.01...5, using: &rng))
            }
            for i in 0..<n where i % 3 == 0 { g.addLoad(i, ohms: .random(in: 5...500, using: &rng)) }
            g.addSource(n - 1, volts: 400, ohms: 0.02, maxWatts: 1e12)
            let v = g.solve().volts
            var into = [Double](repeating: 0, count: n)
            for l in g.lines {
                into[l.a] += (v[l.b] - v[l.a]) * l.siemens
                into[l.b] += (v[l.a] - v[l.b]) * l.siemens
            }
            for l in g.loads { into[l.node] -= v[l.node] * l.siemens }
            into[n - 1] += (400 - v[n - 1]) / 0.02
            for i in into { XCTAssertEqual(i, 0, accuracy: 1e-4) }
        }
    }

    func testAnOverloadedSourceSagsToWhatItHas() {
        var g = PowerGrid()
        let a = g.addNode()
        g.addSource(a, volts: 400, ohms: 0.02, maxWatts: 4000)
        g.addLoad(a, ohms: 10) // would take 16 kW
        let s = g.solve()
        XCTAssertEqual(s.volts[a] * s.volts[a] / 10, 4000, accuracy: 20)

        // Two share a load; one that has no water is not the other's load.
        var two = PowerGrid()
        let b = two.addNode(), c = two.addNode()
        two.addLine(b, c, ohms: 0.1)
        two.addSource(b, volts: 400, ohms: 0.02, maxWatts: 50_000)
        two.addSource(c, volts: 400, ohms: 0.02, maxWatts: 0)
        two.addLoad(c, ohms: 160)
        let t = two.solve()
        XCTAssertEqual(t.given[1], 0)
        XCTAssertEqual(t.volts[c], 400 * 160 / 160.12, accuracy: 1e-3)
    }

    /// A town's worth has to fit in a tick: ten thousand poles in a tree
    /// with loops.
    func testAGridOfThousandsIsQuick() {
        var g = PowerGrid()
        for i in 0..<10_000 {
            let n = g.addNode()
            if i > 0 { g.addLine(n, i % 40 == 0 ? i - 40 : i - 1, ohms: 0.03) }
            if i % 200 == 199 { g.addLine(n, i - 120, ohms: 0.03) }
            if i % 10 == 0 { g.addLoad(n, ohms: 160) }
        }
        g.addSource(0, volts: 400, ohms: 0.02, maxWatts: 1e12)
        let start = ContinuousClock.now
        let s = g.solve()
        let took = ContinuousClock.now - start
        print("[power] 10000 nodes in \(took)")
        XCTAssertTrue(s.volts.allSatisfy { $0 > 0 && $0 <= 400 })
        XCTAssertLessThan(took, .seconds(2)) // a debug build
    }

    private func dam(_ lamps: Int) -> (Scene, PartRef, [PartRef]) {
        let catalog = PartCatalog.default
        var scene = Scene()
        let id = scene.addConstruct(hostNodeId: 1)
        var refs: [PartRef] = []
        scene.updateConstruct(id) { c in
            refs.append(PartRef(construct: id, part: c.place(partId: "power.turbine", at: Cell3(0, -4, 0), catalog: catalog)!.id))
            for k in 0..<lamps {
                refs.append(PartRef(construct: id, part: c.place(partId: "power.lamp", at: Cell3(40 + Int32(k) * 20, -1, 0), catalog: catalog)!.id))
            }
        }
        for k in 1..<refs.count { scene.toggleCable(refs[k - 1], refs[k]) }
        return (scene, refs[0], Array(refs.dropFirst()))
    }

    func testAWaterfallsPowerLightsALamp() throws {
        let catalog = PartCatalog.default
        let (scene, turbine, lamps) = dam(1)
        func solve(_ s: Scene, _ watts: Double) -> PowerState {
            PowerState.solve(scene: s, catalog: catalog, water: [turbine: watts]) { a, b in
                guard let (ca, pa) = s.part(a), let (cb, pb) = s.part(b),
                      let x = ca.terminal(of: pa, catalog: catalog), let y = cb.terminal(of: pb, catalog: catalog) else { return nil }
                return ((x - y) * (x - y)).sum().squareRoot()
            }
        }
        let lit = solve(scene, 6000)
        XCTAssertEqual(lit.level[lamps[0]]!, 1, accuracy: 0.001)
        XCTAssertEqual(lit.usedWatts, 1000, accuracy: 3)
        XCTAssertEqual(lit.madeWatts, lit.usedWatts, accuracy: 1, "the cable takes next to nothing")
        XCTAssertEqual(solve(scene, 0).level[lamps[0]], 0)
        // A trickle: 400 W for a 1 kW lamp.
        XCTAssertEqual(solve(scene, 400 / 0.85).usedWatts, 400, accuracy: 2)

        // Saved, opened, and the cable gone with its lamp.
        let document = SceneDocument(scene: scene, meshes: MeshLibrary())
        let read = try SceneDocument.decodeJSON(document.encodeJSON()).buildScene { _ in nil }
        XCTAssertEqual(read.cables, scene.cables)
        XCTAssertEqual(read.cables.count, 1)
        var cut = scene
        cut.updateConstruct(turbine.construct) { _ = $0.remove(partInstanceId: lamps[0].part) }
        cut.pruneCables()
        XCTAssertTrue(cut.cables.isEmpty)
        var untied = scene
        untied.toggleCable(lamps[0], turbine)
        XCTAssertTrue(untied.cables.isEmpty)
    }

    func testTheTurbineTakesFromOneSideAndGivesToTheOther() throws {
        let catalog = PartCatalog.default
        for rot in [Orientation24.identity, Orientation24.identity.rotatedYaw90()] {
            var c = Construct(id: 3, hostNodeId: 1)
            let part = try XCTUnwrap(c.place(partId: "power.turbine", at: Cell3(5, -4, 9), rot: rot, state: PartState(enabled: false), catalog: catalog))
            let net = PipeNetworkCompiler.compile(constructs: [c], catalog: catalog)
            XCTAssertEqual(net.edges.map(\.kind), [3, 3])
            XCTAssertEqual(net.edges.map(\.pumpEnabled), [false, false])
            XCTAssertEqual(Set(net.edges.map(\.id)).count, 2)
            let boxes = c.solidBoxes(catalog: catalog)
            for e in net.edges {
                let a = net.nodes[Int(e.u)], b = net.nodes[Int(e.v)]
                XCTAssertEqual(a.kind, 2)
                XCTAssertEqual(b.kind, 3)
                XCTAssertEqual(a.pos.y, 0.86, accuracy: 1e-4)
                let through = b.pos - a.pos
                XCTAssertEqual(through.length, 2.5, accuracy: 1e-4)
                XCTAssertEqual(through.normalized.dot(a.nozzleDir), 1, accuracy: 1e-4)
                for p in [a.pos, b.pos] {
                    let q = SIMD3<Double>(Double(p.x), Double(p.y), Double(p.z))
                    XCTAssertFalse(boxes.contains { b in
                        zip(b.axes, [b.half.x, b.half.y, b.half.z]).allSatisfy { axis, half in abs(((q - b.centre) * axis).sum()) < half + 0.7 }
                    }, "clear of the dam's columns")
                }
            }
            XCTAssertEqual(part.partId, "power.turbine")
        }
    }

    /// The models the engine ships are what the catalog says they are.
    func testTheModelsHaveTheirNamedPieces() throws {
        let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
        for def in PartCatalog.default.allParts {
            guard case .model(let file) = def.mesh else { continue }
            let model = try GLTFModel.load(contentsOf: root.appendingPathComponent("Sources/LavaForgeEngine/Resources/Parts/\(file)"))
            var worlds: [Mat4] = []
            for node in model.nodes { worlds.append((node.parent >= 0 ? worlds[node.parent] : .identity) * node.transform.matrix) }
            let names = model.nodes.map(\.name)
            let t = try XCTUnwrap(names.firstIndex { $0.hasPrefix("terminal") }, file)
            for (k, v) in [worlds[t].c3.x, worlds[t].c3.y, worlds[t].c3.z].enumerated() {
                XCTAssertEqual(v, def.power!.terminal[k], accuracy: 1e-3, file)
            }
            XCTAssertFalse(names.contains { $0.hasPrefix("cutter") })
            if file == "turbine.glb" { XCTAssertTrue(names.contains { $0.hasPrefix("rotor") }) }
            if file == "lamp.glb" { XCTAssertTrue(names.contains { $0.hasPrefix("glow") }) }
        }
    }
}
