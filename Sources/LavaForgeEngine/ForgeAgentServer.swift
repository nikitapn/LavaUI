import CLavaForgeRender
import Foundation
import Glibc
import LavaForgeAPI
import LavaForgeCore
import Synchronization

/// Newline-delimited JSON TCP server for the `lava-forge` MCP bridge
/// (`tools/lava_forge_mcp.py`). Runs a small accept thread and dispatches every
/// request onto `EngineLoop`, so all mutations happen safely on the engine's
/// own thread and update any attached `LavaForgeApp` editor live.
final class ForgeAgentServer: @unchecked Sendable {
    private let port: UInt16
    private weak var engine: Engine?
    private let loop: EngineLoop
    private var listenFd: Int32 = -1
    private var stopped = false

    init?(port: UInt16, engine: Engine, loop: EngineLoop) {
        self.port = port
        self.engine = engine
        self.loop = loop

        let fd = socket(AF_INET, Int32(SOCK_STREAM.rawValue) | Int32(SOCK_CLOEXEC.rawValue), 0)
        guard fd >= 0 else { return nil }
        var one: Int32 = 1
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, socklen_t(MemoryLayout<Int32>.size))

        var addr = sockaddr_in()
        addr.sin_family = sa_family_t(AF_INET)
        addr.sin_port = port.bigEndian
        addr.sin_addr.s_addr = UInt32(0x7F00_0001).bigEndian  // 127.0.0.1
        let bound = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                bind(fd, sa, socklen_t(MemoryLayout<sockaddr_in>.size))
            }
        }
        guard bound == 0, listen(fd, 8) == 0 else {
            close(fd)
            return nil
        }
        listenFd = fd

        Thread.detachNewThread { [weak self] in
            self?.acceptLoop()
        }
    }

    deinit {
        stopped = true
        if listenFd >= 0 { close(listenFd) }
    }

    private func acceptLoop() {
        while !stopped {
            let client = accept4(listenFd, nil, nil, Int32(SOCK_CLOEXEC.rawValue))
            if client < 0 {
                if errno == EINTR { continue }
                break
            }
            handleClient(client)
            close(client)
        }
    }

    private func handleClient(_ fd: Int32) {
        var data = Data()
        var buf = [UInt8](repeating: 0, count: 65536)
        while true {
            let n = read(fd, &buf, buf.count)
            if n <= 0 { break }
            data.append(buf, count: n)
            if data.contains(0x0A) { break }
        }
        guard let newline = data.firstIndex(of: 0x0A) else { return }
        let lineData = data.subdata(in: 0..<newline)
        let response = dispatch(lineData)
        var out = response
        out.append(0x0A)
        out.withUnsafeBytes { raw in
            guard let base = raw.baseAddress else { return }
            var sent = 0
            while sent < out.count {
                let n = write(fd, base.advanced(by: sent), out.count - sent)
                if n <= 0 { break }
                sent += n
            }
        }
    }

    private func dispatch(_ lineData: Data) -> Data {
        let sem = DispatchSemaphore(value: 0)
        let response = Mutex<Data?>(nil)
        // Keep the untyped JSON values on the engine thread. Only Data crosses.
        loop.post { [weak self] in
            defer { sem.signal() }
            guard let self, let engine else { return }
            let reply: [String: Any]
            if let params = (try? JSONSerialization.jsonObject(with: lineData)) as? [String: Any],
               let command = params["cmd"] as? String {
                reply = engine.handleAgentCommand(command, params: params)
            } else {
                reply = ["ok": false, "error": "invalid JSON or missing cmd"]
            }
            let encoded = encode(reply)
            response.withLock { $0 = encoded }
        }
        sem.wait()
        return response.withLock { $0 } ?? encode(["ok": false, "error": "engine deallocated"])
    }

    private func encode(_ dict: [String: Any]) -> Data {
        (try? JSONSerialization.data(withJSONObject: dict, options: []))
            ?? Data("{\"ok\":false,\"error\":\"json encode failed\"}".utf8)
    }
}

extension Engine {
    /// Entry point for `ForgeAgentServer` commands (always runs on `EngineLoop`).
    func handleAgentCommand(_ cmd: String, params: [String: Any]) -> [String: Any] {
        switch cmd {
        case "ping":
            let device = renderer.map { String(cString: lf_renderer_device_name($0)) } ?? "none"
            return ["ok": true, "device": device, "nodes": authored.nodes.count, "paused": paused]

        // Engine settings, as the editor's Engine and View menus have them.
        case "get_settings":
            return agentSettings()

        case "set_sky":
            let now = scene.sky.map(SkySettings.init) ?? SkySettings()
            func number(_ key: String, _ value: Float) -> Float { (params[key] as? NSNumber)?.floatValue ?? value }
            do {
                if ["enabled", "day_minutes", "tilt_degrees", "speed"].contains(where: { params[$0] != nil }) {
                    try setSky(enabled: params["enabled"] as? Bool ?? true, dayMinutes: number("day_minutes", now.dayMinutes),
                               tiltDegrees: number("tilt_degrees", now.tiltDegrees), speed: number("speed", now.speed))
                }
            } catch {
                return ["ok": false, "error": (error as? EngineFailure)?.message ?? "\(error)"]
            }
            if params["hour"] != nil { setSkyHour(number("hour", 12)) }
            return agentSettings()

        case "set_water_aging":
            guard let enabled = params["enabled"] as? Bool else {
                return ["ok": false, "error": "missing enabled"]
            }
            setWaterAging(enabled)
            return agentSettings()

        // Rebuilds the renderer (like the editor's Engine ▸ Ray Tracing); the
        // editor adopts the change as its saved setting. Takes a second or two.
        case "set_ray_tracing":
            guard let enabled = params["enabled"] as? Bool else {
                return ["ok": false, "error": "missing enabled"]
            }
            do {
                try setRayTracing(enabled)
            } catch let failure as EngineFailure {
                return ["ok": false, "error": failure.message]
            } catch {
                return ["ok": false, "error": "\(error)"]
            }
            return agentSettings()

        // Binds a node to a script (name, parameters), or unbinds it with an
        // empty name, as the editor's Script section does.
        case "set_script":
            guard let id = params["node"] as? Int else { return ["ok": false, "error": "missing node"] }
            do {
                try setScript(Int32(id), name: (params["name"] as? String) ?? "",
                              parameters: (params["parameters"] as? String) ?? "")
            } catch let failure as EngineFailure {
                return ["ok": false, "error": failure.message]
            } catch {
                return ["ok": false, "error": "\(error)"]
            }
            var out: [String: Any] = ["ok": true, "scripts": scripts.report.names]
            if let problem = scripts.problem(for: Int32(id)) { out["problem"] = problem }
            return out

        case "reset_scene":
            resetScene()
            return ["ok": true]

        case "list_part_catalog":
            let query = (params["query"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
            let parts: [[String: Any]] = buildCatalog.allParts
                .filter { query.isEmpty || $0.matchesSearch(query) }
                .map { def in
                    let dim = def.dimensionsMeters
                    var entry: [String: Any] = [
                        "id": def.id,
                        "displayName": def.displayName,
                        "category": def.category.rawValue,
                        "hierarchyPath": def.effectivePath,
                        "description": def.effectiveSummary,
                        "dimensionsMeters": [Double(dim.w), Double(dim.h), Double(dim.d)],
                        "stopsWater": def.stopsWater,
                        "allowsTerrainOverlap": def.allowsTerrainOverlap,
                        "ports": def.ports.map { p in
                            [
                                "id": Int(p.id),
                                "cell": [Int(p.cell.x), Int(p.cell.y), Int(p.cell.z)],
                                "dir": Self.dirLabel(p.dir),
                                "kind": p.kind.rawValue,
                                "diameter": Double(p.diameter),
                            ] as [String: Any]
                        },
                        "specs": def.specRows.map { ["label": $0.label, "value": $0.value] },
                    ]
                    if let f = def.footing { entry["footingCells"] = Int(f) }
                    if let p = def.power {
                        entry["terminalSides"] = p.terminals.count
                        entry["cableReachMeters"] = Double(p.reach)
                    }
                    if def.panel != nil { entry["hasGatePanel"] = true }
                    return entry
                }
            return ["ok": true, "count": parts.count, "parts": parts]

        case "list_constructs":
            let list: [[String: Any]] = authored.constructs.map { c in
                let conns = c.portConnections(catalog: buildCatalog)
                return [
                    "id": Int(c.id),
                    "name": c.name,
                    "hostNodeId": Int(c.hostNodeId),
                    "cellSize": Double(c.cellSize),
                    "parts": c.parts.count,
                    "connections": conns.count,
                    "openPorts": c.openPorts(catalog: buildCatalog).count,
                ]
            }
            return ["ok": true, "constructs": list]

        case "get_construct":
            let c: Construct
            if let cid = params["construct"] as? Int {
                guard let idx = authored.constructIndex(of: UInt32(cid)) else {
                    return ["ok": false, "error": "construct \(cid) not found"]
                }
                c = authored.constructs[idx]
            } else if let first = authored.constructs.first {
                c = first
            } else {
                return ["ok": false, "error": "no constructs in scene"]
            }
            let placed: [[String: Any]] = c.parts.map { p in
                var d: [String: Any] = [
                    "partInstanceId": Int(p.id),
                    "partId": p.partId,
                    "displayName": buildCatalog[p.partId]?.displayName ?? p.partId,
                    "cell": [Int(p.cell.x), Int(p.cell.y), Int(p.cell.z)],
                    "rot": Int(p.rot.rawValue),
                ]
                if let st = p.state {
                    var stateDict: [String: Any] = [:]
                    if let en = st.enabled { stateDict["enabled"] = en }
                    if let open = st.openFraction { stateDict["openFraction"] = Double(open) }
                    if let head = st.headMeters { stateDict["headMeters"] = Double(head) }
                    if !stateDict.isEmpty { d["state"] = stateDict }
                }
                return d
            }
            let openPorts: [[String: Any]] = c.openPorts(catalog: buildCatalog).map { wp in
                [
                    "partInstanceId": Int(wp.partInstanceId),
                    "portId": Int(wp.portId),
                    "cell": [Int(wp.cell.x), Int(wp.cell.y), Int(wp.cell.z)],
                    "neighborCell": [Int(wp.neighborCell.x), Int(wp.neighborCell.y), Int(wp.neighborCell.z)],
                    "dir": Self.dirLabel(wp.dir),
                    "kind": wp.kind.rawValue,
                    "diameter": Double(wp.diameter),
                ]
            }
            let cables = authored.cables
                .filter { $0.a.construct == c.id || $0.b.construct == c.id }
                .map { Self.cableDict($0) }
            return [
                "ok": true,
                "id": Int(c.id),
                "name": c.name,
                "hostNodeId": Int(c.hostNodeId),
                "cellSize": Double(c.cellSize),
                "parts": placed,
                "openPorts": openPorts,
                "cables": cables,
            ]

        case "list_cables":
            return ["ok": true, "cables": authored.cables.map { Self.cableDict($0) }]

        case "place_part":
            guard let partId = params["partId"] as? String, let def = buildCatalog[partId] else {
                return ["ok": false, "error": "unknown or missing partId"]
            }
            let cid: UInt32
            let createdConstruct: Bool
            if let existingId = params["construct"] as? Int, authored.constructIndex(of: UInt32(existingId)) != nil {
                cid = UInt32(existingId)
                createdConstruct = false
            } else if let first = authored.constructs.first {
                cid = first.id
                createdConstruct = false
            } else {
                cid = authored.addConstruct(name: "Construct 1", hostNodeId: Int32((params["hostNodeId"] as? Int) ?? -1))
                createdConstruct = true
            }
            let cellSize = authored.constructIndex(of: cid).map { authored.constructs[$0].cellSize } ?? kDefaultBuildCellSize
            let cx: Int32
            let cy: Int32
            let cz: Int32
            if let world = params["world"] as? [NSNumber], world.count == 3 {
                let cs = Double(cellSize)
                cx = Int32((world[0].doubleValue / cs).rounded())
                var yCell = Int32((world[1].doubleValue / cs).rounded())
                if (params["sinkFooting"] as? Bool) ?? true, let f = def.footing {
                    yCell &-= f
                }
                cy = yCell
                cz = Int32((world[2].doubleValue / cs).rounded())
            } else {
                cx = Int32((params["x"] as? Int) ?? 0)
                cy = Int32((params["y"] as? Int) ?? 0)
                cz = Int32((params["z"] as? Int) ?? 0)
            }
            let rot = Self.resolveOrientation(params)
            let partState: PartState? = {
                if let matInt = params["material"] as? Int, let m = BuildMaterial(rawValue: UInt8(max(0, min(255, matInt)))) {
                    return m == .concrete ? nil : PartState(material: m.rawValue)
                }
                if let matStr = (params["material"] as? String)?.lowercased().replacingOccurrences(of: "_", with: "").replacingOccurrences(of: " ", with: "") {
                    switch matStr {
                    case "concrete": return nil
                    case "redbrick", "brick": return PartState(material: BuildMaterial.redBrick.rawValue)
                    case "darkstone", "stone": return PartState(material: BuildMaterial.darkStone.rawValue)
                    case "steel", "metal": return PartState(material: BuildMaterial.steel.rawValue)
                    default: break
                    }
                }
                return nil
            }()
            let before = Authoring(scene: authored, selected: selected)
            var placedId: UInt32?
            authored.updateConstruct(cid) { c in
                placedId = c.place(partId: partId, at: Cell3(cx, cy, cz), rot: rot, state: partState, catalog: buildCatalog)?.id
            }
            guard let placedId else {
                if createdConstruct { authored.constructs.removeAll { $0.id == cid } }
                return ["ok": false, "error": "placement collision at (\(cx),\(cy),\(cz))"]
            }
            scene.constructs = authored.constructs
            history.record(
                before: before,
                after: Authoring(scene: authored, selected: selected),
                label: "Place Part",
                now: ProcessInfo.processInfo.systemUptime
            )
            dirty = true
            var placedOpenPorts: [[String: Any]] = []
            if let idx = authored.constructIndex(of: cid) {
                placedOpenPorts = authored.constructs[idx]
                    .openPorts(catalog: buildCatalog)
                    .filter { $0.partInstanceId == placedId }
                    .map { wp in
                        [
                            "portId": Int(wp.portId),
                            "cell": [Int(wp.cell.x), Int(wp.cell.y), Int(wp.cell.z)],
                            "neighborCell": [Int(wp.neighborCell.x), Int(wp.neighborCell.y), Int(wp.neighborCell.z)],
                            "dir": Self.dirLabel(wp.dir),
                            "kind": wp.kind.rawValue,
                        ]
                    }
            }
            return [
                "ok": true,
                "construct": Int(cid),
                "partInstanceId": Int(placedId),
                "cell": [Int(cx), Int(cy), Int(cz)],
                "rot": Int(rot.rawValue),
                "openPorts": placedOpenPorts,
            ]

        case "remove_part":
            guard let cid = params["construct"] as? Int, let pid = params["partInstanceId"] as? Int else {
                return ["ok": false, "error": "missing construct or partInstanceId"]
            }
            let before = Authoring(scene: authored, selected: selected)
            var removed = false
            authored.updateConstruct(UInt32(cid)) { c in
                removed = c.remove(partInstanceId: UInt32(pid)) != nil
            }
            guard removed else { return ["ok": false, "error": "part not found"] }
            authored.pruneCables()
            scene.constructs = authored.constructs
            scene.cables = authored.cables
            history.record(
                before: before,
                after: Authoring(scene: authored, selected: selected),
                label: "Place Part",
                now: ProcessInfo.processInfo.systemUptime
            )
            dirty = true
            return ["ok": true]

        case "set_gate":
            guard let cid = params["construct"] as? Int, let pid = params["partInstanceId"] as? Int,
                  let open = params["open"] as? NSNumber else {
                return ["ok": false, "error": "missing construct, partInstanceId or open (0...1)"]
            }
            let before = Authoring(scene: authored, selected: selected)
            guard setGate(UInt32(cid), UInt32(pid), open.floatValue) else { return ["ok": false, "error": "no such gate"] }
            history.record(
                before: before,
                after: Authoring(scene: authored, selected: selected),
                label: "Move Gate",
                now: ProcessInfo.processInfo.systemUptime
            )
            return ["ok": true]

        case "connect_cable":
            guard let ac = params["constructA"] as? Int, let ap = params["partA"] as? Int,
                  let bc = params["constructB"] as? Int, let bp = params["partB"] as? Int else {
                return ["ok": false, "error": "missing constructA, partA, constructB or partB"]
            }
            // sideA/sideB: 0 (the default) or 1, a transformer's high side.
            if let error = tieCable(
                TerminalRef(PartRef(construct: UInt32(ac), part: UInt32(ap)), side: params["sideA"] as? Int ?? 0),
                TerminalRef(PartRef(construct: UInt32(bc), part: UInt32(bp)), side: params["sideB"] as? Int ?? 0)
            ) {
                return ["ok": false, "error": error]
            }
            return ["ok": true, "cables": authored.cables.count]

        case "power_status":
            return [
                "ok": true, "madeWatts": Double(power.madeWatts), "usedWatts": Double(power.usedWatts),
                "turbines": turbines.map { ["construct": Int($0.construct), "part": Int($0.part), "flow": $1.flow, "head": $1.head] },
                "levels": power.level.map { ["construct": Int($0.construct), "part": Int($0.part), "level": Double($1)] },
            ]

        case "plc_action":
            let action = (params["action"] as? String) ?? "status"
            let controllerId = (params["controllerId"] as? String) ?? "laptop"
            let source = (params["source"] as? String) ?? ""
            let json = plcAction(action: action, controllerId: controllerId, source: source)
            if let data = json.data(using: .utf8),
               let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any]
            {
                return obj
            }
            return ["ok": false, "error": "Failed to parse PLC status JSON"]

        case "route_pipe":
            guard let cid = params["construct"] as? Int,
                  let idx = authored.constructIndex(of: UInt32(cid)),
                  let sx = params["startX"] as? Int, let sy = params["startY"] as? Int, let sz = params["startZ"] as? Int,
                  let gx = params["goalX"] as? Int, let gy = params["goalY"] as? Int, let gz = params["goalZ"] as? Int
            else {
                return ["ok": false, "error": "missing construct/start/goal coordinates"]
            }
            let sDir = Self.parseDir(params["startDir"]) ?? .posZ
            let gDir = Self.parseDir(params["goalDir"])
            let plan = PipeRouter.route(
                in: authored.constructs[idx],
                startCell: Cell3(Int32(sx), Int32(sy), Int32(sz)),
                startDir: sDir,
                goalCell: Cell3(Int32(gx), Int32(gy), Int32(gz)),
                goalExitDir: gDir,
                catalog: buildCatalog
            )
            guard plan.isValid else { return ["ok": false, "error": "no valid route found"] }
            let before = Authoring(scene: authored, selected: selected)
            var applied = false
            authored.updateConstruct(UInt32(cid)) { c in
                applied = c.applyRoute(plan, catalog: buildCatalog)
            }
            guard applied else { return ["ok": false, "error": "failed to apply route"] }
            scene.constructs = authored.constructs
            history.record(
                before: before,
                after: Authoring(scene: authored, selected: selected),
                label: "Route Pipe",
                now: ProcessInfo.processInfo.systemUptime
            )
            dirty = true
            return ["ok": true, "segments": plan.placements.count, "cells": plan.pathCells.count]

        case "undo", "redo":
            let label = cmd == "undo" ? history.undoLabel : history.redoLabel
            guard let label else { return ["ok": false, "error": "nothing to \(cmd)"] }
            if cmd == "undo" { undo() } else { redo() }
            return ["ok": true, "label": label]

        case "walk":
            // {active}, {keys: FlyKeys' mask}, {look: [dx, dy]}, {aim: the
            // pointer is held}, {button: 0 left, 1 right: a click}, {zoom: the
            // wheel, notches nearer}, all optional;
            // answers where the walker is.
            // {player: 2 and up}: somebody else, who is not at this screen:
            // {active, at: [x, y, z]} joins there and leaves, {do: lift, letgo,
            // throw, helm, land, fly, leave, use} asks for something to be done to
            // {node} or {construct, part}.
            if let id = (params["player"] as? Int).map(Int32.init(truncatingIfNeeded:)), id != Self.me { return otherPlayer(id, params) }
            if let active = params["active"] as? Bool {
                do { try setWalking(active) } catch { return ["ok": false, "error": "\(error)"] }
            }
            if let keys = params["keys"] as? Int { setFlyKeys(UInt16(truncatingIfNeeded: keys)) }
            if let look = params["look"] as? [Double], look.count == 2 { turnWalk(dx: Float(look[0]), dy: Float(look[1])) }
            if let aim = params["aim"] as? Bool { setWalkPointer(aim) }
            if let notches = params["zoom"] as? NSNumber { zoomWalk(notches.floatValue) }
            if let button = params["button"] as? Int {
                walkButton(UInt8(clamping: button), pressed: true)
                walkButton(UInt8(clamping: button), pressed: false)
            }
            guard let walk else { return ["ok": true, "walking": false, "tick": clock.tick] }
            return playerState(walk)

        case "frame_selected":
            guard scene[selected] != nil else { return ["ok": false, "error": "nothing selected"] }
            frameSelected()
            return ["ok": true]

        // Renders target 1 (screenshot target 1) from a camera node; -1 stops it.
        case "set_preview_camera":
            let id = Int32((params["node"] as? Int) ?? -1)
            do {
                try setPreviewCamera(id)
            } catch let failure as EngineFailure {
                return ["ok": false, "error": failure.message]
            } catch {
                return ["ok": false, "error": "\(error)"]
            }
            return ["ok": true, "preview_camera": previewCamera]

        case "get_scene":
            return ["ok": true, "scene": serializeSceneForAgent()]

        case "load_scene":
            guard let path = params["path"] as? String else {
                return ["ok": false, "error": "missing path"]
            }
            do {
                try loadScene(path)
                return ["ok": true, "nodes": authored.nodes.count]
            } catch {
                return ["ok": false, "error": "\(error)"]
            }

        case "save_scene":
            guard let path = params["path"] as? String else {
                return ["ok": false, "error": "missing path"]
            }
            do {
                try saveScene(path)
                return ["ok": true]
            } catch {
                return ["ok": false, "error": "\(error)"]
            }

        case "import_model":
            guard let path = params["path"] as? String else {
                return ["ok": false, "error": "missing path"]
            }
            do {
                let imp = try importModel(path)
                return ["ok": true, "root": imp.root, "meshes": imp.meshes, "skipped": imp.skipped]
            } catch {
                return ["ok": false, "error": "\(error)"]
            }

        case "set_environment":
            do {
                try setEnvironment((params["path"] as? String) ?? "")
            } catch let failure as EngineFailure {
                return ["ok": false, "error": failure.message]
            } catch {
                return ["ok": false, "error": "\(error)"]
            }
            return ["ok": true, "environment": environmentPath ?? ""]

        case "add_node":
            let rawKind = (params["kind"] as? Int) ?? 1
            guard (0...6).contains(rawKind) || rawKind == 8 || rawKind == 9 || rawKind == 10 else {
                return ["ok": false, "error": "kind \(rawKind) is not 0 group … 6 light, 8 crate, 9 moon, 10 ship"]
            }
            let kind = UInt8(rawKind)
            let parent = Int32((params["parent"] as? Int) ?? -1)
            if parent >= 0, authored[parent] == nil {
                return ["ok": false, "error": "unknown parent \(parent)"]
            }
            let name = params["name"] as? String
            let newId = edit("Add \(name ?? "Node")") {
                let id = addNode(kind: kind, parent: parent)
                if let name, id >= 0 { renameNode(id, name: name) }
                return id
            }
            return ["ok": true, "id": newId]

        // {node, density: kg/m3, 0 for fixed}, both optional: answers with what
        // is loose, where it is and whether it moves.
        case "set_gravity":
            let id = (params["node"] as? Int).map { Int32($0) } ?? skyHost?.id ?? -1
            guard scene[id]?.voxel?.isPlanet == true else { return ["ok": false, "error": "not a planet"] }
            if let g = params["gravity"] as? NSNumber { setVoxelGravity(nodeID: id, gravity: g.floatValue) }
            return ["ok": true, "node": Int(id), "gravity": Double(scene[id]?.voxel?.surfaceGravity ?? 0)]

        case "set_loose":
            if let id = params["node"] as? Int {
                setLoose(node: Int32(id), density: (params["density"] as? NSNumber)?.floatValue ?? LooseBody().density)
            }
            return ["ok": true, "loose": (solid?.loose ?? [:]).sorted { $0.key < $1.key }.map { id, t in
                ["node": Int(id), "middle": [t.middle.x, t.middle.y, t.middle.z], "awake": t.awake, "turn": [Double(t.turn.x), Double(t.turn.y), Double(t.turn.z), Double(t.turn.w)], "aboard": Int(t.aboard ?? -1), "mass": Double(t.mass),
                 "near": t.body != 0, "lost": t.lost, "depth": t.depth.isFinite ? Double(t.depth) : -1] as [String: Any]
            }]

        case "delete_node":
            guard let id = params["node"] as? Int else {
                return ["ok": false, "error": "missing node"]
            }
            guard authored[Int32(id)] != nil else { return ["ok": false, "error": "unknown node \(id)"] }
            deleteNode(Int32(id))
            return ["ok": true]

        case "rename_node":
            guard let id = params["node"] as? Int, let name = params["name"] as? String else {
                return ["ok": false, "error": "missing node or name"]
            }
            guard authored[Int32(id)] != nil else { return ["ok": false, "error": "unknown node \(id)"] }
            renameNode(Int32(id), name: name)
            return ["ok": true]

        case "select":
            let id = Int32((params["node"] as? Int) ?? -1)
            guard id < 0 || authored[id] != nil else { return ["ok": false, "error": "unknown node \(id)"] }
            select(id)
            return ["ok": true, "selected": selected]

        case "set_transform":
            guard let id = params["node"] as? Int,
                  let existing = authored[Int32(id)] else {
                return ["ok": false, "error": "unknown node"]
            }
            // What is loose is moved from where it lies.
            var t = existing.loose != nil ? scene[Int32(id)]?.transform ?? existing.transform : existing.transform
            if let p = floatArray(params["position"], count: 3) {
                t.position = Vec3(p[0], p[1], p[2])
            }
            if let r = floatArray(params["rotation_deg"], count: 3) {
                let d2r: Float = .pi / 180
                t.eulerAngles = Vec3(r[0] * d2r, r[1] * d2r, r[2] * d2r)
            } else if let q = floatArray(params["rotation_quat"], count: 4) {
                t.rotation = Quat(x: q[0], y: q[1], z: q[2], w: q[3]).normalized
            }
            if let s = floatArray(params["scale"], count: 3) {
                t.scale = Vec3(max(s[0], 0.001), max(s[1], 0.001), max(s[2], 0.001))
            }
            setTransform(node: Int32(id), t)
            return ["ok": true]

        case "set_material":
            guard let id = params["node"] as? Int,
                  let existing = authored[Int32(id)] else {
                return ["ok": false, "error": "unknown node"]
            }
            let c = floatArray(params["color"], count: 4)
                .map { Vec4($0[0], $0[1], $0[2], $0[3]) } ?? existing.color
            let em = (params["emissive"] as? NSNumber)?.floatValue ?? existing.emissive
            let met = (params["metallic"] as? NSNumber)?.floatValue ?? existing.metallic
            let rough = (params["roughness"] as? NSNumber)?.floatValue ?? existing.roughness
            setMaterial(Int32(id), color: c, emissive: em, metallic: met, roughness: rough)
            return ["ok": true]

        case "set_light":
            guard let id = params["node"] as? Int,
                  var cfg = authored[Int32(id)]?.light else {
                return ["ok": false, "error": "node has no light component"]
            }
            if let kindStr = params["kind"] as? String {
                switch kindStr {
                case "directional": cfg.kind = .directional
                case "spot": cfg.kind = .spot
                default: cfg.kind = .point
                }
            }
            if let c = floatArray(params["color"], count: 3) {
                cfg.color = Vec3(c[0], c[1], c[2])
            }
            if let v = (params["intensity"] as? NSNumber)?.floatValue { cfg.intensity = v }
            if let v = (params["range"] as? NSNumber)?.floatValue { cfg.range = v }
            if let v = (params["radius"] as? NSNumber)?.floatValue { cfg.radius = v }
            if let v = (params["inner_deg"] as? NSNumber)?.floatValue { cfg.innerAngleDegrees = v }
            if let v = (params["outer_deg"] as? NSNumber)?.floatValue { cfg.outerAngleDegrees = v }
            setLightConfig(node: Int32(id), cfg)
            return ["ok": true]

        case "set_orbit_camera":
            if let t = floatArray(params["target"], count: 3) {
                camera.target = Vec3(t[0], t[1], t[2])
            }
            camera.setAngles(
                yaw: (params["yaw"] as? NSNumber)?.floatValue,
                pitch: (params["pitch"] as? NSNumber)?.floatValue,
                roll: (params["roll"] as? NSNumber)?.floatValue
            )
            if let v = (params["distance"] as? NSNumber)?.floatValue { camera.distance = max(v, 0.2) }
            dirty = true
            return [
                "ok": true,
                "target": [camera.target.x, camera.target.y, camera.target.z],
                "yaw": camera.yaw, "pitch": camera.pitch, "roll": camera.roll, "distance": camera.distance,
            ]

        case "set_shading_mode":
            if let studio = params["studio"] as? Bool { setStudioLight(studio) }
            if let dbg = params["debug"] as? Int { setDebugView(UInt8(clamping: dbg)) }
            return ["ok": true, "studio": studioLight, "debug": Int(debugView)]

        case "set_paused":
            if let p = params["paused"] as? Bool { setPaused(p) }
            return ["ok": true, "paused": paused]

        case "screenshot":
            let target = UInt32((params["target"] as? Int) ?? 0)
            return captureAgentScreenshot(target: target)

        // Sculpting, as the toolbar drives it. Values left out keep the
        // brush's current ones. Shape 0 sphere, 1 box, 2 stamp; op 0 carve,
        // 1 add, 2 paint, 3 pour water (with LAVA_FORGE_VOLUME_FLOW=1),
        // 4 place a spring (with LAVA_FORGE_HYBRID_WATER=1) of `flow` m³/s,
        // which the selected spring takes too.
        case "set_sculpt_brush":
            let num = { (key: String) in (params[key] as? NSNumber)?.floatValue }
            setSculptBrush(
                active: (params["active"] as? Bool) ?? sculptActive,
                op: num("op").map { UInt8(clamping: Int($0)) } ?? sculptOp,
                shape: num("shape").map { UInt8(clamping: Int($0)) } ?? sculptShape,
                radius: num("radius") ?? sculptRadius,
                material: num("material").map { UInt8(clamping: Int($0)) } ?? sculptMaterial,
                yaw: num("yaw") ?? sculptYaw,
                pitch: num("pitch") ?? sculptPitch,
                roll: num("roll") ?? sculptRoll,
                placement: num("placement").map { UInt8(clamping: Int($0)) } ?? sculptPlacement,
                distance: num("distance") ?? sculptDistance,
                verticalOffset: num("verticalOffset") ?? sculptVerticalOffset
            )
            if let flow = num("flow") { setSpringFlow(flow) }
            return ["ok": true]

        case "remove_spring":
            guard let index = params["index"] as? Int else { return ["ok": false, "error": "missing index"] }
            removeSpring(index)
            return ["ok": true, "springs": scene[selected]?.voxel?.springs.count ?? 0]

        // Starts a bake and returns; poll sculpt_status for the result.
        case "load_sculpt_stamp":
            guard let path = params["path"] as? String else {
                return ["ok": false, "error": "missing path"]
            }
            loadSculptStamp(path: path, resolution: Int32((params["resolution"] as? Int) ?? 128))
            return ["ok": true, "generation": stampGeneration]

        case "sculpt_status":
            var out: [String: Any] = [
                "ok": true, "active": sculptActive, "shape": Int(sculptShape),
                "radius": sculptRadius, "yaw": sculptYaw, "pitch": sculptPitch, "roll": sculptRoll,
                "placement": Int(sculptPlacement), "distance": sculptDistance,
                "verticalOffset": sculptVerticalOffset, "generation": stampGeneration,
                "springFlow": springFlow, "selectedSpring": selectedSpring,
                "springs": (scene[selected]?.voxel?.springs ?? []).map { ["x": $0.x, "y": $0.y, "z": $0.z, "flow": $0.flow] },
            ]
            if let stamp = sculptStamp {
                out["stamp"] = ["triangles": stamp.triangles, "halfSize": stamp.halfSize,
                                "lo": [stamp.lo.x, stamp.lo.y, stamp.lo.z],
                                "hi": [stamp.hi.x, stamp.hi.y, stamp.hi.z]]
            }
            return out

        // Takes back the selected Voxel node's last stroke (undo is the scene's).
        case "sculpt_undo":
            guard cmsVolumes[selected] != nil else { return ["ok": false, "error": "no voxel node selected"] }
            sculptUndo(nodeID: selected)
            return ["ok": true]

        // One click of the brush at a viewport point (0...1 from the top
        // left) on the selected Voxel node. Reports where it landed, if it
        // hit the surface at all.
        case "sculpt_at":
            guard let x = (params["x"] as? NSNumber)?.floatValue,
                  let y = (params["y"] as? NSNumber)?.floatValue else {
                return ["ok": false, "error": "missing x or y"]
            }
            pointerDown(x: x, y: y)
            let landed = sculptDragging ? sculptHitLocal : nil
            pointerUp(x: x, y: y, moved: 0)
            guard let landed else { return ["ok": false, "error": "no voxel surface under the point"] }
            return ["ok": true, "local": [landed.x, landed.y, landed.z]]

        default:
            return ["ok": false, "error": "unknown command: \(cmd)"]
        }
    }

    private func floatArray(_ value: Any?, count: Int) -> [Float]? {
        guard let arr = value as? [Any], arr.count == count else { return nil }
        var out: [Float] = []
        out.reserveCapacity(count)
        for item in arr {
            guard let n = item as? NSNumber else { return nil }
            out.append(n.floatValue)
        }
        return out
    }

    private func agentSettings() -> [String: Any] {
        [
            "ok": true,
            "device": renderer.map { String(cString: lf_renderer_device_name($0)) } ?? "none",
            "ray_tracing": rayTracingEnabled,
            "water_aging": waterAging,
            "paused": paused,
            "studio_light": studioLight,
            "debug_view": Int(debugView),
            "preview_camera": previewCamera,
            "environment": environmentPath ?? "",
            "time": time,
            "sky": scene.sky.map { sky in
                ["day_minutes": sky.dayLength / 60, "tilt_degrees": sky.tilt * 180 / .pi, "speed": sky.speed,
                 "hour": skyHour ?? -1, "time": skyTime, "bodies": skyBodies] as [String: Any]
            } ?? [:],
            "scripts": scripts.report.names,
            "script_problems": scripts.report.problems,
            // Each script's @Param fields, as the editor draws them.
            "script_fields": Dictionary(uniqueKeysWithValues: zip(
                scripts.report.names,
                scripts.report.fields.map { (try? JSONSerialization.jsonObject(with: Data($0.utf8))) ?? [] }
            )),
            "undo": history.undoLabel ?? "",
            "redo": history.redoLabel ?? "",
        ]
    }

    private func serializeSceneForAgent() -> [String: Any] {
        let nodes: [[String: Any]] = authored.nodes.map { n in
            let euler = n.transform.eulerAngles
            let r2d: Float = 180 / .pi
            var d: [String: Any] = [
                "id": n.id,
                "parent": n.parent,
                "name": n.name,
                "shape": "\(n.shape)",
                "position": [n.transform.position.x, n.transform.position.y, n.transform.position.z],
                "rotation_deg": [euler.x * r2d, euler.y * r2d, euler.z * r2d],
                "scale": [n.transform.scale.x, n.transform.scale.y, n.transform.scale.z],
                "color": [n.color.x, n.color.y, n.color.z, n.color.w],
                "metallic": n.metallic,
                "roughness": n.roughness,
                "emissive": n.emissive,
            ]
            if let l = n.light {
                d["light"] = [
                    "kind": "\(l.kind)",
                    "color": [l.color.x, l.color.y, l.color.z],
                    "intensity": l.intensity,
                    "range": l.range,
                    "radius": l.radius,
                ]
            }
            if let c = n.camera {
                d["camera"] = ["fov": c.fovDegrees, "width": c.width, "height": c.height]
            }
            if let s = n.script {
                d["script"] = ["name": s.name, "parameters": s.parameters]
            }
            // Authored above; where scripts have it now, while playing.
            if let live = scene[n.id], live.transform != n.transform {
                let p = live.transform.position
                d["live_position"] = [p.x, p.y, p.z]
            }
            return d
        }
        return [
            "selected": selected,
            "paused": paused,
            "ray_tracing": rayTracingEnabled,
            "water_aging": waterAging,
            "time": time,
            "studio_light": studioLight,
            "debug_view": Int(debugView),
            "environment": environmentPath ?? "",
            "camera": [
                "target": [camera.target.x, camera.target.y, camera.target.z],
                "yaw": camera.yaw, "pitch": camera.pitch, "roll": camera.roll, "distance": camera.distance,
            ],
            "nodes": nodes,
        ]
    }

    private func otherPlayer(_ id: Int32, _ params: [String: Any]) -> [String: Any] {
        guard id > 0 else { return ["ok": false, "error": "players are numbered from 1"] }
        func whole(_ key: String) -> Int32 { (params[key] as? Int).map(Int32.init(truncatingIfNeeded:)) ?? -1 }
        if params["active"] as? Bool == false { leave(id) }
        if params["active"] as? Bool == true, player(id) == nil {
            guard let at = params["at"] as? [NSNumber], at.count == 3 else { return ["ok": false, "error": "missing at"] }
            let p = SIMD3(at[0].doubleValue, at[1].doubleValue, at[2].doubleValue)
            do { try join(id, at: p, looking: Vec3(0, 0, 1)) } catch { return ["ok": false, "error": "\(error)"] }
        }
        guard let walk = player(id) else { return ["ok": true, "walking": false, "tick": clock.tick] }
        if let keys = params["keys"] as? Int { walk.press(FlyKeys(rawValue: UInt16(truncatingIfNeeded: keys))) }
        if let look = params["look"] as? [NSNumber], look.count == 2 {
            if walk.helm != nil { steer(walk, dx: look[0].floatValue, dy: look[1].floatValue) } else { turn(walk, look[0].floatValue * 0.003, look[1].floatValue * 0.003) }
        }
        let part = PartRef(construct: UInt32(bitPattern: whole("construct")), part: UInt32(bitPattern: whole("part")))
        switch params["do"] as? String {
        case nil: break
        case "lift": ask(.lift(whole("node")), by: walk)
        case "letgo": ask(.letGo(throwing: false), by: walk)
        case "throw": ask(.letGo(throwing: true), by: walk)
        case "helm": ask(.takeHelm(whole("node")), by: walk)
        case "land": ask(.land(true), by: walk)
        case "fly": ask(.land(false), by: walk)
        case "leave": ask(.leaveHelm, by: walk)
        case "use": ask(.use(part), by: walk)
        default: return ["ok": false, "error": "unknown do"]
        }
        return playerState(walk)
    }

    private func playerState(_ walk: Walk) -> [String: Any] {
        let p = walk.position, v = walk.velocity
        return ["ok": true, "walking": true, "tick": clock.tick, "position": [p.x, p.y, p.z], "speed": Double(v.length),
                "up": [Double(walk.up.x), Double(walk.up.y), Double(walk.up.z)],
                "heading": [Double(walk.heading.x), Double(walk.heading.y), Double(walk.heading.z)],
                "on_ground": walk.walker.on_ground != 0, "swimming": walk.swimming, "depth": Double(walk.depth),
                "flow": [Double(walk.flow.x), Double(walk.flow.y), Double(walk.flow.z)], "camera_distance": Double(walkView.room), "player": Int(walk.id), "riding": Int(walk.ride?.ship ?? -1),
                "blocks": walk.solid.blocks.count, "pieces": walk.solid.pieces.count, "nodes": walk.solid.nodes.count,
                "aim": Int(walkView.aimed?.rawValue ?? 0), "carrying": Int(walk.hold?.node ?? -1), "standing_on_loose": walk.walker.standing != 0,
                "ship": walk.helm.flatMap { id in ships[id].map { s -> [String: Any] in
                    ["node": Int(id), "engines": s.engines, "landing": s.landing, "height": s.height, "world": Int(s.world ?? -1),
                     "velocity": [Double(s.velocity.x), Double(s.velocity.y), Double(s.velocity.z)], "cargo": s.cargo.map { Int($0.node) }] } } ?? [:]]
    }

    private func captureAgentScreenshot(target: UInt32) -> [String: Any] {
        guard let renderer else {
            return ["ok": false, "error": "renderer not initialized"]
        }
        guard target <= 1 else { return ["ok": false, "error": "target is 0 (viewport) or 1 (camera preview)"] }
        if target == 1, previewCamera < 0 || previewWidth == 0 {
            return ["ok": false, "error": "no camera preview: set_preview_camera to a camera node first"]
        }
        if target == 0, width == 0 {
            return ["ok": false, "error": "the viewport has no size yet"]
        }
        // Force a fresh frame draw so recent edits are reflected immediately.
        dirty = true
        tick(delta: 0)
        let slot: UInt32 = target == 1 ? previewLastDrawn : lastDrawn
        var bytes: Int = 0
        var w: UInt32 = 0
        var h: UInt32 = 0
        var error = [CChar](repeating: 0, count: 256)
        guard let ptr = lf_renderer_readback_png(
            renderer, target, slot, &bytes, &w, &h, &error, error.count
        ) else {
            return ["ok": false, "error": cText(error)]
        }
        defer { lf_free(ptr) }
        let pngData = Data(bytes: ptr, count: bytes)
        return [
            "ok": true,
            "width": Int(w),
            "height": Int(h),
            "png_base64": pngData.base64EncodedString(),
        ]
    }

    private static func dirLabel(_ dir: CardinalDir) -> String {
        switch dir {
        case .posX: "+x"
        case .negX: "-x"
        case .posY: "+y"
        case .negY: "-y"
        case .posZ: "+z"
        case .negZ: "-z"
        }
    }

    private static func parseDir(_ raw: Any?) -> CardinalDir? {
        if let n = raw as? Int {
            return CardinalDir(rawValue: UInt8(((n % 6) + 6) % 6))
        }
        if let s = raw as? String {
            switch s.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() {
            case "+x", "posx", "x", "east": return .posX
            case "-x", "negx", "west": return .negX
            case "+y", "posy", "y", "up": return .posY
            case "-y", "negy", "down": return .negY
            case "+z", "posz", "z", "south": return .posZ
            case "-z", "negz", "north": return .negZ
            default:
                if let n = Int(s) {
                    return CardinalDir(rawValue: UInt8(((n % 6) + 6) % 6))
                }
            }
        }
        return nil
    }

    private static func resolveOrientation(_ params: [String: Any]) -> Orientation24 {
        if let rotRaw = params["rot"] as? Int {
            return Orientation24(rawValue: UInt8(((rotRaw % 24) + 24) % 24)) ?? .identity
        }
        var rot = Orientation24.identity
        if let yaw = (params["yaw_deg"] as? NSNumber)?.doubleValue {
            let steps = ((Int((yaw / 90.0).rounded()) % 4) + 4) % 4
            for _ in 0..<steps { rot = rot.rotatedYaw90() }
        }
        if let pitch = (params["pitch_deg"] as? NSNumber)?.doubleValue {
            let steps = ((Int((pitch / 90.0).rounded()) % 4) + 4) % 4
            for _ in 0..<steps { rot = rot.rotatedPitch90() }
        }
        return rot
    }

    private static func cableDict(_ cable: PowerCable) -> [String: Any] {
        [
            "constructA": Int(cable.from.part.construct),
            "partA": Int(cable.from.part.part),
            "sideA": cable.from.side,
            "constructB": Int(cable.to.part.construct),
            "partB": Int(cable.to.part.part),
            "sideB": cable.to.side,
        ]
    }
}
