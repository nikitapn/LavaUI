import XCTest
import LavaForgeCore
import LavaForgeMath

final class BuildSystemTests: XCTestCase {
    func testOrientation24GroupAxioms() {
        XCTAssertEqual(Orientation24.allCases.count, 24)

        // Identity preserves all directions.
        for dir in CardinalDir.allCases {
            XCTAssertEqual(Orientation24.identity.rotate(dir), dir)
        }

        // Every orientation has an exact inverse and matching quaternion.
        for o in Orientation24.allCases {
            XCTAssertEqual(o * o.inverse, .identity)
            XCTAssertEqual(o.inverse * o, .identity)

            // Quaternion rotation agrees with integer basis on unit axes.
            let m = o.quat.matrix
            for dir in CardinalDir.allCases {
                let expected = o.rotate(dir).vector
                let actual = m.transformDirection(dir.vector)
                XCTAssertLessThan((actual - expected).length, 1e-4)
            }
        }

        // 4 steps of 90° return to identity on every axis.
        var ry = Orientation24.identity
        var rx = Orientation24.identity
        var rz = Orientation24.identity
        for _ in 0..<4 {
            ry = ry.rotatedYaw90()
            rx = rx.rotatedPitch90()
            rz = rz.rotatedRoll90()
        }
        XCTAssertEqual(ry, .identity)
        XCTAssertEqual(rx, .identity)
        XCTAssertEqual(rz, .identity)

        // Matching a single direction yields exactly 4 rolls.
        for a in CardinalDir.allCases {
            for b in CardinalDir.allCases {
                let matches = Orientation24.matching(localDir: a, to: b)
                XCTAssertEqual(matches.count, 4)
                for m in matches {
                    XCTAssertEqual(m.rotate(a), b)
                }
            }
        }
    }

    func testBuiltInCatalogAndProceduralMeshesAreValid() {
        let catalog = PartCatalog.default
        XCTAssertEqual(catalog.allParts.count, 14)

        for part in catalog.allParts {
            XCTAssertFalse(part.footprint.isEmpty, "Empty footprint for \(part.id)")
            if case .procedural(let key) = part.mesh {
                guard let mesh = ProceduralPartMeshes.generate(key) else {
                    XCTFail("Missing procedural mesh for \(key)")
                    continue
                }
                XCTAssertTrue(mesh.isValid, "Invalid mesh for \(key)")
                XCTAssertNotNil(mesh.bounds, "Empty bounds for \(key)")
            } else {
                XCTFail("Expected procedural mesh for built-in part \(part.id)")
            }
        }
    }

    func testConstructOccupancyAndPortConnections() {
        let catalog = PartCatalog.default
        var construct = Construct(id: 1, name: "PumpLine")

        // Place intake at (0, 0, 0) -> footprint (0,0,0), (0,0,1), +Z water port at (0,0,1).
        let intake = construct.place(partId: "pipe.intake", at: Cell3(0, 0, 0), catalog: catalog)
        XCTAssertNotNil(intake)

        // Colliding placement at (0, 0, 1) must fail.
        XCTAssertNil(construct.place(partId: "pipe.straight.1", at: Cell3(0, 0, 1), catalog: catalog))

        // Place pump at (0, 0, 2) -> -Z inlet at (0,0,2) connects to intake's +Z port at (0,0,1)!
        let pump = construct.place(partId: "pipe.pump", at: Cell3(0, 0, 2), catalog: catalog)
        XCTAssertNotNil(pump)

        // Place 1m straight pipe at (0, 0, 5) -> cells z=5..8, connects to pump's +Z port at (0,0,4).
        let pipe = construct.place(partId: "pipe.straight.4", at: Cell3(0, 0, 5), catalog: catalog)
        XCTAssertNotNil(pipe)

        // Place elbow at (0, 0, 9) -> -Z connects to pipe's +Z at (0,0,8), turns toward +X.
        let elbow = construct.place(partId: "pipe.elbow90", at: Cell3(0, 0, 9), catalog: catalog)
        XCTAssertNotNil(elbow)

        // Place valve rotated so its -Z port faces -X (matching elbow's +X port at (0,0,9)).
        let rotToPosX = Orientation24.matching(.negZ, to: .negX, .posY, to: .posY)!
        let valve = construct.place(
            partId: "pipe.valve",
            at: Cell3(1, 0, 9),
            rot: rotToPosX,
            state: PartState(openFraction: 0.5),
            catalog: catalog
        )
        XCTAssertNotNil(valve)

        let conns = construct.portConnections(catalog: catalog)
        XCTAssertEqual(conns.count, 4)

        // Only the valve's +X exit port should remain open.
        let openWater = construct.openPorts(catalog: catalog, kind: .water)
        XCTAssertEqual(openWater.count, 1)
        XCTAssertEqual(openWater[0].partInstanceId, valve?.id)
        XCTAssertEqual(openWater[0].dir, .posX)
    }

    func testPlanetaryConstructPrecisionRoundTrip() {
        // Place a construct on a 10 km radius planet equator/mid-latitude.
        let surface = SIMD3<Double>(6000.0, 6400.0, -4800.0)
        let up = Vec3(Float(surface.x), Float(surface.y), Float(surface.z)).normalized
        let q = Construct.planetOrientation(up: up, yawRadians: 0.7)
        let construct = Construct(id: 7, name: "RidgeOutpost", hostNodeId: 2, origin: surface, orientation: q)

        // Local +Y rotated to host should match planet radial up.
        let hostUp = construct.rotateToHost(SIMD3<Double>(0, 1, 0))
        XCTAssertLessThan(abs(hostUp.x - Double(up.x)), 1e-4)
        XCTAssertLessThan(abs(hostUp.y - Double(up.y)), 1e-4)
        XCTAssertLessThan(abs(hostUp.z - Double(up.z)), 1e-4)

        // Cell -> host -> cell round-trip at 10 km distance must be exact.
        let testCells = [Cell3(0, 0, 0), Cell3(12, -3, 7), Cell3(-40, 18, 95)]
        for c in testCells {
            let hostPos = construct.cellCenterInHost(c)
            let back = construct.hostPointToCell(hostPos)
            XCTAssertEqual(back, c)
        }
    }

    func testSceneDocumentConstructsRoundTrip() throws {
        var scene = Scene()
        let cid = scene.addConstruct(
            name: "LakePump",
            hostNodeId: -1,
            origin: SIMD3<Double>(12.5, 4.0, -8.25),
            orientation: .identity
        )
        let catalog = PartCatalog.default
        scene.updateConstruct(cid) { c in
            c.place(partId: "pipe.pump", at: Cell3(0, 0, 0), state: PartState(enabled: true, headMeters: 25.0), catalog: catalog)
            c.place(partId: "prop.gauge", at: Cell3(2, 0, 0), catalog: catalog)
        }

        let doc = SceneDocument(scene: scene, meshes: MeshLibrary())
        let data = try doc.encodeJSON()
        let decoded = try SceneDocument.decodeJSON(data)
        let rebuilt = try decoded.buildScene { _ in nil }

        XCTAssertEqual(rebuilt.constructs.count, 1)
        XCTAssertEqual(rebuilt.constructs[0], scene.constructs[0])
    }

    func testBuildSnapperPortAndGridAndPlanetSnapping() {
        let catalog = PartCatalog.default
        var construct = Construct(id: 1, name: "Base")
        // Place a 1m straight pipe at (0, 0, 0): occupies z = 0..3, open +Z water port at (0,0,3) face z = 1.0 m.
        XCTAssertNotNil(construct.place(partId: "pipe.straight.4", at: Cell3(0, 0, 0), catalog: catalog))

        // 1. Ray aimed right at the +Z port face (0.125, 0.125, 1.0) should port-snap an elbow to (0, 0, 4).
        let rayOrigin = SIMD3<Double>(0.125, 2.125, 1.0)
        let rayDir = SIMD3<Double>(0.0, -1.0, 0.0)
        let portSnap = BuildSnapper.snap(
            partId: "pipe.elbow90",
            requestedRot: .identity,
            portIndex: 0,
            snapCells: 1,
            rayOrigin: rayOrigin,
            rayDir: rayDir,
            constructs: [construct],
            catalog: catalog
        )
        XCTAssertNotNil(portSnap)
        XCTAssertTrue(portSnap?.isValid == true)
        XCTAssertEqual(portSnap?.cell, Cell3(0, 0, 4))
        if case .port = portSnap?.snapKind {
            // Expected port snap!
        } else {
            XCTFail("Expected port snap, got \(String(describing: portSnap?.snapKind))")
        }

        // 2. Ray hitting the +Y top face of the pipe middle (z = 0.375 m, cell (0,0,1)) with a non-water prop
        //    should construct-grid-snap on top at (0, 1, 1).
        let gridSnap = BuildSnapper.snap(
            partId: "prop.gauge",
            requestedRot: .identity,
            portIndex: 0,
            snapCells: 1,
            rayOrigin: SIMD3<Double>(0.125, 2.0, 0.375),
            rayDir: SIMD3<Double>(0.0, -1.0, 0.0),
            constructs: [construct],
            catalog: catalog
        )
        XCTAssertNotNil(gridSnap)
        XCTAssertEqual(gridSnap?.snapKind, .constructGrid)
        XCTAssertEqual(gridSnap?.cell, Cell3(0, 1, 1))
        XCTAssertTrue(gridSnap?.isValid == true)

        // 3. Planet terrain hit away from existing constructs should propose a new gravity-aligned construct.
        let planetHit = SIMD3<Double>(0.0, 10000.0, 0.0)
        let planetSnap = BuildSnapper.snap(
            partId: "struct.foundation",
            requestedRot: .identity,
            portIndex: 0,
            snapCells: 4,
            rayOrigin: SIMD3<Double>(0.0, 10020.0, 0.0),
            rayDir: SIMD3<Double>(0.0, -1.0, 0.0),
            constructs: [],
            catalog: catalog,
            terrainHit: (hostNodeId: 5, hostPoint: planetHit, isPlanet: true)
        )
        XCTAssertNotNil(planetSnap)
        XCTAssertEqual(planetSnap?.snapKind, .terrain)
        if case .newConstruct(let hostId, let origin, _) = planetSnap?.anchor {
            XCTAssertEqual(hostId, 5)
            XCTAssertEqual(origin, planetHit)
        } else {
            XCTFail("Expected newConstruct on planet terrain")
        }
    }

    func testPipeRouterPacksStraightAndRoutesAroundObstacleWithZeroOpenInternalPorts() {
        let catalog = PartCatalog.default
        var construct = Construct(id: 1, name: "RoutedLine")

        // Place an intake at (0, 0, 0) -> open +Z port at (0, 0, 1) -> neighborCell (0, 0, 2).
        XCTAssertNotNil(construct.place(partId: "pipe.intake", at: Cell3(0, 0, 0), catalog: catalog))

        // Place a solid obstacle foundation blocking z = 5..8 across x = 0..3.
        XCTAssertNotNil(construct.place(partId: "struct.foundation", at: Cell3(0, 0, 5), catalog: catalog))

        // Place an outlet at (0, 0, 10) -> open -Z port at (0, 0, 10) -> neighborCell (0, 0, 9), goalExitDir = +Z.
        XCTAssertNotNil(construct.place(partId: "pipe.outlet", at: Cell3(0, 0, 10), catalog: catalog))

        // Route from intake's +Z neighbor (0, 0, 2) to outlet's -Z neighbor (0, 0, 9), going around the obstacle!
        let plan = PipeRouter.route(
            in: construct,
            startCell: Cell3(0, 0, 2),
            startDir: .posZ,
            goalCell: Cell3(0, 0, 9),
            goalExitDir: .posZ,
            catalog: catalog
        )
        XCTAssertTrue(plan.isValid)
        XCTAssertGreaterThan(plan.pathCells.count, 8)
        XCTAssertTrue(construct.applyRoute(plan, catalog: catalog))

        // Every single water port in the entire intake -> routed pipe -> outlet run must be connected (0 open water ports!).
        let remainingOpen = construct.openPorts(catalog: catalog, kind: .water)
        XCTAssertEqual(remainingOpen.count, 0, "Expected watertight connection, got open ports: \(remainingOpen)")
    }

    func testPipeRouterAutoTeeAndAutoCrossUpgrades() {
        let catalog = PartCatalog.default
        var construct = Construct(id: 1, name: "Manifold")

        // Place a 1m straight pipe along +Z at (0, 0, 0) -> cells (0,0,0)..(0,0,3).
        let straight = construct.place(partId: "pipe.straight.4", at: Cell3(0, 0, 0), catalog: catalog)!

        // Tap into cell (0, 0, 2) toward +X -> should split into pipe.straight.2 (z=0..1) + pipe.tee (z=2) + pipe.straight.1 (z=3).
        let teeUpgrade = PipeRouter.planTapUpgrade(
            in: construct,
            partInstanceId: straight.id,
            tapCell: Cell3(0, 0, 2),
            branchDir: .posX,
            catalog: catalog
        )
        XCTAssertNotNil(teeUpgrade)
        XCTAssertEqual(teeUpgrade?.replacements.map(\.partId), ["pipe.straight.2", "pipe.tee", "pipe.straight.1"])

        var plan = PipeRouter.route(
            in: construct,
            startCell: Cell3(1, 0, 2),
            startDir: .posX,
            goalCell: Cell3(4, 0, 2),
            goalExitDir: .posX,
            catalog: catalog
        )
        plan.upgrades.append(teeUpgrade!)
        XCTAssertTrue(construct.applyRoute(plan, catalog: catalog))

        // Find the inserted tee and upgrade it to a cross by tapping toward -X.
        let teePart = construct.parts.first { $0.partId == "pipe.tee" }
        XCTAssertNotNil(teePart)
        let crossUpgrade = PipeRouter.planTapUpgrade(
            in: construct,
            partInstanceId: teePart!.id,
            tapCell: Cell3(0, 0, 2),
            branchDir: .negX,
            catalog: catalog
        )
        XCTAssertNotNil(crossUpgrade)
        XCTAssertEqual(crossUpgrade?.replacements.map(\.partId), ["pipe.cross"])
    }

    func testPipeNetworkCompilerFusesPortsAndPropagatesPumpAndValveState() {
        let catalog = PartCatalog.default
        var construct = Construct(id: 1, name: "Hydraulics")

        // Intake (z=0..1) -> Pump (z=2..4, head=42m) -> Pipe (z=5..8) -> Valve (z=9, open=0.4) -> Outlet (z=10..11)
        XCTAssertNotNil(construct.place(partId: "pipe.intake", at: Cell3(0, 0, 0), catalog: catalog))
        XCTAssertNotNil(construct.place(
            partId: "pipe.pump",
            at: Cell3(0, 0, 2),
            state: PartState(enabled: true, headMeters: 42.0),
            catalog: catalog
        ))
        XCTAssertNotNil(construct.place(partId: "pipe.straight.4", at: Cell3(0, 0, 5), catalog: catalog))
        XCTAssertNotNil(construct.place(
            partId: "pipe.valve",
            at: Cell3(0, 0, 9),
            state: PartState(openFraction: 0.4, checkValve: true),
            catalog: catalog
        ))
        XCTAssertNotNil(construct.place(partId: "pipe.outlet", at: Cell3(0, 0, 10), catalog: catalog))

        let compiled = PipeNetworkCompiler.compile(constructs: [construct], catalog: catalog)
        XCTAssertFalse(compiled.isEmpty)
        // 1 Intake + 1 Outlet + 4 shared junction nodes = 6 nodes, 5 edges (intake stub, pump, pipe, valve, outlet stub).
        XCTAssertEqual(compiled.nodes.filter { $0.kind == 2 }.count, 1) // Intake
        XCTAssertEqual(compiled.nodes.filter { $0.kind == 3 }.count, 1) // Outlet
        XCTAssertEqual(compiled.edges.count, 5)

        let pumpEdge = compiled.edges.first { $0.kind == 2 }
        XCTAssertNotNil(pumpEdge)
        XCTAssertEqual(pumpEdge?.pumpMaxHead, 42.0)
        XCTAssertEqual(pumpEdge?.pumpEnabled, true)

        let valveEdge = compiled.edges.first { $0.kind == 1 }
        XCTAssertNotNil(valveEdge)
        XCTAssertEqual(valveEdge?.openFraction ?? 0, 0.4, accuracy: 1e-5)
        XCTAssertEqual(valveEdge?.checkValve, true)
    }

    /// What the water is told: structural parts as boxes that cover exactly
    /// their cells, wherever the construct stands and however it is turned.
    func testSolidBoxesCoverTheCellsOfStructuralParts() throws {
        let catalog = PartCatalog.default
        var construct = Construct(
            id: 1, origin: SIMD3(120.5, -40.25, 9_876.125),
            orientation: Construct.planetOrientation(up: Vec3(0.3, 0.8, 0.52).normalized, yawRadians: 0.7)
        )
        for (k, rot) in Orientation24.allCases.enumerated() {
            XCTAssertNotNil(construct.place(partId: "struct.foundation", at: Cell3(Int32(k) * 10, 0, 0), rot: rot, catalog: catalog))
        }
        XCTAssertNotNil(construct.place(partId: "pipe.straight.4", at: Cell3(0, 20, 0), rot: .identity, catalog: catalog))
        XCTAssertNotNil(construct.place(partId: "pipe.tank.small", at: Cell3(0, 30, 0), rot: .identity, catalog: catalog))

        let boxes = construct.solidBoxes(catalog: catalog)
        XCTAssertEqual(boxes.count, 25, "the pipe lets water by")
        func inside(_ p: SIMD3<Double>, _ b: Construct.SolidBox) -> Bool {
            zip(b.axes, [b.half.x, b.half.y, b.half.z]).allSatisfy { axis, half in abs(((p - b.centre) * axis).sum()) < half }
        }
        for (part, box) in zip(construct.parts.filter { catalog[$0.partId]!.stopsWater }, boxes) {
            let cells = construct.occupiedCells(of: part, catalog: catalog)
            for cell in cells { XCTAssertTrue(inside(construct.cellCenterInHost(cell), box)) }
            XCTAssertEqual(8 * box.half.x * box.half.y * box.half.z, Double(cells.count) * 0.25 * 0.25 * 0.25, accuracy: 1e-9)
        }

        // Catalogs from before the flag decode, and mean what they did.
        var json = try XCTUnwrap(JSONSerialization.jsonObject(with: JSONEncoder().encode(catalog["pipe.pump"]!)) as? [String: Any])
        XCTAssertNil(json["blocksWater"])
        json["blocksWater"] = true
        let part = try JSONDecoder().decode(PartDef.self, from: JSONSerialization.data(withJSONObject: json))
        XCTAssertTrue(part.stopsWater)
        XCTAssertFalse(catalog["pipe.pump"]!.stopsWater)
    }
}
