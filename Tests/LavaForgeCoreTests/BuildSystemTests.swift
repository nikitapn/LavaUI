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
        XCTAssertEqual(catalog.allParts.count, 26)

        for part in catalog.allParts {
            XCTAssertFalse(part.footprint.isEmpty, "Empty footprint for \(part.id)")
            if case .procedural(let key) = part.mesh {
                guard let mesh = ProceduralPartMeshes.generate(key) else {
                    XCTFail("Missing procedural mesh for \(key)")
                    continue
                }
                XCTAssertTrue(mesh.isValid, "Invalid mesh for \(key)")
                XCTAssertNotNil(mesh.bounds, "Empty bounds for \(key)")
            } else if case .model = part.mesh {
                XCTAssertTrue(part.power != nil || part.id == "prop.person") // PowerGridTests reads the files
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

    func testSluiceGateSlidesItsPanelOutOfTheOpening() throws {
        let catalog = PartCatalog.default
        for rot in Orientation24.allCases {
            var c = Construct(id: 1, origin: SIMD3(10, 20, 30))
            let part = try XCTUnwrap(c.place(partId: "struct.gate.sluice", at: Cell3(3, -5, 7), rot: rot, catalog: catalog))
            func blocked(_ x: Int32, _ y: Int32, _ openings: [UInt32: Float] = [:]) -> Bool {
                let p = c.cellCenterInHost(part.cell + rot.rotate(Cell3(x, y, 1)))
                return c.solidBoxes(catalog: catalog, openings: openings).contains { b in
                    zip(b.axes, [b.half.x, b.half.y, b.half.z]).allSatisfy { axis, half in abs(((p - b.centre) * axis).sum()) < half }
                }
            }
            XCTAssertEqual(c.solidBoxes(catalog: catalog).count, 5)
            for y in Int32(0)..<12 { XCTAssertTrue(blocked(5, y), "shut unless told otherwise") }
            XCTAssertFalse(blocked(5, 12))
            c.parts[0].state = PartState(openFraction: 1)
            XCTAssertTrue(blocked(5, 3), "the sill")
            for y in Int32(4)..<12 { XCTAssertFalse(blocked(5, y)) }
            for y in Int32(12)..<21 { XCTAssertTrue(blocked(5, y)) }
            XCTAssertTrue(blocked(1, 6), "a pier")
            // On its way: a quarter up, whatever it is set to.
            XCTAssertFalse(blocked(5, 5, [part.id: 0.25]))
            XCTAssertTrue(blocked(5, 6, [part.id: 0.25]))
        }
    }

    /// The engine hands the snapper only what is near the ray, and what is
    /// round the ghost when it asks: it must come to the same place.
    /// parts.json, whose footprints are short for lists of cells.
    func testPartsComeFromTheirFile() throws {
        let catalog = PartCatalog.default
        XCTAssertEqual(catalog.orderedIds.count, 26)
        XCTAssertEqual(catalog.orderedIds.first, "pipe.straight.1")
        XCTAssertEqual(catalog["power.turbine"]?.footprint, PartDef.boxFootprint(12, 17, 4))
        // Hollow, and narrow at its top.
        let pylon = Set(catalog["power.pylon"]?.footprint ?? [])
        XCTAssertTrue(pylon.isSuperset(of: [Cell3(0, 0, 0), Cell3(9, 0, 9), Cell3(4, 67, 4), Cell3(5, 67, 5)]))
        XCTAssertTrue(pylon.isDisjoint(with: [Cell3(4, 5, 4), Cell3(3, 67, 4), Cell3(4, 68, 4)]))
        XCTAssertEqual(catalog["pipe.pump"]?.hydraulic, .pump(maxHeadMeters: 30, maxFlowM3s: 1.5, diameter: 0.20))
        // What was written before it, with every cell.
        var more = PartCatalog(parts: [])
        try more.loadJSON(JSONEncoder().encode(catalog.allParts))
        XCTAssertEqual(more.allParts, catalog.allParts)
    }

    func testSnappingWithThePartsNearbyIsTheSame() {
        let catalog = PartCatalog.default
        var rng = SystemRandomNumberGenerator()
        let kinds = ["pipe.straight.4", "pipe.elbow90", "pipe.tee", "struct.foundation", "struct.cement.4", "prop.gauge"]
        var town = Construct(id: 7)
        for _ in 0..<900 {
            town.place(partId: kinds.randomElement(using: &rng)!,
                       at: Cell3(.random(in: -60...60), .random(in: 0...6), .random(in: -60...60)),
                       rot: Orientation24(rawValue: .random(in: 0..<24))!, catalog: catalog)
        }
        func near(_ cell: Cell3, _ ray: (o: SIMD3<Double>, d: SIMD3<Double>)) -> Bool {
            let to = town.cellCenterInHost(cell) - ray.o
            let t = max(0, (to * ray.d).sum()), off = to - ray.d * t
            // Its corner may be that much nearer than its middle.
            return (off * off).sum().squareRoot() <= BuildSnapper.portReach(cellSize: Double(town.cellSize), at: t) + 0.5 + 0.22
        }
        var ports = 0, faces = 0
        for i in 0..<300 {
            let o = SIMD3<Double>(.random(in: -20...20), .random(in: 3...12), .random(in: -20...20))
            var d = SIMD3<Double>(.random(in: -14...14), 0.5, .random(in: -14...14)) - o
            d /= (d * d).sum().squareRoot()
            let t = -o.y / d.y
            var few = town
            few.parts = town.parts.filter { town.occupiedCells(of: $0, catalog: catalog).contains { near($0, (o, d)) } }
            func snap(_ construct: Construct, _ around: BuildSnapper.PartsAround?) -> BuildCandidate? {
                BuildSnapper.snap(
                    partId: kinds[i % kinds.count], requestedRot: Orientation24(rawValue: UInt8(i % 24))!, portIndex: UInt8(i % 3),
                    snapCells: 1, rayOrigin: o, rayDir: d, constructs: [construct], catalog: catalog,
                    terrainHit: (-1, o + d * t, false), around: around
                )
            }
            let all = snap(town, nil)
            XCTAssertEqual(all, snap(few) { _, lo, hi in
                town.parts.filter { town.occupiedCells(of: $0, catalog: catalog).contains { c in
                    c.x >= lo.x && c.x <= hi.x && c.y >= lo.y && c.y <= hi.y && c.z >= lo.z && c.z <= hi.z
                } }
            })
            switch all?.snapKind {
            case .port: ports += 1
            case .constructGrid: faces += 1
            default: break
            }
        }
        XCTAssertGreaterThan(ports, 20)
        XCTAssertGreaterThan(faces, 20)
    }

    func testCementWallsLineUpAndSinkTheirFooting() throws {
        let catalog = PartCatalog.default
        var c = Construct(id: 1, hostNodeId: 1)
        func snap(_ id: String, from: SIMD3<Double>, to: SIMD3<Double>, rot: Orientation24 = .identity,
                  ground: SIMD3<Double>? = nil) -> BuildCandidate? {
            let d = to - from
            return BuildSnapper.snap(
                partId: id, requestedRot: rot, portIndex: 0, snapCells: 1, rayOrigin: from,
                rayDir: d / (d * d).sum().squareRoot(), constructs: [c], catalog: catalog,
                terrainHit: ground.map { (hostNodeId: 1, hostPoint: $0, isPlanet: false) }
            )
        }
        let onGround = try XCTUnwrap(snap("struct.cement.2", from: SIMD3(0.1, 10, 0.1), to: SIMD3(0.1, 0, 0.1), ground: SIMD3(0.1, 0.05, 0.1)))
        XCTAssertEqual(onGround.cell, Cell3(0, -4, 0), "a metre into the ground")
        let wall = try XCTUnwrap(c.place(partId: onGround.partId, at: onGround.cell, catalog: catalog))

        // Anywhere on its end, a wall or a gate goes on from it, feet level.
        for (y, z) in [(0.2, 0.1), (1.0, 0.9), (1.9, 0.5)] {
            for id in ["struct.cement.2", "struct.cement.4", "struct.gate.sluice"] {
                let beside = try XCTUnwrap(snap(id, from: SIMD3(8, y, z), to: SIMD3(2, y, z)))
                XCTAssertEqual(beside.cell, Cell3(8, -4, 0))
                XCTAssertTrue(beside.isValid)
            }
        }
        // A corner: turned, it meets the end with one edge flush.
        let turned = Orientation24.identity.rotatedYaw90()
        for (z, edge) in [(0.05, -4), (0.95, 0)] as [(Double, Int32)] {
            let corner = try XCTUnwrap(snap("struct.cement.2", from: SIMD3(8, 1, z), to: SIMD3(2, 1, z), rot: turned))
            let cells = catalog["struct.cement.2"]!.footprint.map { corner.cell + turned.rotate($0) }
            XCTAssertEqual(cells.map(\.x).min(), 8)
            XCTAssertEqual(cells.map(\.y).min(), -4)
            XCTAssertEqual(cells.map(\.z).min(), edge)
            XCTAssertTrue(corner.isValid)
        }
        let above = try XCTUnwrap(snap("struct.cement.2", from: SIMD3(1.2, 9, 0.4), to: SIMD3(1.2, 2, 0.4)))
        XCTAssertEqual(above.cell, Cell3(0, 8, 0))

        // The ground in front of it is the ground, not the footing below.
        let front = SIMD3(1.0, 0.0, 1.3)
        let beyond = try XCTUnwrap(snap("struct.cement.2", from: SIMD3(1, 4, 5.3), to: front, ground: front))
        XCTAssertEqual(beyond.snapKind, .terrain)
        XCTAssertEqual(c.parts.count, Int(wall.id))
    }

    func testCatalogHierarchyDescriptionsAndSearch() {
        let catalog = PartCatalog.default
        XCTAssertFalse(catalog.allParts.isEmpty)

        // Every built-in part has a nested hierarchy path, description, and specs.
        for part in catalog.allParts {
            XCTAssertGreaterThanOrEqual(part.effectivePath.count, 2, "\(part.id) should have a nested hierarchy path")
            XCTAssertFalse(part.effectiveSummary.isEmpty, "\(part.id) should have a description")
            XCTAssertFalse(part.specRows.isEmpty, "\(part.id) should have spec rows")
        }

        // Full tree preserves all parts.
        let fullTree = catalog.buildTree()
        XCTAssertEqual(fullTree.map(\.title), ["Hydraulics", "Structures", "Power", "Props"])
        let totalInTree = fullTree.reduce(0) { $0 + $1.totalPartCount }
        XCTAssertEqual(totalInTree, catalog.allParts.count)

        // Hydraulics -> Pipes -> Straight / Fittings / Flow Control is 3 levels deep.
        let hydraulics = fullTree.first(where: { $0.title == "Hydraulics" })
        let pipes = hydraulics?.children.first(where: { $0.title == "Pipes" })
        XCTAssertEqual(pipes?.children.map(\.title), ["Straight", "Fittings", "Flow Control"])

        // Multi-token search filters across name, description, hierarchy, and specs.
        let turbineTree = catalog.buildTree(matching: "50 kW dam")
        XCTAssertEqual(turbineTree.reduce(0) { $0 + $1.totalPartCount }, 1)
        XCTAssertEqual(turbineTree.first?.children.first?.parts.first?.id, "power.turbine")

        // Search with no matches returns an empty tree.
        XCTAssertTrue(catalog.buildTree(matching: "nonexistent-xyz-part").isEmpty)
    }

    func testPartThumbnailRendererProceduralAndGLB() throws {
        let catalog = PartCatalog.default
        let root = URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent()
            .deletingLastPathComponent()
            .deletingLastPathComponent()
        let partsDir = root.appendingPathComponent("Sources/LavaForgeEngine/Resources/Parts", isDirectory: true)

        // Procedural part (sluice gate with sliding panel) + GLB model (turbine).
        for id in ["pipe.straight.4", "struct.gate.sluice", "power.turbine", "power.pylon"] {
            let part = try XCTUnwrap(catalog[id])
            let w = 96, h = 72
            let rgba = PartThumbnailRenderer.render(part, width: w, height: h, modelSearchDirs: [partsDir])
            XCTAssertEqual(rgba.count, w * h * 4)

            // Verify geometry actually rendered (pixels differ from the top-left background).
            let bgR = rgba[0], bgG = rgba[1], bgB = rgba[2]
            var litPixels = 0
            for i in stride(from: 0, to: rgba.count, by: 4) {
                let dr = abs(Int(rgba[i]) - Int(bgR))
                let dg = abs(Int(rgba[i + 1]) - Int(bgG))
                let db = abs(Int(rgba[i + 2]) - Int(bgB))
                if dr + dg + db > 45 { litPixels += 1 }
            }
            XCTAssertGreaterThan(litPixels, 120, "\(id) thumbnail should contain rendered geometry")
        }
    }

    func testBulkPlacementPlanAndCollisionCheck() throws {
        let catalog = PartCatalog.default
        let cube = try XCTUnwrap(catalog["struct.cement.1"])
        XCTAssertTrue(cube.isBulkPlaceable)
        XCTAssertTrue(try XCTUnwrap(catalog["struct.foundation"]).isBulkPlaceable)
        XCTAssertTrue(try XCTUnwrap(catalog["struct.cement.2"]).isBulkPlaceable)
        XCTAssertFalse(try XCTUnwrap(catalog["struct.gate.sluice"]).isBulkPlaceable)
        XCTAssertFalse(try XCTUnwrap(catalog["pipe.straight.4"]).isBulkPlaceable)
        XCTAssertTrue(try XCTUnwrap(ProceduralPartMeshes.generate("struct.cement.1")).isValid)

        // 3 × 2 horizontal platform of 1 m cement cubes (stride 4×4×4 cells).
        var c = Construct(id: 1, hostNodeId: -1)
        // Occupy the middle cell (4, 0, 0) to verify per-slot validity.
        XCTAssertNotNil(c.place(partId: "struct.cement.1", at: Cell3(4, 0, 0), catalog: catalog))

        let plan = try XCTUnwrap(BuildBulkPlan.plan(
            partId: "struct.cement.1",
            startCell: Cell3(0, 0, 0),
            endCell: Cell3(8, 0, 4),
            rot: .identity,
            construct: c,
            catalog: catalog
        ))
        XCTAssertEqual(plan.dimensions, Cell3(3, 1, 2))
        XCTAssertEqual(plan.items.count, 6)
        XCTAssertEqual(plan.validCount, 5)
        XCTAssertFalse(plan.items.first(where: { $0.cell == Cell3(4, 0, 0) })!.isValid)

        // Rotated 2 m cement wall (8×12×4 -> rotated 90° becomes stride 4×12×8).
        let rot90 = Orientation24.identity.rotatedYaw90()
        let wallPlan = try XCTUnwrap(BuildBulkPlan.plan(
            partId: "struct.cement.2",
            startCell: Cell3(0, 0, 0),
            endCell: Cell3(0, 0, 16),
            rot: rot90,
            construct: nil,
            catalog: catalog
        ))
        XCTAssertEqual(wallPlan.stride, Cell3(4, 12, 8))
        XCTAssertEqual(wallPlan.items.map(\.cell), [Cell3(0, 0, 0), Cell3(0, 0, 8), Cell3(0, 0, 16)])

        // Respects maxCount cap on huge drags.
        let capped = try XCTUnwrap(BuildBulkPlan.plan(
            partId: "struct.cement.1",
            startCell: .zero,
            endCell: Cell3(400, 0, 400),
            rot: .identity,
            construct: nil,
            catalog: catalog,
            maxCount: 25
        ))
        XCTAssertLessThanOrEqual(capped.items.count, 25)

        // Plane auto-selection from snapped face and Tab cycle order.
        XCTAssertEqual(BuildBulkPlane.forSnapFace(nil), .xz)
        XCTAssertEqual(BuildBulkPlane.forSnapFace(.posY), .xz)
        XCTAssertEqual(BuildBulkPlane.forSnapFace(.posZ), .xy)
        XCTAssertEqual(BuildBulkPlane.forSnapFace(.negX), .zy)
        XCTAssertEqual(BuildBulkPlane.xz.next, .xy)
        XCTAssertEqual(BuildBulkPlane.xy.next, .zy)
        XCTAssertEqual(BuildBulkPlane.zy.next, .xz)

        // Ray projection onto XY vertical wall plane produces X + Y deltas, keeping Z fixed.
        let xyTarget = BuildBulkPlan.targetCell(
            startCell: .zero,
            rot: .identity,
            cellSize: kDefaultBuildCellSize,
            part: cube,
            plane: .xy,
            localRayOrigin: SIMD3(0.375, 0.375, 5.375),
            localRayDir: SIMD3(2.0, 2.0, -5.0)
        )
        XCTAssertEqual(xyTarget, Cell3(8, 8, 0))
    }

    func testGreedyBlockMesherMergesSameMaterialAndSplitsDifferentMaterials() throws {
        let catalog = PartCatalog.default
        var c = Construct(id: 1, hostNodeId: -1)

        // Place a 10 × 1 × 1 row of identical Cement Cube 1m blocks (120 raw tris -> 12 merged tris).
        for i in 0..<10 {
            XCTAssertNotNil(c.place(partId: "struct.cement.1", at: Cell3(Int32(i * 4), 0, 0), catalog: catalog))
        }
        let uniform = GreedyBlockMesher.mesh(parts: c.parts, in: c, originCell: .zero, catalog: catalog)
        XCTAssertEqual(uniform.count, 1, "10 identical cubes should merge into 1 material batch")
        XCTAssertTrue(uniform[0].mesh.isValid)
        XCTAssertEqual(uniform[0].mesh.indices.count / 3, 12, "10-cube prism should have exactly 12 triangles (6 faces × 2)")

        // Check planar meter UVs on the +Z face span 0..10 m horizontally and 0..1 m vertically.
        let maxU = uniform[0].mesh.uvs.map(\.x).max() ?? 0
        let maxV = uniform[0].mesh.uvs.map(\.y).max() ?? 0
        XCTAssertEqual(maxU, 10.0, accuracy: 0.001)
        XCTAssertEqual(maxV, 1.0, accuracy: 0.001)

        // Paint cube #5 red -> splits into 2 material batches, still culling all internal faces!
        c.parts[5].state = PartState(color: [0.85, 0.2, 0.2, 1.0])
        let mixed = GreedyBlockMesher.mesh(parts: c.parts, in: c, originCell: .zero, catalog: catalog)
        XCTAssertEqual(mixed.count, 2, "2 materials should produce 2 batches")
        for batch in mixed {
            XCTAssertTrue(batch.mesh.isValid)
        }
        // Left 5 cubes (10 tris, right internal face culled) + right 4 cubes (10 tris, left internal face culled)
        // + middle red cube (8 tris, both left & right internal faces culled) = 28 tris total!
        let totalTris = mixed.reduce(0) { $0 + $1.mesh.indices.count / 3 }
        XCTAssertEqual(totalTris, 28)

        // Place a Cement Wall 2m directly below cubes 0..1 -> shared horizontal seam is culled!
        var c2 = Construct(id: 2, hostNodeId: -1)
        XCTAssertNotNil(c2.place(partId: "struct.cement.2", at: Cell3(0, 0, 0), catalog: catalog))
        XCTAssertNotNil(c2.place(partId: "struct.cement.1", at: Cell3(0, 12, 0), catalog: catalog))
        XCTAssertNotNil(c2.place(partId: "struct.cement.1", at: Cell3(4, 12, 0), catalog: catalog))
        let stacked = GreedyBlockMesher.mesh(parts: c2.parts, in: c2, originCell: .zero, catalog: catalog)
        XCTAssertEqual(stacked.count, 1)
        XCTAssertEqual(stacked[0].mesh.indices.count / 3, 12, "wall + 2 flush cubes on top form one 12-triangle prism")

        // Verify BuildMaterial (Concrete vs Red Brick) splits batches cleanly and generates valid textures.
        var c3 = Construct(id: 3, hostNodeId: -1)
        XCTAssertNotNil(c3.place(partId: "struct.cement.1", at: Cell3(0, 0, 0), catalog: catalog))
        XCTAssertNotNil(c3.place(partId: "struct.cement.1", at: Cell3(4, 0, 0), state: PartState(material: BuildMaterial.redBrick.rawValue), catalog: catalog))
        let brickMix = GreedyBlockMesher.mesh(parts: c3.parts, in: c3, originCell: .zero, catalog: catalog)
        XCTAssertEqual(brickMix.count, 2)
        XCTAssertEqual(Set(brickMix.map(\.material.materialId)), [BuildMaterial.concrete.rawValue, BuildMaterial.redBrick.rawValue])
        for m in BuildMaterial.allCases {
            let (albedo, normal) = m.generateTextures(size: 64)
            XCTAssertEqual(albedo.count, 64 * 64 * 4)
            XCTAssertEqual(normal.count, 64 * 64 * 4)
        }
    }
}
