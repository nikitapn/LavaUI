import Foundation
import LavaForgeMath

/// One branch in the nested build catalog hierarchy.
public struct BuildCatalogNode: Identifiable, Equatable, Sendable {
    /// Stable path identifier joined with `"/"` (e.g. `"Hydraulics/Pipes/Straight"`).
    public var id: String
    public var title: String
    public var children: [BuildCatalogNode]
    public var parts: [PartDef]

    public var totalPartCount: Int {
        parts.count + children.reduce(0) { $0 + $1.totalPartCount }
    }

    public init(id: String, title: String, children: [BuildCatalogNode] = [], parts: [PartDef] = []) {
        self.id = id
        self.title = title
        self.children = children
        self.parts = parts
    }
}

/// Registry of built-in and project-loaded buildable 3D parts.
public struct PartCatalog: Sendable {
    public private(set) var orderedIds: [String] = []
    public private(set) var byId: [String: PartDef] = [:]

    public init(parts: [PartDef] = Self.builtInParts) {
        for part in parts {
            register(part)
        }
    }

    public static let `default` = PartCatalog()

    public subscript(id: String) -> PartDef? {
        byId[id]
    }

    public var allParts: [PartDef] {
        orderedIds.compactMap { byId[$0] }
    }

    public func parts(in category: PartCategory) -> [PartDef] {
        orderedIds.compactMap { id in
            guard let p = byId[id], p.category == category else { return nil }
            return p
        }
    }

    /// Build a nested category tree from all parts matching `query` (or all parts when empty).
    /// Preserves catalog registration order at every level and prunes empty branches.
    public func buildTree(matching query: String = "") -> [BuildCatalogNode] {
        let trimmed = query.trimmingCharacters(in: .whitespacesAndNewlines)
        let matching = allParts.filter { trimmed.isEmpty || $0.matchesSearch(trimmed) }

        final class Builder {
            let id: String
            let title: String
            var childOrder: [String] = []
            var children: [String: Builder] = [:]
            var parts: [PartDef] = []

            init(id: String, title: String) {
                self.id = id
                self.title = title
            }

            func insert(_ part: PartDef, along path: ArraySlice<String>) {
                guard let head = path.first else {
                    parts.append(part)
                    return
                }
                let nextId = id.isEmpty ? head : "\(id)/\(head)"
                let child: Builder
                if let existing = children[head] {
                    child = existing
                } else {
                    child = Builder(id: nextId, title: head)
                    children[head] = child
                    childOrder.append(head)
                }
                child.insert(part, along: path.dropFirst())
            }

            func freeze() -> BuildCatalogNode {
                BuildCatalogNode(
                    id: id,
                    title: title,
                    children: childOrder.map { children[$0]!.freeze() },
                    parts: parts
                )
            }
        }

        let root = Builder(id: "", title: "")
        for part in matching {
            root.insert(part, along: part.effectivePath[...])
        }
        return root.childOrder.map { root.children[$0]!.freeze() }
    }

    public mutating func register(_ part: PartDef) {
        if byId[part.id] == nil {
            orderedIds.append(part.id)
        }
        byId[part.id] = part
    }

    /// Merge external part definitions decoded from a JSON catalog file.
    public mutating func loadJSON(_ data: Data) throws {
        let defs = try JSONDecoder().decode([PartDef].self, from: data)
        for def in defs {
            register(def)
        }
    }

    /// The sluice gate's sill, two piers and the beam across their tops.
    static let sluiceFrame = [
        CellBox(.zero, Cell3(11, 3, 3)),
        CellBox(Cell3(0, 4, 0), Cell3(1, 20, 3)),
        CellBox(Cell3(10, 4, 0), Cell3(11, 20, 3)),
        CellBox(Cell3(2, 20, 0), Cell3(9, 20, 3)),
    ]
    static let sluicePanel = CellBox(Cell3(2, 4, 1), Cell3(9, 11, 2))

    /// The 24 built-in starter parts calibrated to the 0.25 m build grid.
    public static let builtInParts: [PartDef] = [
        // MARK: Pipes (Ø0.20 m inner, fits cleanly inside 1×1 = 0.25 m cross-section)
        PartDef(
            id: "pipe.straight.1",
            displayName: "Pipe 0.25m",
            category: .pipe,
            footprint: [Cell3(0, 0, 0)],
            ports: [
                PortDef(id: 0, cell: Cell3(0, 0, 0), dir: .negZ, kind: .water, diameter: 0.20),
                PortDef(id: 1, cell: Cell3(0, 0, 0), dir: .posZ, kind: .water, diameter: 0.20),
            ],
            hydraulic: .pipe(length: 0.25, diameter: 0.20, roughness: 0.00015),
            mesh: .procedural("pipe.straight.1"),
            defaultColor: [0.58, 0.64, 0.70, 1.0],
            metallic: 0.55,
            roughness: 0.35,
            hierarchyPath: ["Hydraulics", "Pipes", "Straight"],
            summary: "Short 0.25 m straight steel pipe segment (Ø0.20 m bore) for tight transitions and manifold spacing."
        ),
        PartDef(
            id: "pipe.straight.2",
            displayName: "Pipe 0.5m",
            category: .pipe,
            footprint: [Cell3(0, 0, 0), Cell3(0, 0, 1)],
            ports: [
                PortDef(id: 0, cell: Cell3(0, 0, 0), dir: .negZ, kind: .water, diameter: 0.20),
                PortDef(id: 1, cell: Cell3(0, 0, 1), dir: .posZ, kind: .water, diameter: 0.20),
            ],
            hydraulic: .pipe(length: 0.50, diameter: 0.20, roughness: 0.00015),
            mesh: .procedural("pipe.straight.2"),
            defaultColor: [0.58, 0.64, 0.70, 1.0],
            metallic: 0.55,
            roughness: 0.35,
            hierarchyPath: ["Hydraulics", "Pipes", "Straight"],
            summary: "Half-meter straight pipe section (Ø0.20 m bore) for medium runs and aligning fittings."
        ),
        PartDef(
            id: "pipe.straight.4",
            displayName: "Pipe 1m",
            category: .pipe,
            footprint: [Cell3(0, 0, 0), Cell3(0, 0, 1), Cell3(0, 0, 2), Cell3(0, 0, 3)],
            ports: [
                PortDef(id: 0, cell: Cell3(0, 0, 0), dir: .negZ, kind: .water, diameter: 0.20),
                PortDef(id: 1, cell: Cell3(0, 0, 3), dir: .posZ, kind: .water, diameter: 0.20),
            ],
            hydraulic: .pipe(length: 1.00, diameter: 0.20, roughness: 0.00015),
            mesh: .procedural("pipe.straight.4"),
            defaultColor: [0.58, 0.64, 0.70, 1.0],
            metallic: 0.55,
            roughness: 0.35,
            hierarchyPath: ["Hydraulics", "Pipes", "Straight"],
            summary: "Standard 1 m straight pressurized pipe (Ø0.20 m bore) for long water supply runs."
        ),
        PartDef(
            id: "pipe.elbow90",
            displayName: "Elbow 90°",
            category: .pipe,
            footprint: [Cell3(0, 0, 0)],
            ports: [
                PortDef(id: 0, cell: Cell3(0, 0, 0), dir: .negZ, kind: .water, diameter: 0.20),
                PortDef(id: 1, cell: Cell3(0, 0, 0), dir: .posX, kind: .water, diameter: 0.20),
            ],
            hydraulic: .junction(minorLossK: 0.9, diameter: 0.20),
            mesh: .procedural("pipe.elbow90"),
            defaultColor: [0.52, 0.58, 0.65, 1.0],
            metallic: 0.55,
            roughness: 0.38,
            hierarchyPath: ["Hydraulics", "Pipes", "Fittings"],
            summary: "90-degree bent pipe elbow for turning a water line cleanly around corners or vertically."
        ),
        PartDef(
            id: "pipe.tee",
            displayName: "Tee Junction",
            category: .pipe,
            footprint: [Cell3(0, 0, 0)],
            ports: [
                PortDef(id: 0, cell: Cell3(0, 0, 0), dir: .negZ, kind: .water, diameter: 0.20),
                PortDef(id: 1, cell: Cell3(0, 0, 0), dir: .posZ, kind: .water, diameter: 0.20),
                PortDef(id: 2, cell: Cell3(0, 0, 0), dir: .posX, kind: .water, diameter: 0.20),
            ],
            hydraulic: .junction(minorLossK: 1.2, diameter: 0.20),
            mesh: .procedural("pipe.tee"),
            defaultColor: [0.52, 0.58, 0.65, 1.0],
            metallic: 0.55,
            roughness: 0.38,
            hierarchyPath: ["Hydraulics", "Pipes", "Fittings"],
            summary: "Three-way T-junction for branching or merging two pipe runs into a main line."
        ),
        PartDef(
            id: "pipe.cross",
            displayName: "Cross Junction",
            category: .pipe,
            footprint: [Cell3(0, 0, 0)],
            ports: [
                PortDef(id: 0, cell: Cell3(0, 0, 0), dir: .negZ, kind: .water, diameter: 0.20),
                PortDef(id: 1, cell: Cell3(0, 0, 0), dir: .posZ, kind: .water, diameter: 0.20),
                PortDef(id: 2, cell: Cell3(0, 0, 0), dir: .posX, kind: .water, diameter: 0.20),
                PortDef(id: 3, cell: Cell3(0, 0, 0), dir: .negX, kind: .water, diameter: 0.20),
            ],
            hydraulic: .junction(minorLossK: 1.5, diameter: 0.20),
            mesh: .procedural("pipe.cross"),
            defaultColor: [0.52, 0.58, 0.65, 1.0],
            metallic: 0.55,
            roughness: 0.38,
            hierarchyPath: ["Hydraulics", "Pipes", "Fittings"],
            summary: "Four-way cross fitting connecting four orthogonal pipe branches at a single cell."
        ),
        PartDef(
            id: "pipe.valve",
            displayName: "Valve",
            category: .pipe,
            footprint: [Cell3(0, 0, 0)],
            ports: [
                PortDef(id: 0, cell: Cell3(0, 0, 0), dir: .negZ, kind: .water, diameter: 0.20),
                PortDef(id: 1, cell: Cell3(0, 0, 0), dir: .posZ, kind: .water, diameter: 0.20),
            ],
            hydraulic: .valve(diameter: 0.20, checkValve: false),
            mesh: .procedural("pipe.valve"),
            defaultColor: [0.78, 0.26, 0.22, 1.0],
            metallic: 0.35,
            roughness: 0.42,
            hierarchyPath: ["Hydraulics", "Pipes", "Flow Control"],
            summary: "Inline shutoff and throttling valve for isolating branches or regulating pipe flow."
        ),

        // MARK: Machines
        PartDef(
            id: "pipe.pump",
            displayName: "Water Pump",
            category: .machine,
            footprint: PartDef.boxFootprint(2, 2, 3),
            ports: [
                PortDef(id: 0, cell: Cell3(0, 0, 0), dir: .negZ, kind: .water, diameter: 0.20),
                PortDef(id: 1, cell: Cell3(0, 0, 2), dir: .posZ, kind: .water, diameter: 0.20),
            ],
            hydraulic: .pump(maxHeadMeters: 30.0, maxFlowM3s: 1.5, diameter: 0.20),
            mesh: .procedural("pipe.pump"),
            defaultColor: [0.24, 0.48, 0.72, 1.0],
            metallic: 0.45,
            roughness: 0.38,
            hierarchyPath: ["Hydraulics", "Machines"],
            summary: "Centrifugal booster pump generating up to 30 m of pressure head to lift water uphill."
        ),
        PartDef(
            id: "pipe.intake",
            displayName: "Water Intake",
            category: .machine,
            footprint: [Cell3(0, 0, 0), Cell3(0, 0, 1)],
            ports: [
                PortDef(id: 0, cell: Cell3(0, 0, 1), dir: .posZ, kind: .water, diameter: 0.20),
            ],
            hydraulic: .intake(maxFlowM3s: 2.0, diameter: 0.20),
            mesh: .procedural("pipe.intake"),
            defaultColor: [0.34, 0.56, 0.52, 1.0],
            metallic: 0.50,
            roughness: 0.45,
            allowsTerrainOverlap: true,
            hierarchyPath: ["Hydraulics", "Machines"],
            summary: "Submerged screened intake that draws flood or reservoir water into a pipe network."
        ),
        PartDef(
            id: "pipe.outlet",
            displayName: "Water Outlet",
            category: .machine,
            footprint: [Cell3(0, 0, 0), Cell3(0, 0, 1)],
            ports: [
                PortDef(id: 0, cell: Cell3(0, 0, 0), dir: .negZ, kind: .water, diameter: 0.20),
            ],
            hydraulic: .outlet(nozzleDiameter: 0.18),
            mesh: .procedural("pipe.outlet"),
            defaultColor: [0.76, 0.54, 0.24, 1.0],
            metallic: 0.55,
            roughness: 0.35,
            hierarchyPath: ["Hydraulics", "Machines"],
            summary: "Discharge nozzle that releases pressurized pipe water back into the world."
        ),

        // MARK: Storage
        PartDef(
            id: "pipe.tank.small",
            displayName: "Buffer Tank",
            category: .storage,
            footprint: PartDef.boxFootprint(4, 6, 4),
            ports: [
                PortDef(id: 0, cell: Cell3(1, 0, 0), dir: .negZ, kind: .water, diameter: 0.20),
                PortDef(id: 1, cell: Cell3(1, 0, 3), dir: .posZ, kind: .water, diameter: 0.20),
                PortDef(id: 2, cell: Cell3(0, 0, 1), dir: .negX, kind: .water, diameter: 0.20),
                PortDef(id: 3, cell: Cell3(3, 0, 1), dir: .posX, kind: .water, diameter: 0.20),
                PortDef(id: 4, cell: Cell3(1, 5, 1), dir: .posY, kind: .water, diameter: 0.20),
            ],
            hydraulic: .tank(capacityM3: 1.0, baseHeight: 0.0, topHeight: 1.5),
            mesh: .procedural("pipe.tank.small"),
            defaultColor: [0.74, 0.78, 0.82, 1.0],
            metallic: 0.40,
            roughness: 0.32,
            blocksWater: true,
            hierarchyPath: ["Hydraulics", "Storage"],
            summary: "1 m³ vertical surge tank with four base ports and a top vent to stabilize pipe pressure."
        ),

        // MARK: Structural & Small Props
        PartDef(
            id: "struct.foundation",
            displayName: "Foundation 1m",
            category: .structural,
            footprint: PartDef.boxFootprint(4, 1, 4),
            ports: [
                PortDef(id: 0, cell: Cell3(0, 0, 1), dir: .negX, kind: .structural, diameter: 0),
                PortDef(id: 1, cell: Cell3(3, 0, 1), dir: .posX, kind: .structural, diameter: 0),
                PortDef(id: 2, cell: Cell3(1, 0, 0), dir: .negZ, kind: .structural, diameter: 0),
                PortDef(id: 3, cell: Cell3(1, 0, 3), dir: .posZ, kind: .structural, diameter: 0),
            ],
            hydraulic: nil,
            mesh: .procedural("struct.foundation"),
            defaultColor: [0.46, 0.48, 0.50, 1.0],
            metallic: 0.10,
            roughness: 0.78,
            allowsTerrainOverlap: true,
            hierarchyPath: ["Structures", "Foundations"],
            summary: "1 × 1 m concrete pad that embeds into sloped terrain to create a level building deck. Drag to bulk-fill platforms."
        ),
        PartDef(
            id: "struct.cement.1",
            displayName: "Cement Cube 1m",
            category: .structural,
            footprint: PartDef.boxFootprint(4, 4, 4),
            ports: [],
            mesh: .procedural("struct.cement.1"),
            defaultColor: [0.66, 0.65, 0.62, 1.0],
            metallic: 0.0,
            roughness: 0.90,
            allowsTerrainOverlap: true,
            solids: [CellBox(.zero, Cell3(3, 3, 3))],
            hierarchyPath: ["Structures", "Blocks"],
            summary: "1 × 1 × 1 m solid concrete block for custom walls, piers, and structures. Click and drag in Place mode for bulk placement."
        ),
        // Cement for dams: a metre thick, with the lowest metre a footing in
        // the ground, and all of them level when put side by side.
        PartDef(
            id: "struct.cement.2",
            displayName: "Cement Wall 2m",
            category: .structural,
            footprint: PartDef.boxFootprint(8, 12, 4),
            ports: [],
            mesh: .procedural("struct.cement.2"),
            defaultColor: [0.66, 0.65, 0.62, 1.0],
            metallic: 0.0,
            roughness: 0.90,
            allowsTerrainOverlap: true,
            solids: [CellBox(.zero, Cell3(7, 11, 3))],
            footing: 4,
            hierarchyPath: ["Structures", "Dams & Walls"],
            summary: "2 m wide, 1 m thick reinforced concrete dam wall with a 1 m buried footing to seal against seepage. Drag to lay rows."
        ),
        PartDef(
            id: "struct.cement.4",
            displayName: "Cement Wall 4m",
            category: .structural,
            footprint: PartDef.boxFootprint(16, 20, 4),
            ports: [],
            mesh: .procedural("struct.cement.4"),
            defaultColor: [0.66, 0.65, 0.62, 1.0],
            metallic: 0.0,
            roughness: 0.90,
            allowsTerrainOverlap: true,
            solids: [CellBox(.zero, Cell3(15, 19, 3))],
            footing: 4,
            hierarchyPath: ["Structures", "Dams & Walls"],
            summary: "Large 4 m wide, 4 m tall concrete dam wall (plus 1 m footing) for impounding deep reservoirs. Drag to lay rows."
        ),
        // An opening 2 m wide and high at ground level. Shut, the panel is
        // level with a 2 m wall's crest; open, it is up between the piers.
        PartDef(
            id: "struct.gate.sluice",
            displayName: "Sluice Gate 2m",
            category: .structural,
            footprint: PartDef.boxFootprint(12, 21, 4),
            ports: [],
            mesh: .procedural("struct.gate.sluice"),
            defaultColor: [0.66, 0.65, 0.62, 1.0],
            metallic: 0.0,
            roughness: 0.90,
            allowsTerrainOverlap: true,
            solids: sluiceFrame,
            panel: SlidingPanel(
                mesh: .procedural("struct.gate.sluice.panel"),
                cells: sluicePanel, travel: 8,
                color: [0.62, 0.30, 0.13, 1.0], metallic: 0.45, roughness: 0.55
            ),
            footing: 4,
            hierarchyPath: ["Structures", "Gates"],
            summary: "Concrete spillway frame with a sliding steel gate. Use Operate mode to click or drag the gate open and regulate dam discharge."
        ),
        // MARK: Power (tools/forge-parts/make_parts.py models these)
        PartDef(
            id: "power.turbine",
            displayName: "Turbine",
            category: .power,
            footprint: PartDef.boxFootprint(12, 17, 4),
            ports: [],
            hydraulic: .turbine(bore: 1.32, height: 0.86, depth: 1.0),
            mesh: .model("turbine.glb"),
            allowsTerrainOverlap: true,
            blocksWater: true,
            solids: [CellBox(.zero, Cell3(11, 11, 3)), CellBox(Cell3(4, 12, 0), Cell3(7, 15, 3))],
            footing: 4,
            power: PowerSpec(.turbine(volts: 400, maxWatts: 50_000, efficiency: 0.85), terminals: [[Vec3(0.6, 2.88, 0)]]),
            hierarchyPath: ["Power", "Generation"],
            summary: "Hydroelectric dam turbine that converts head difference across a 1 m wall into up to 50 kW at 400 V."
        ),
        PartDef(
            id: "power.pole",
            displayName: "Cable Pole",
            category: .power,
            footprint: PartDef.boxFootprint(1, 23, 1),
            ports: [],
            mesh: .model("pole.glb"),
            allowsTerrainOverlap: true,
            footing: 2,
            power: PowerSpec(.pole, terminals: [[Vec3(-0.45, 4.87, 0), Vec3(0, 5.17, 0), Vec3(0.45, 4.87, 0)]]),
            hierarchyPath: ["Power", "Distribution"],
            summary: "Distribution utility pole for routing overhead power cables up to 40 m between structures."
        ),
        PartDef(
            id: "power.lamp",
            displayName: "Lamp",
            category: .power,
            footprint: PartDef.boxFootprint(1, 14, 1),
            ports: [],
            mesh: .model("lamp.glb"),
            allowsTerrainOverlap: true,
            footing: 1,
            power: PowerSpec(.load(volts: 400, watts: 1000), terminals: [[Vec3(0, 3.15, 0)]]),
            hierarchyPath: ["Power", "Loads"],
            summary: "400 V industrial floodlight drawing 1 kW. Lights up automatically when energized via Cable mode."
        ),
        PartDef(
            id: "power.transformer",
            displayName: "Transformer",
            category: .power,
            footprint: PartDef.boxFootprint(8, 9, 6),
            ports: [],
            mesh: .model("transformer.glb"),
            allowsTerrainOverlap: true,
            footing: 1,
            // As one for 63 kW: 1.5% lost in the windings at full load.
            power: PowerSpec(.transformer(low: 400, high: 10_000, ohms: 0.038, ironWatts: 150), terminals: [
                [Vec3(-0.5, 1.60, 0.12)],
                [Vec3(0.42, 1.92, 0.25), Vec3(0.42, 1.92, 0), Vec3(0.42, 1.92, -0.25)],
            ]),
            hierarchyPath: ["Power", "Distribution"],
            summary: "Bidirectional 400 V ↔ 10 kV step-up/step-down transformer to minimize cable losses over long transmission spans."
        ),
        PartDef(
            id: "power.pylon",
            displayName: "Pylon",
            category: .power,
            footprint: PartDef.towerFootprint(base: 10, top: 2, taper: 44, height: 68),
            ports: [],
            mesh: .model("pylon.glb"),
            allowsTerrainOverlap: true,
            solids: [CellBox(.zero, Cell3(9, 9, 9)), CellBox(Cell3(2, 10, 2), Cell3(7, 43, 7)), CellBox(Cell3(4, 44, 4), Cell3(5, 67, 5))],
            footing: 2,
            power: PowerSpec(.pole, terminals: [[Vec3(-2.4, 12.8, 0), Vec3(0, 16.6, 0), Vec3(2.4, 12.8, 0)]], reach: 160),
            hierarchyPath: ["Power", "Distribution"],
            summary: "High-voltage steel lattice transmission tower supporting long 160 m cable spans across valleys and rivers."
        ),
        PartDef(
            id: "logic.plc",
            displayName: "PLC Controller",
            category: .power,
            footprint: PartDef.boxFootprint(2, 2, 1),
            ports: [
                PortDef(id: 0, cell: Cell3(0, 0, 0), dir: .negY, kind: .structural, diameter: 0),
                PortDef(id: 1, cell: Cell3(1, 0, 0), dir: .negY, kind: .structural, diameter: 0),
            ],
            hydraulic: nil,
            mesh: .procedural("logic.plc"),
            defaultColor: [0.24, 0.32, 0.40, 1.0],
            metallic: 0.52,
            roughness: 0.38,
            power: PowerSpec(.load(volts: 400, watts: 50), terminals: [[Vec3(0.125, 0.38, 0)]]),
            hierarchyPath: ["Power", "Automation"],
            summary: "400 V (50 W) Programmable Logic Controller cabinet running IEC 61131-3 Structured Text at 10 Hz. Wire power in Cable mode; click in Operate mode (or press L) to program."
        ),
        PartDef(
            id: "logic.hmi",
            displayName: "HMI Touchscreen",
            category: .power,
            footprint: PartDef.boxFootprint(4, 3, 1),
            ports: [
                PortDef(id: 0, cell: Cell3(0, 0, 0), dir: .negY, kind: .structural, diameter: 0),
                PortDef(id: 1, cell: Cell3(3, 0, 0), dir: .negY, kind: .structural, diameter: 0),
            ],
            hydraulic: nil,
            mesh: .procedural("logic.hmi"),
            defaultColor: [0.18, 0.21, 0.26, 1.0],
            metallic: 0.62,
            roughness: 0.34,
            power: PowerSpec(.load(volts: 400, watts: 40), terminals: [[Vec3(0.375, 0.625, 0)]]),
            hierarchyPath: ["Power", "Automation"],
            summary: "400 V (40 W) 1.0 × 0.75 m GPU-rendered industrial HMI touchscreen with real 3D clicks. Displays live power, gauges, and PLC signals and actuates gates or turbines directly."
        ),
        PartDef(
            id: "prop.person",
            displayName: "Person (1.8 m)",
            category: .prop,
            footprint: PartDef.boxFootprint(2, 8, 1),
            ports: [],
            mesh: .model("person.glb"),
            allowsTerrainOverlap: true,
            footing: 0,
            hierarchyPath: ["Props", "Scale & Fixtures"],
            summary: "1.8 m human figure for judging architectural and dam scale in the scene."
        ),
        PartDef(
            id: "prop.gauge",
            displayName: "Pressure Gauge",
            category: .prop,
            footprint: [Cell3(0, 0, 0)],
            ports: [
                PortDef(id: 0, cell: Cell3(0, 0, 0), dir: .negY, kind: .structural, diameter: 0),
            ],
            hydraulic: nil,
            mesh: .procedural("prop.gauge"),
            defaultColor: [0.85, 0.78, 0.32, 1.0],
            metallic: 0.60,
            roughness: 0.28,
            hierarchyPath: ["Props", "Scale & Fixtures"],
            summary: "Brass dial pressure gauge prop that snaps onto pipes and structural surfaces."
        ),
        PartDef(
            id: "prop.bracket",
            displayName: "Pipe Bracket",
            category: .prop,
            footprint: [Cell3(0, 0, 0)],
            ports: [
                PortDef(id: 0, cell: Cell3(0, 0, 0), dir: .negY, kind: .structural, diameter: 0),
            ],
            hydraulic: nil,
            mesh: .procedural("prop.bracket"),
            defaultColor: [0.35, 0.38, 0.42, 1.0],
            metallic: 0.65,
            roughness: 0.48,
            hierarchyPath: ["Props", "Scale & Fixtures"],
            summary: "Steel mounting clamp for anchoring pipe runs to concrete walls and foundations."
        ),
    ]
}
