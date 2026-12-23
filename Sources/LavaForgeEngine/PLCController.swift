import CLavaForgeSTVM
import Foundation
import LavaForgeCore

/// Manages in-game Programmable Logic Controllers (PLCs) executing `stvm` register bytecode.
///
/// Each controller owns an isolated freestanding C99 `stvm_vm_t` instance with a hard
/// per-scan instruction budget (`50_000` steps) and retained globals. Programs are compiled
/// out-of-process by the statically-linked `stc` helper binary (target-free LLVM `-O2`).
final class PLCManager {
    static let scanInterval: Double = 0.1      // 10 Hz deterministic scan rate
    static let stepLimit: UInt64 = 50_000      // per-scan instruction budget
    static let maxConsoleLines = 64

    static let defaultSampleProgram = """
    VAR_GLOBAL
        scans : INT := 0;
    END_VAR

    PROGRAM Main
    VAR
        made, used : REAL;
    END_VAR
        scans := scans + 1;
        made := POWER_MADE();
        used := POWER_USED();
        IF scans MOD 10 = 1 THEN
            PRINT_REAL(made);
        END_IF;
    END_PROGRAM
    """

    final class Instance {
        let id: String
        var name: String
        var source: String
        var running: Bool = false
        var powered: Bool = true
        var statusText: String = "STOPPED"
        var diagnostics: String = ""
        var console: [String] = []
        var scanCount: UInt64 = 0
        var lastSteps: UInt64 = 0
        var publishedReals: [Int32: Float] = [:]
        var publishedBools: [Int32: Bool] = [:]

        // Borrowed by `mod` / `vm` — kept alive and pinned for the lifetime of the loaded module.
        private var imageBuf: UnsafeMutableBufferPointer<UInt8>?
        private var stackBuf: UnsafeMutableBufferPointer<stvm_word_t>
        private var localsBuf: UnsafeMutableBufferPointer<stvm_word_t>
        private var framesBuf: UnsafeMutableBufferPointer<stvm_frame_t>
        private var globalsBuf: UnsafeMutableBufferPointer<stvm_word_t>
        var mod = stvm_module_t()
        var vm = stvm_vm_t()
        var hasLoadedModule = false

        init(id: String, name: String, source: String = PLCManager.defaultSampleProgram) {
            self.id = id
            self.name = name
            self.source = source
            self.stackBuf = .allocate(capacity: 256)
            self.localsBuf = .allocate(capacity: 1024)
            self.framesBuf = .allocate(capacity: 64)
            self.globalsBuf = .allocate(capacity: 512)
            self.stackBuf.initialize(repeating: stvm_word_t(u: 0))
            self.localsBuf.initialize(repeating: stvm_word_t(u: 0))
            self.framesBuf.initialize(repeating: stvm_frame_t())
            self.globalsBuf.initialize(repeating: stvm_word_t(u: 0))
        }

        deinit {
            imageBuf?.deallocate()
            stackBuf.deallocate()
            localsBuf.deallocate()
            framesBuf.deallocate()
            globalsBuf.deallocate()
        }

        func appendConsole(_ line: String) {
            console.append(line)
            if console.count > PLCManager.maxConsoleLines {
                console.removeFirst(console.count - PLCManager.maxConsoleLines)
            }
        }

        func loadBytecode(_ bytes: [UInt8]) -> stvm_status_t {
            imageBuf?.deallocate()
            let buf = UnsafeMutableBufferPointer<UInt8>.allocate(capacity: max(1, bytes.count))
            for i in bytes.indices { buf[i] = bytes[i] }
            imageBuf = buf

            var newMod = stvm_module_t()
            let loadSt = stvm_module_load(&newMod, buf.baseAddress, bytes.count)
            guard loadSt == STVM_OK else {
                hasLoadedModule = false
                return loadSt
            }

            var newVM = stvm_vm_t()
            let initSt = stvm_init(
                &newVM, &newMod,
                stackBuf.baseAddress, UInt16(stackBuf.count),
                localsBuf.baseAddress, UInt16(localsBuf.count),
                framesBuf.baseAddress, UInt16(framesBuf.count),
                globalsBuf.baseAddress, UInt16(globalsBuf.count)
            )
            guard initSt == STVM_OK else {
                hasLoadedModule = false
                return initSt
            }

            mod = newMod
            vm = newVM
            vm.mod = withUnsafePointer(to: &mod) { $0 }
            hasLoadedModule = true
            return STVM_OK
        }
    }

    struct CompileError: Error {
        let message: String
    }

    fileprivate struct SyscallContext {
        unowned let engine: Engine
        unowned let instance: Instance
    }

    private var instances: [String: Instance] = [:]
    private var scanAccum: Double = 0
    private var syncedPartIds: Set<String> = []

    init() {
        instances["laptop"] = Instance(id: "laptop", name: "Laptop PLC")
    }

    /// Locates the prebuilt statically-linked `stc` compiler binary.
    static func findCompilerPath() -> String? {
        let fm = FileManager.default
        if let env = ProcessInfo.processInfo.environment["LAVA_STC_PATH"], fm.isExecutableFile(atPath: env) {
            return env
        }
        let exeDir = URL(fileURLWithPath: CommandLine.arguments[0]).deletingLastPathComponent()
        let candidates: [URL] = [
            exeDir.appendingPathComponent("stc"),
            URL(fileURLWithPath: fm.currentDirectoryPath)
                .appendingPathComponent("third-party/llvm-opt-prebuilt/out/bin/stc"),
            exeDir.deletingLastPathComponent()
                .deletingLastPathComponent()
                .deletingLastPathComponent()
                .appendingPathComponent("third-party/llvm-opt-prebuilt/out/bin/stc"),
        ]
        for url in candidates where fm.isExecutableFile(atPath: url.path) {
            return url.path
        }
        return nil
    }

    /// Compiles IEC 61131-3 Structured Text into register-ISA `.stvm` bytecode via `stc -O2`.
    static func compile(source: String) -> Result<[UInt8], CompileError> {
        guard let stc = findCompilerPath() else {
            return .failure(CompileError(message: "stc compiler not found. Run ./scripts/prebuild-llvm-opt.sh first."))
        }
        let tag = UUID().uuidString
        let tmpDir = URL(fileURLWithPath: "/tmp", isDirectory: true)
        let srcURL = tmpDir.appendingPathComponent("lava-plc-\(tag).st")
        let outURL = tmpDir.appendingPathComponent("lava-plc-\(tag).stvm")
        defer {
            try? FileManager.default.removeItem(at: srcURL)
            try? FileManager.default.removeItem(at: outURL)
        }

        do {
            try source.write(to: srcURL, atomically: true, encoding: .utf8)
        } catch {
            return .failure(CompileError(message: "Failed to write temporary source file: \(error.localizedDescription)"))
        }

        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: stc)
        proc.arguments = ["-O2", srcURL.path, "-o", outURL.path]
        let errPipe = Pipe()
        let outPipe = Pipe()
        proc.standardError = errPipe
        proc.standardOutput = outPipe

        do {
            try proc.run()
            proc.waitUntilExit()
        } catch {
            return .failure(CompileError(message: "Failed to launch stc: \(error.localizedDescription)"))
        }

        let errData = errPipe.fileHandleForReading.readDataToEndOfFile()
        let errText = String(data: errData, encoding: .utf8)?
            .replacingOccurrences(of: srcURL.path, with: "program.st")
            .trimmingCharacters(in: .whitespacesAndNewlines) ?? ""

        guard proc.terminationStatus == 0 else {
            return .failure(CompileError(message: errText.isEmpty ? "stc exited with status \(proc.terminationStatus)" : errText))
        }

        do {
            let data = try Data(contentsOf: outURL)
            return .success([UInt8](data))
        } catch {
            return .failure(CompileError(message: "Failed to read compiled bytecode: \(error.localizedDescription)"))
        }
    }

    // MARK: - Scene Sync & Scan Loop

    /// Returns the visual LED state per placed `logic.plc` part:
    /// 0 = off (no power), 1 = amber (stopped), 2 = green (running), 3 = red (fault/error).
    func ledStates() -> [PartRef: UInt8] {
        var out: [PartRef: UInt8] = [:]
        for inst in instances.values {
            let parts = inst.id.split(separator: ":")
            guard parts.count == 2, let cid = UInt32(parts[0]), let pid = UInt32(parts[1]) else { continue }
            let ref = PartRef(construct: cid, part: pid)
            if !inst.powered {
                out[ref] = 0
            } else if inst.statusText.hasPrefix("FAULT") || inst.statusText.hasPrefix("COMPILE") || inst.statusText.hasPrefix("LOAD") {
                out[ref] = 3
            } else if inst.running {
                out[ref] = 2
            } else {
                out[ref] = 1
            }
        }
        return out
    }

    /// Ensures every placed `logic.plc` part has a matching `Instance` (and auto-starts saved ones).
    func syncControllers(engine: Engine) {
        var activeIds: Set<String> = ["laptop"]
        var ledChanged = false
        for construct in engine.scene.constructs {
            for part in construct.parts where part.partId == "logic.plc" {
                let cid = "\(construct.id):\(part.id)"
                activeIds.insert(cid)
                let ref = PartRef(construct: construct.id, part: part.id)
                let isPowered = (engine.power.level[ref] ?? 0) >= 0.5
                let label = part.state?.controllerName ?? "PLC #\(part.id)"
                if let existing = instances[cid] {
                    existing.name = label
                    if existing.powered != isPowered {
                        existing.powered = isPowered
                        if !isPowered {
                            existing.statusText = "NO POWER"
                        } else if existing.running {
                            existing.statusText = "RUNNING"
                        } else if existing.statusText == "NO POWER" {
                            existing.statusText = "STOPPED"
                        }
                        ledChanged = true
                    }
                } else {
                    let src = part.state?.program ?? Self.defaultSampleProgram
                    let inst = Instance(id: cid, name: label, source: src)
                    inst.powered = isPowered
                    if !isPowered { inst.statusText = "NO POWER" }
                    instances[cid] = inst
                    ledChanged = true
                    if part.state?.programRunning == true {
                        _ = deploy(engine: engine, controllerId: cid, source: src, persist: false)
                    }
                }
            }
        }
        for key in Array(instances.keys) where !activeIds.contains(key) {
            instances.removeValue(forKey: key)
            ledChanged = true
        }
        syncedPartIds = activeIds
        if ledChanged { engine.dirty = true }
    }

    /// Reads any signal published by a PLC or HMI (for HMI readouts/gauges).
    func readSignal(path: String) -> (value: Float, quality: UInt32)? {
        for inst in instances.values {
            let online = inst.running && inst.powered
            let q: UInt32 = online ? UInt32(STVM_Q_GOOD) : UInt32(STVM_Q_BAD_NO_COMMUNICATION)
            for (ch, val) in inst.publishedReals {
                if path == "ch\(ch)" || path == "\(inst.id).ch\(ch)" || path == "\(inst.name).ch\(ch)" {
                    return (val, q)
                }
            }
            for (ch, val) in inst.publishedBools {
                if path == "ch\(ch)" || path == "\(inst.id).ch\(ch)" || path == "\(inst.name).ch\(ch)" {
                    return (val ? 1.0 : 0.0, q)
                }
            }
        }
        return nil
    }

    /// Publishes a button command from an HMI touchscreen onto the Laptop PLC bus so
    /// any PLC program reading `REMOTE('chN')` receives it with `GOOD` quality.
    func publishFromHMI(channel: Int32, boolValue: Bool) {
        if let laptop = instances["laptop"] {
            laptop.publishedBools[channel] = boolValue
        }
    }

    func publishFromHMI(channel: Int32, realValue: Float) {
        if let laptop = instances["laptop"] {
            laptop.publishedReals[channel] = realValue
        }
    }

    /// Ticks all running & powered PLC controllers at 10 Hz.
    func advance(engine: Engine, delta: Double) {
        syncControllers(engine: engine)
        scanAccum += delta
        guard scanAccum >= Self.scanInterval else { return }
        scanAccum = min(scanAccum - Self.scanInterval, Self.scanInterval)

        for inst in instances.values where inst.running && inst.powered && inst.hasLoadedModule {
            runOneScan(engine: engine, instance: inst)
        }
    }

    private func publishRemoteTags(for inst: Instance) {
        guard let header = inst.mod.header else { return }
        let numTags = header.pointee.num_tags
        guard numTags > 0 else { return }

        // Build lookup map of all published signals across controllers.
        var signalMap: [String: (word: stvm_word_t, quality: UInt32)] = [:]
        for other in instances.values {
            let online = other.running && other.powered
            let q: UInt32 = online ? UInt32(STVM_Q_GOOD) : UInt32(STVM_Q_BAD_NO_COMMUNICATION)
            for (ch, val) in other.publishedReals {
                var w = stvm_word_t(u: 0); w.f = val
                signalMap["\(other.id).ch\(ch)"] = (w, q)
                signalMap["\(other.name).ch\(ch)"] = (w, q)
                if signalMap["ch\(ch)"] == nil || online {
                    signalMap["ch\(ch)"] = (w, q)
                }
            }
            for (ch, val) in other.publishedBools {
                var w = stvm_word_t(u: 0); w.i = val ? 1 : 0
                signalMap["\(other.id).ch\(ch)"] = (w, q)
                signalMap["\(other.name).ch\(ch)"] = (w, q)
                if signalMap["ch\(ch)"] == nil || online {
                    signalMap["ch\(ch)"] = (w, q)
                }
            }
        }

        for t in 0..<numTags {
            guard let cPath = stvm_tag_value_path(&inst.mod, t) else { continue }
            let path = String(cString: cPath)
            if let entry = signalMap[path] {
                _ = stvm_tag_write(&inst.vm, Int32(t), entry.word, entry.quality)
            }
        }
    }

    private func runOneScan(engine: Engine, instance inst: Instance) {
        publishRemoteTags(for: inst)

        var ctx = SyscallContext(engine: engine, instance: inst)
        inst.vm.mod = withUnsafePointer(to: &inst.mod) { $0 }
        inst.vm.steps = 0
        inst.vm.step_limit = Self.stepLimit

        let status: stvm_status_t = withUnsafeMutablePointer(to: &ctx) { ctxPtr in
            inst.vm.user = UnsafeMutableRawPointer(ctxPtr)
            inst.vm.syscall = plcSyscallTrampoline
            return stvm_run_entry(&inst.vm)
        }
        inst.vm.user = nil
        inst.lastSteps = inst.vm.steps

        if status == STVM_OK || status == STVM_HALTED {
            inst.scanCount &+= 1
            inst.statusText = "RUNNING"
        } else {
            let msg = stvm_status_str(status).map { String(cString: $0) } ?? "runtime error"
            inst.running = false
            inst.statusText = "FAULT: \(msg)"
            inst.appendConsole("[FAULT] \(msg) (steps=\(inst.vm.steps))")
        }
    }

    // MARK: - Actions (RPC & MCP)

    func handleAction(engine: Engine, action: String, controllerId: String, source: String) -> String {
        syncControllers(engine: engine)
        let cid = controllerId.isEmpty ? "laptop" : controllerId

        switch action {
        case "deploy":
            let result = deploy(engine: engine, controllerId: cid, source: source, persist: true)
            return encodeStatusJSON(engine: engine, ok: result.ok, error: result.error, activeId: cid)
        case "stop":
            stop(engine: engine, controllerId: cid)
            return encodeStatusJSON(engine: engine, ok: true, error: nil, activeId: cid)
        case "clear_console":
            instances[cid]?.console.removeAll()
            return encodeStatusJSON(engine: engine, ok: true, error: nil, activeId: cid)
        default: // "status"
            return encodeStatusJSON(engine: engine, ok: true, error: nil, activeId: cid)
        }
    }

    @discardableResult
    private func deploy(
        engine: Engine, controllerId: String, source: String, persist: Bool
    ) -> (ok: Bool, error: String?) {
        let inst: Instance
        if let existing = instances[controllerId] {
            inst = existing
        } else {
            inst = Instance(id: controllerId, name: controllerId, source: source)
            instances[controllerId] = inst
        }

        inst.source = source
        inst.diagnostics = ""

        switch Self.compile(source: source) {
        case .failure(let err):
            let diag = err.message
            inst.running = false
            inst.statusText = "COMPILE ERROR"
            inst.diagnostics = diag
            if persist { persistPartState(engine: engine, controllerId: controllerId, source: source, running: false) }
            return (false, diag)

        case .success(let bytecode):
            let st = inst.loadBytecode(bytecode)
            guard st == STVM_OK else {
                let msg = stvm_status_str(st).map { String(cString: $0) } ?? "load error"
                inst.running = false
                inst.statusText = "LOAD ERROR: \(msg)"
                inst.diagnostics = msg
                return (false, msg)
            }
            inst.running = true
            inst.statusText = inst.powered ? "RUNNING" : "NO POWER"
            inst.scanCount = 0
            inst.console.removeAll()
            inst.publishedReals.removeAll()
            inst.publishedBools.removeAll()
            if persist { persistPartState(engine: engine, controllerId: controllerId, source: source, running: true) }
            engine.dirty = true
            // Execute one immediate scan if powered so the player sees console output & actuator response right away.
            if inst.powered {
                runOneScan(engine: engine, instance: inst)
            }
            return (inst.running, inst.running ? nil : inst.statusText)
        }
    }

    private func stop(engine: Engine, controllerId: String) {
        guard let inst = instances[controllerId] else { return }
        inst.running = false
        inst.statusText = inst.powered ? "STOPPED" : "NO POWER"
        persistPartState(engine: engine, controllerId: controllerId, source: inst.source, running: false)
        engine.dirty = true
    }

    private func persistPartState(engine: Engine, controllerId: String, source: String, running: Bool) {
        let parts = controllerId.split(separator: ":")
        guard parts.count == 2, let cid = UInt32(parts[0]), let pid = UInt32(parts[1]) else { return }
        engine.authored.updateConstruct(cid) { c in
            guard let k = c.parts.firstIndex(where: { $0.id == pid }) else { return }
            var st = c.parts[k].state ?? PartState()
            st.program = source
            st.programRunning = running
            c.parts[k].state = st
        }
        engine.scene.constructs = engine.authored.constructs
    }

    // MARK: - JSON Snapshot for Laptop UI & MCP

    private func encodeStatusJSON(engine: Engine, ok: Bool, error: String?, activeId: String) -> String {
        var controllersJSON: [[String: Any]] = []
        let sorted = instances.values.sorted { a, b in
            if a.id == "laptop" { return true }
            if b.id == "laptop" { return false }
            return a.id < b.id
        }
        for inst in sorted {
            controllersJSON.append([
                "id": inst.id,
                "name": inst.name,
                "running": inst.running,
                "powered": inst.powered,
                "status": inst.statusText,
                "scanCount": Int(inst.scanCount),
                "lastSteps": Int(inst.lastSteps),
                "source": inst.source,
                "diagnostics": inst.diagnostics,
                "console": inst.console,
            ])
        }

        var devicesJSON: [[String: Any]] = []
        for construct in engine.scene.constructs {
            for part in construct.parts {
                guard let def = engine.buildCatalog[part.partId] else { continue }
                let ref = PartRef(construct: construct.id, part: part.id)
                if def.panel != nil {
                    let open = engine.gatesAt[construct.id]?[part.id] ?? part.state?.openFraction ?? 0
                    devicesJSON.append([
                        "kind": "gate",
                        "partId": Int(part.id),
                        "constructId": Int(construct.id),
                        "name": "\(def.displayName) #\(ref.label)",
                        "value": String(format: "%.0f%% open", open * 100),
                        "snippet": "SET_GATE(\(ref.deviceNumber), 0.5);",
                    ])
                } else if case .turbine = def.power?.role {
                    let t = engine.turbines[ref] ?? (0, 0)
                    let on = part.state?.enabled ?? true
                    devicesJSON.append([
                        "kind": "turbine",
                        "partId": Int(part.id),
                        "constructId": Int(construct.id),
                        "name": "\(def.displayName) #\(ref.label)",
                        "value": String(format: "%@ · %.2f m³/s · %.2f m", on ? "ON" : "OFF", t.flow, t.head),
                        "snippet": "head := TURBINE_HEAD(\(ref.deviceNumber));",
                    ])
                }
            }
        }

        var payload: [String: Any] = [
            "ok": ok,
            "activeId": activeId,
            "compilerReady": Self.findCompilerPath() != nil,
            "powerMadeWatts": Double(engine.power.madeWatts),
            "powerUsedWatts": Double(engine.power.usedWatts),
            "controllers": controllersJSON,
            "devices": devicesJSON,
        ]
        if let error { payload["error"] = error }

        guard let data = try? JSONSerialization.data(withJSONObject: payload, options: []),
              let str = String(data: data, encoding: .utf8)
        else { return #"{"ok":false,"error":"JSON encoding failed"}"# }
        return str
    }

    // MARK: - Hardware Syscall Handler

    fileprivate static func handleSyscall(
        ctx: inout SyscallContext,
        num: UInt8,
        stack: UnsafeMutablePointer<stvm_word_t>,
        sp: UnsafeMutablePointer<UInt16>
    ) -> Int32 {
        let engine = ctx.engine
        let inst = ctx.instance

        func pop() -> stvm_word_t? {
            guard sp.pointee >= 1 else { return nil }
            sp.pointee &-= 1
            return stack[Int(sp.pointee)]
        }
        func push(_ w: stvm_word_t) {
            stack[Int(sp.pointee)] = w
            sp.pointee &+= 1
        }

        let own = PartRef(label: inst.id)?.construct
        func gate(_ number: stvm_word_t) -> PartRef? {
            engine.scene.device(number.i, near: own) { engine.buildCatalog[$0.partId]?.panel != nil }
        }
        func turbine(_ number: stvm_word_t) -> PartRef? {
            engine.scene.device(number.i, near: own) {
                if case .turbine = engine.buildCatalog[$0.partId]?.power?.role { true } else { false }
            }
        }

        switch stvm_syscall_t(rawValue: UInt32(num)) {
        case STVM_SYS_PRINT_INT:
            guard let v = pop() else { return 1 }
            inst.appendConsole("\(v.i)")
            return 0

        case STVM_SYS_PRINT_REAL:
            guard let v = pop() else { return 1 }
            inst.appendConsole(String(format: "%.3f", v.f))
            return 0

        case STVM_SYS_PRINT_BOOL:
            guard let v = pop() else { return 1 }
            inst.appendConsole(v.i != 0 ? "TRUE" : "FALSE")
            return 0

        case STVM_SYS_TICKS_MS:
            var w = stvm_word_t(u: 0)
            w.i = Int32(truncatingIfNeeded: Int64(engine.time * 1000.0))
            push(w)
            return 0

        case STVM_SYS_POWER_MADE:
            var w = stvm_word_t(u: 0)
            w.f = engine.power.madeWatts
            push(w)
            return 0

        case STVM_SYS_POWER_USED:
            var w = stvm_word_t(u: 0)
            w.f = engine.power.usedWatts
            push(w)
            return 0

        case STVM_SYS_TURBINE_FLOW:
            guard let idWord = pop() else { return 1 }
            var w = stvm_word_t(u: 0)
            w.f = Float(turbine(idWord).flatMap { engine.turbines[$0]?.flow } ?? 0)
            push(w)
            return 0

        case STVM_SYS_TURBINE_HEAD:
            guard let idWord = pop() else { return 1 }
            var w = stvm_word_t(u: 0)
            w.f = Float(turbine(idWord).flatMap { engine.turbines[$0]?.head } ?? 0)
            push(w)
            return 0

        case STVM_SYS_GATE_OPEN:
            guard let idWord = pop() else { return 1 }
            var w = stvm_word_t(u: 0)
            w.f = gate(idWord).flatMap {
                engine.gatesAt[$0.construct]?[$0.part] ?? engine.scene.part($0)?.1.state?.openFraction
            } ?? 0
            push(w)
            return 0

        case STVM_SYS_SET_GATE:
            guard let openWord = pop(), let idWord = pop() else { return 1 }
            guard let ref = gate(idWord) else { return 0 }
            let clamped = min(max(openWord.f, 0), 1)
            if abs((engine.scene.part(ref)?.1.state?.openFraction ?? 0) - clamped) > 0.001 {
                engine.setGate(ref.construct, ref.part, clamped)
            }
            return 0

        case STVM_SYS_SET_TURBINE:
            guard let onWord = pop(), let idWord = pop() else { return 1 }
            guard let ref = turbine(idWord) else { return 0 }
            let wantOn = onWord.i != 0
            if (engine.scene.part(ref)?.1.state?.enabled ?? true) != wantOn {
                engine.authored.updateConstruct(ref.construct) { c in
                    guard let k = c.parts.firstIndex(where: { $0.id == ref.part }) else { return }
                    var st = c.parts[k].state ?? PartState()
                    st.enabled = wantOn
                    c.parts[k].state = st
                }
                engine.scene.constructs = engine.authored.constructs
                engine.powerWait = 0
                engine.dirty = true
            }
            return 0

        case STVM_SYS_PUBLISH_REAL:
            guard let valWord = pop(), let chWord = pop() else { return 1 }
            inst.publishedReals[chWord.i] = valWord.f
            return 0

        case STVM_SYS_PUBLISH_BOOL:
            guard let valWord = pop(), let chWord = pop() else { return 1 }
            inst.publishedBools[chWord.i] = (valWord.i != 0)
            return 0

        default:
            return 1
        }
    }
}

private func plcSyscallTrampoline(
    user: UnsafeMutableRawPointer?,
    num: UInt8,
    stack: UnsafeMutablePointer<stvm_word_t>?,
    sp: UnsafeMutablePointer<UInt16>?
) -> Int32 {
    guard let user, let stack, let sp else { return 1 }
    let ctx = user.assumingMemoryBound(to: PLCManager.SyscallContext.self)
    return PLCManager.handleSyscall(ctx: &ctx.pointee, num: num, stack: stack, sp: sp)
}
