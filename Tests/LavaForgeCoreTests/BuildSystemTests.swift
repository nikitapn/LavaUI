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
}
