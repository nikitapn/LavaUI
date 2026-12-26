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

        // 4 steps of 90° return to identity on every axis.
        var ry = Orientation24.identity
        var rx = Orientation24.identity
        for _ in 0..<4 {
            ry = ry.rotatedYaw90()
            rx = rx.rotatedPitch90()
        }
        XCTAssertEqual(ry, .identity)
        XCTAssertEqual(rx, .identity)
    }

    func testBuiltInCatalogAndProceduralMeshesAreValid() {
        let catalog = PartCatalog.default
        XCTAssertEqual(catalog.allParts.count, 42)

        for part in catalog.allParts {
            XCTAssertFalse(part.footprint.isEmpty, "Empty footprint for \(part.id)")
            if case .procedural(let key) = part.mesh {
                guard let mesh = ProceduralPartMeshes.generate(key) else {
                    XCTFail("Missing procedural mesh for \(key)")
                    continue
                }
                XCTAssertTrue(mesh.isValid, "Invalid mesh for \(key)")
            } else if case .model = part.mesh {
                XCTAssertTrue(part.power != nil || part.id == "prop.person")
            } else {
                XCTFail("Expected procedural mesh for built-in part \(part.id)")
            }
        }
    }

    /// The engine hands the snapper only what is near the ray, and what is
    /// round the ghost when it asks: it must come to the same place.
    /// parts.json, whose footprints are short for lists of cells.
    func testPartsComeFromTheirFile() throws {
        let catalog = PartCatalog.default
        XCTAssertEqual(catalog.orderedIds.count, 42)
        XCTAssertEqual(catalog.orderedIds.first, "pipe.straight.1")
        XCTAssertEqual(catalog["power.turbine"]?.footprint, PartDef.boxFootprint(12, 17, 4))
        // Hollow, and narrow at its top.
        let pylon = Set(catalog["power.pylon"]?.footprint ?? [])
        XCTAssertTrue(pylon.isSuperset(of: [Cell3(0, 0, 0), Cell3(9, 0, 9), Cell3(4, 67, 4), Cell3(5, 67, 5)]))
        XCTAssertTrue(pylon.isDisjoint(with: [Cell3(4, 5, 4), Cell3(3, 67, 4), Cell3(4, 68, 4)]))
        XCTAssertEqual(catalog["pipe.pump"]?.hydraulic, .pump(maxHeadMeters: 30, maxFlowM3s: 0.05, diameter: 0.20))
        // What was written before it, with every cell.
        XCTAssertEqual(try JSONDecoder().decode([PartDef].self, from: JSONEncoder().encode(catalog.allParts)), catalog.allParts)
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
        XCTAssertEqual(fullTree.map(\.title), ["Hydraulics", "Structures", "Power", "Geology", "Props"])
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
        let partsDir = root.appendingPathComponent("forge/models", isDirectory: true)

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
}
