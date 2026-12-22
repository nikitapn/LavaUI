import Foundation
import LavaForgeMath

// MARK: - Construct -> 1D PipeNetwork Topology Compiler

/// Compiled 1D hydraulic network ready to hand to `CLavaForgeCMS` (`lf_cms_flood_set_pipes`).
public struct CompiledPipeNetwork: Equatable, Sendable {
    public struct Node: Equatable, Sendable {
        public var id: UInt32
        /// 0 = Junction, 1 = Tank, 2 = Intake, 3 = Outlet
        public var kind: UInt8
        public var pos: Vec3
        public var nozzleDir: Vec3
        public var tankArea: Double
        public var tankBaseElev: Double
        public var tankTopElev: Double
        public var capQuanta: UInt64
        public var nozzleDiameter: Double
    }

    public struct Edge: Equatable, Sendable {
        public var id: UInt32
        public var u: UInt32
        public var v: UInt32
        /// 0 = Pipe, 1 = Valve, 2 = Pump, 3 = Turbine
        public var kind: UInt8
        public var length: Double
        public var diameter: Double
        public var roughness: Double
        public var minorLossK: Double
        public var openFraction: Double
        public var checkValve: Bool
        public var pumpEnabled: Bool
        public var pumpMaxHead: Double
        public var pumpMaxFlow: Double
        /// Turbine: how much of its bore this edge is.
        public var share: Double = 1
    }

    public var nodes: [Node]
    public var edges: [Edge]

    public var isEmpty: Bool { nodes.isEmpty || edges.isEmpty }
}

/// Compiles one or more `Construct`s hosted on the same voxel/planet node into a
/// unified 1D `CompiledPipeNetwork` by fusing face-to-face water ports via union-find.
public enum PipeNetworkCompiler {
    private static let kQuantum: Double = 1.0 / 65536.0

    /// The edge ids of a turbine's two halves.
    public static func turbineEdge(_ construct: UInt32, _ part: UInt32, _ lane: Int) -> UInt32 {
        ((construct << 16) ^ part) | (lane == 0 ? 0 : 0x4000_0000)
    }

    public static func compile(
        constructs: [Construct],
        catalog: PartCatalog,
        isPlanet: Bool = false,
        planetRadius: Double = 0.0
    ) -> CompiledPipeNetwork {
        struct PortEndpoint: Hashable {
            let constructId: UInt32
            let partId: UInt32
            let portId: UInt8
        }

        // Union-find over all water port endpoints.
        var parent: [PortEndpoint: PortEndpoint] = [:]
        func find(_ x: PortEndpoint) -> PortEndpoint {
            var cur = x
            while let p = parent[cur], p != cur { cur = p }
            var c = x
            while let p = parent[c], p != cur {
                parent[c] = cur
                c = p
            }
            return cur
        }
        func unite(_ a: PortEndpoint, _ b: PortEndpoint) {
            let ra = find(a), rb = find(b)
            if ra != rb { parent[ra] = rb }
        }

        // Register all water ports and fuse internal junction/tank ports + face-to-face connections.
        var portWorldPos: [PortEndpoint: SIMD3<Double>] = [:]
        var partByKey: [UInt64: (Construct, PlacedPart, PartDef)] = [:]

        for construct in constructs {
            let cs = Double(construct.cellSize)
            for part in construct.parts {
                guard let def = catalog[part.partId], def.hydraulic != nil else { continue }
                let key = (UInt64(construct.id) << 32) | UInt64(part.id)
                partByKey[key] = (construct, part, def)

                let waterPorts = construct.resolvedPorts(of: part, catalog: catalog).filter { $0.kind == .water }
                var firstEp: PortEndpoint?
                for wp in waterPorts {
                    let ep = PortEndpoint(constructId: construct.id, partId: part.id, portId: wp.portId)
                    parent[ep] = ep
                    let cPos = construct.cellCenterInHost(wp.cell)
                    let d = SIMD3<Double>(Double(wp.dir.vector.x), Double(wp.dir.vector.y), Double(wp.dir.vector.z))
                    portWorldPos[ep] = cPos + construct.rotateToHost(d * (cs * 0.5))

                    // Junctions (elbow/tee/cross) and Tanks fuse all their own ports into one hydraulic node.
                    if let first = firstEp {
                        switch def.hydraulic {
                        case .junction, .tank:
                            unite(first, ep)
                        default:
                            break
                        }
                    } else {
                        firstEp = ep
                    }
                }
            }

            // Fuse face-to-face connected water ports between neighboring parts.
            for conn in construct.portConnections(catalog: catalog) where conn.kind == .water {
                let a = PortEndpoint(constructId: construct.id, partId: conn.partA, portId: conn.portA)
                let b = PortEndpoint(constructId: construct.id, partId: conn.partB, portId: conn.portB)
                if parent[a] != nil && parent[b] != nil {
                    unite(a, b)
                }
            }
        }

        // Assign compact sequential node indices to every equivalence class.
        var rootToIdx: [PortEndpoint: UInt32] = [:]
        var nodes: [CompiledPipeNetwork.Node] = []

        func nodeIndex(for ep: PortEndpoint) -> UInt32 {
            let r = find(ep)
            if let existing = rootToIdx[r] { return existing }
            let idx = UInt32(nodes.count)
            rootToIdx[r] = idx
            let p = portWorldPos[r] ?? .zero
            nodes.append(CompiledPipeNetwork.Node(
                id: idx + 1,
                kind: 0, // Junction by default
                pos: Vec3(Float(p.x), Float(p.y), Float(p.z)),
                nozzleDir: Vec3(0, 0, 1),
                tankArea: 1.0,
                tankBaseElev: 0.0,
                tankTopElev: 1.5,
                capQuanta: 0,
                nozzleDiameter: 0.18
            ))
            return idx
        }

        var edges: [CompiledPipeNetwork.Edge] = []

        for construct in constructs {
            let cs = Double(construct.cellSize)
            for part in construct.parts {
                guard let def = catalog[part.partId], let hyd = def.hydraulic else { continue }
                if case .turbine(let bore, let height, let depth) = hyd {
                    // From two columns of water, half the bore each, and far
                    // enough out that both are clear of the dam's.
                    let out = Double(depth) / 2 + 0.75
                    let d = construct.rotateToHost(part.rot.rotate(SIMD3<Double>(0, 0, 1)))
                    for lane in 0..<2 {
                        let first = UInt32(nodes.count)
                        for (kind, z) in [(UInt8(2), -out), (3, out)] {
                            let p = construct.hostPoint(of: part, def, SIMD3(lane == 0 ? -0.5 : 0.5, Double(height), z))
                            nodes.append(CompiledPipeNetwork.Node(
                                id: turbineEdge(construct.id, part.id, lane), kind: kind,
                                pos: Vec3(Float(p.x), Float(p.y), Float(p.z)),
                                nozzleDir: Vec3(Float(d.x), Float(d.y), Float(d.z)),
                                tankArea: 1.0, tankBaseElev: 0, tankTopElev: 0,
                                capQuanta: 0, nozzleDiameter: Double(bore)
                            ))
                        }
                        edges.append(CompiledPipeNetwork.Edge(
                            id: turbineEdge(construct.id, part.id, lane), u: first, v: first + 1, kind: 3,
                            length: Double(depth), diameter: Double(bore), roughness: 0, minorLossK: 0,
                            openFraction: 1.0, checkValve: true,
                            pumpEnabled: part.state?.enabled ?? true, pumpMaxHead: 0, pumpMaxFlow: 0, share: 0.5
                        ))
                    }
                    continue
                }
                let waterPorts = construct.resolvedPorts(of: part, catalog: catalog).filter { $0.kind == .water }
                guard !waterPorts.isEmpty else { continue }

                switch hyd {
                case .pipe(let length, let diameter, let roughness):
                    guard waterPorts.count >= 2 else { continue }
                    let u = nodeIndex(for: PortEndpoint(constructId: construct.id, partId: part.id, portId: waterPorts[0].portId))
                    let v = nodeIndex(for: PortEndpoint(constructId: construct.id, partId: part.id, portId: waterPorts[1].portId))
                    edges.append(CompiledPipeNetwork.Edge(
                        id: (construct.id << 16) ^ part.id,
                        u: u, v: v, kind: 0,
                        length: Double(length), diameter: Double(diameter),
                        roughness: Double(roughness), minorLossK: 0.05,
                        openFraction: 1.0, checkValve: false,
                        pumpEnabled: false, pumpMaxHead: 0, pumpMaxFlow: 0
                    ))

                case .valve(let diameter, let defaultCheck):
                    guard waterPorts.count >= 2 else { continue }
                    let u = nodeIndex(for: PortEndpoint(constructId: construct.id, partId: part.id, portId: waterPorts[0].portId))
                    let v = nodeIndex(for: PortEndpoint(constructId: construct.id, partId: part.id, portId: waterPorts[1].portId))
                    let open = Double(part.state?.openFraction ?? 1.0)
                    let check = part.state?.checkValve ?? defaultCheck
                    edges.append(CompiledPipeNetwork.Edge(
                        id: (construct.id << 16) ^ part.id,
                        u: u, v: v, kind: 1,
                        length: cs, diameter: Double(diameter),
                        roughness: 0.00015, minorLossK: 0.3,
                        openFraction: open, checkValve: check,
                        pumpEnabled: false, pumpMaxHead: 0, pumpMaxFlow: 0
                    ))

                case .pump(let defaultHead, let maxFlow, let diameter):
                    guard waterPorts.count >= 2 else { continue }
                    let u = nodeIndex(for: PortEndpoint(constructId: construct.id, partId: part.id, portId: waterPorts[0].portId))
                    let v = nodeIndex(for: PortEndpoint(constructId: construct.id, partId: part.id, portId: waterPorts[1].portId))
                    let enabled = part.state?.enabled ?? true
                    let head = Double(part.state?.headMeters ?? defaultHead)
                    edges.append(CompiledPipeNetwork.Edge(
                        id: (construct.id << 16) ^ part.id,
                        u: u, v: v, kind: 2,
                        length: cs * 3.0, diameter: Double(diameter),
                        roughness: 0.00015, minorLossK: 0.4,
                        openFraction: 1.0, checkValve: true,
                        pumpEnabled: enabled, pumpMaxHead: head, pumpMaxFlow: Double(maxFlow)
                    ))

                case .intake(_, let diameter):
                    // Create an Intake boundary node at the strainer end (`cell (0,0,0) -Z`) connected by a short pipe to port 0.
                    let portIdx = nodeIndex(for: PortEndpoint(constructId: construct.id, partId: part.id, portId: waterPorts[0].portId))
                    let intakeIdx = UInt32(nodes.count)
                    let strainerPos = construct.cellCenterInHost(part.cell)
                    nodes.append(CompiledPipeNetwork.Node(
                        id: (construct.id << 16) ^ part.id,
                        kind: 2, // Intake
                        pos: Vec3(Float(strainerPos.x), Float(strainerPos.y), Float(strainerPos.z)),
                        nozzleDir: Vec3(0, 0, -1),
                        tankArea: 1.0, tankBaseElev: 0, tankTopElev: 0,
                        capQuanta: 0, nozzleDiameter: Double(diameter)
                    ))
                    edges.append(CompiledPipeNetwork.Edge(
                        id: ((construct.id << 16) ^ part.id) | 0x8000_0000,
                        u: intakeIdx, v: portIdx, kind: 0,
                        length: cs * 2.0, diameter: Double(diameter),
                        roughness: 0.00015, minorLossK: 0.5,
                        openFraction: 1.0, checkValve: false,
                        pumpEnabled: false, pumpMaxHead: 0, pumpMaxFlow: 0
                    ))

                case .outlet(let nozzleDiameter):
                    // Create an Outlet boundary node at the nozzle tip (`cell (0,0,1) +Z`) connected by a short pipe from port 0.
                    let portIdx = nodeIndex(for: PortEndpoint(constructId: construct.id, partId: part.id, portId: waterPorts[0].portId))
                    let outletIdx = UInt32(nodes.count)
                    let tipCell = part.cell + part.rot.rotate(Cell3(0, 0, 1))
                    let tipDir = part.rot.rotate(.posZ).vector
                    let tipDirHost = construct.rotateToHost(SIMD3<Double>(Double(tipDir.x), Double(tipDir.y), Double(tipDir.z)))
                    let tipPos = construct.cellCenterInHost(tipCell) + tipDirHost * (cs * 0.5)
                    nodes.append(CompiledPipeNetwork.Node(
                        id: (construct.id << 16) ^ part.id,
                        kind: 3, // Outlet
                        pos: Vec3(Float(tipPos.x), Float(tipPos.y), Float(tipPos.z)),
                        nozzleDir: Vec3(Float(tipDirHost.x), Float(tipDirHost.y), Float(tipDirHost.z)).normalized,
                        tankArea: 1.0, tankBaseElev: 0, tankTopElev: 0,
                        capQuanta: 0, nozzleDiameter: Double(nozzleDiameter)
                    ))
                    edges.append(CompiledPipeNetwork.Edge(
                        id: ((construct.id << 16) ^ part.id) | 0x8000_0000,
                        u: portIdx, v: outletIdx, kind: 0,
                        length: cs * 2.0, diameter: Double(nozzleDiameter),
                        roughness: 0.00015, minorLossK: 0.4,
                        openFraction: 1.0, checkValve: false,
                        pumpEnabled: false, pumpMaxHead: 0, pumpMaxFlow: 0
                    ))

                case .tank(let capacityM3, let baseH, let topH):
                    let idx = nodeIndex(for: PortEndpoint(constructId: construct.id, partId: part.id, portId: waterPorts[0].portId))
                    let basePos = construct.cellCenterInHost(part.cell)
                    let elev: Double
                    if isPlanet && planetRadius > 0 {
                        elev = sqrt(basePos.x * basePos.x + basePos.y * basePos.y + basePos.z * basePos.z) - planetRadius
                    } else {
                        elev = basePos.y
                    }
                    let height = max(0.1, Double(topH - baseH))
                    nodes[Int(idx)].id = (construct.id << 16) ^ part.id
                    nodes[Int(idx)].kind = 1 // Tank
                    nodes[Int(idx)].pos = Vec3(Float(basePos.x), Float(basePos.y), Float(basePos.z))
                    nodes[Int(idx)].tankBaseElev = elev + Double(baseH)
                    nodes[Int(idx)].tankTopElev = elev + Double(topH)
                    nodes[Int(idx)].tankArea = Double(capacityM3) / height
                    nodes[Int(idx)].capQuanta = UInt64((Double(capacityM3) / kQuantum).rounded())

                case .turbine: break // above
                case .junction:
                    _ = nodeIndex(for: PortEndpoint(constructId: construct.id, partId: part.id, portId: waterPorts[0].portId))
                }
            }
        }

        return CompiledPipeNetwork(nodes: nodes, edges: edges)
    }
}

extension PartCatalog {
    /// Load optional external `.glb`/`.gltf` part definitions from `<directory>/Parts/catalog.json`.
    public mutating func loadProjectParts(in projectDirectory: URL) {
        let catalogURL = projectDirectory
            .appendingPathComponent("Parts", isDirectory: true)
            .appendingPathComponent("catalog.json")
        guard let data = try? Data(contentsOf: catalogURL) else { return }
        try? loadJSON(data)
    }
}
