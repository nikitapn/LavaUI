import Foundation
@_spi(Fuzzing) import WasmKit
import WasmParser

private let features: WasmFeatureSet = [.referenceTypes]

private extension FunctionType {
    init(signature: String) {
        let parts = signature.split(separator: ":", omittingEmptySubsequences: false)
        let values: (Substring) -> [ValueType] = { $0.map { $0 == "i" ? .i32 : .i64 } }
        self.init(parameters: values(parts[0]), results: values(parts[1]))
    }
}

private final class Limits: ResourceLimiter {
    let policy: Policy
    init(_ policy: Policy) { self.policy = policy }
    func limitMemoryGrowth(to desired: Int) throws -> Bool { desired <= policy.maxMemory }
    func limitTableGrowth(to desired: Int) throws -> Bool { desired <= policy.maxTable }
}

struct Compiled {
    let module: Module
    let compileNS: UInt64
}

final class Runtime {
    let policy: Policy
    private let engine: Engine
    private let watchdog: DispatchSourceTimer
    private let metered: Bool

    init(policy: Policy, metered: Bool) {
        self.policy = policy
        self.metered = metered
        engine = Engine(configuration: .init(
            compilationMode: .lazy, features: features, memoryBoundsChecking: .software,
            fuelMetering: metered, epochInterruption: true
        ))
        watchdog = DispatchSource.makeTimerSource(queue: DispatchQueue(label: "extension-watchdog"))
        let interval = DispatchTimeInterval.milliseconds(policy.epochMilliseconds)
        watchdog.schedule(deadline: .now() + interval, repeating: interval, leeway: .milliseconds(1))
        let ticker = engine.epochTicker
        watchdog.setEventHandler { ticker.increment() }
        watchdog.resume()
    }

    deinit { watchdog.cancel() }

    func compile(_ data: Data) throws -> Compiled {
        let begin = DispatchTime.now().uptimeNanoseconds
        let bytes = Array(data)
        do {
            try validateABI(bytes)
            return try Compiled(module: parseWasm(bytes: bytes, features: features),
                                compileNS: DispatchTime.now().uptimeNanoseconds - begin)
        } catch let failure as Failure { throw failure }
        catch { throw Failure("validation_error", String(describing: error)) }
    }

    private func validateABI(_ bytes: [UInt8]) throws {
        var parser = Parser(bytes: bytes, features: features)
        var types: [SubType] = []
        var functions: [UInt32] = []
        while let section = try parser.parseNext() {
            switch section {
            case .typeSection(let groups):
                types = groups.flatMap(\.types)
            case .importSection(let imports):
                for item in imports {
                    guard let signature = policy.imports[item.module]?[item.name] else {
                        throw Failure("denied", "Import \(item.module).\(item.name) is outside ABI v1")
                    }
                    guard case .function(let index) = item.descriptor, Int(index) < types.count,
                          case .function(let type) = types[Int(index)].body,
                          type == FunctionType(signature: signature) else {
                        throw Failure("validation_error", "Wrong signature for \(item.module).\(item.name)")
                    }
                    functions.append(index)
                }
            case .functionSection(let indices):
                functions.append(contentsOf: indices)
            case .memorySection(let memories):
                guard memories.count == 1, let memory = memories.first,
                      !memory.type.isMemory64, !memory.type.shared else {
                    throw Failure("validation_error", "One unshared wasm32 memory is required")
                }
                guard memory.type.min <= UInt64(policy.maxMemory / 65_536) else {
                    throw Failure("resource_limit", "Initial memory exceeds policy")
                }
            case .tableSection(let tables):
                guard tables.count <= 1,
                      tables.allSatisfy({ $0.type.limits.min <= UInt64(policy.maxTable) }) else {
                    throw Failure("resource_limit", "Table exceeds policy")
                }
            case .exportSection(let exports):
                var missing = Set(policy.exports.keys.filter { $0 != "_initialize" })
                missing.insert("memory")
                for item in exports {
                    missing.remove(item.name)
                    if item.name == "memory", case .memory(0) = item.descriptor { continue }
                    guard let signature = policy.exports[item.name], case .function(let index) = item.descriptor,
                          Int(index) < functions.count, Int(functions[Int(index)]) < types.count,
                          case .function(let type) = types[Int(functions[Int(index)])].body,
                          type == FunctionType(signature: signature) else {
                        throw Failure("validation_error", "Unexpected export or signature: \(item.name)")
                    }
                }
                guard missing.isEmpty else { throw Failure("validation_error", "Missing exports: \(missing.sorted())") }
                return
            default:
                break
            }
        }
        throw Failure("validation_error", "Missing export section")
    }

    func resetBudget(_ store: Store) {
        if metered { store.fuel = Fuel(remaining: policy.fuel) }
        store.setEpochDeadline(ticksBeyondCurrent: UInt64(policy.deadlineMilliseconds / policy.epochMilliseconds + 1))
    }

    func instantiate(_ compiled: Compiled, documentAllowed: Bool) throws -> Guest {
        let store = Store(engine: engine)
        store.resourceLimiter = Limits(policy)
        let callbacks = Callbacks(policy: policy, documentAllowed: documentAllowed)
        var imports = Imports()
        for item in compiled.module.imports {
            let module = item.module
            let name = item.name
            let type = FunctionType(signature: policy.imports[module]![name]!)
            let function = Function(store: store, type: type) { caller, args in
                let memory = caller.instance?.exports[memory: "memory"]
                switch module {
                case "host_v1":
                    return [.i32(try callbacks.call(name, memory, args))]
                case "host_test":
                    Thread.sleep(forTimeInterval: 60)
                    return []
                default:
                    return [.i32(try callbacks.wasi(name, memory, args))]
                }
            }
            imports.define(module: module, name: name, function)
        }
        resetBudget(store)
        do {
            let instance = try compiled.module.instantiate(store: store, imports: imports)
            let guest = Guest(store: store, instance: instance, callbacks: callbacks)
            if let initialize = instance.exports[function: "_initialize"] { _ = try initialize() }
            guard try guest.word("extension_init") == 0 else {
                throw Failure("guest_error", "extension_init returned nonzero")
            }
            return guest
        } catch let failure as Failure { throw failure }
        catch let trap as Trap { throw classify(trap) }
        catch { throw Failure("validation_error", String(describing: error)) }
    }
}

func classify(_ error: Error) -> Failure {
    if let failure = error as? Failure { return failure }
    let detail = String(describing: error)
    // WasmKit 0.5.0 exposes Trap.description, while its reason enum is package-private.
    if detail.hasPrefix("Trap: epoch deadline reached") { return Failure("timeout", detail) }
    if detail.hasPrefix("Trap: out of fuel") { return Failure("resource_limit", detail) }
    return Failure("trap", detail)
}

struct Guest {
    let store: Store
    let instance: Instance
    let callbacks: Callbacks

    func word(_ name: String, _ args: [Value] = []) throws -> UInt32 {
        guard case .i32(let result)? = try instance.exports[function: name]?(args).first else {
            throw Failure("trap", "Missing i32 result from \(name)")
        }
        return result
    }

    func invoke(_ payload: Data, document: Data) throws -> [String: Any] {
        callbacks.active = true
        callbacks.document = document
        defer { callbacks.clear() }
        let length = UInt32(payload.count)
        let ptr = try word("extension_alloc", [.i32(length)])
        guard ptr != 0, let memory = instance.exports[memory: "memory"],
              Callbacks.valid(memory, ptr, length) else {
            throw Failure("trap", "Guest allocator returned an invalid range")
        }
        try memory.withUnsafeMutableBufferPointer(offset: UInt(ptr), count: payload.count) {
            _ = payload.copyBytes(to: $0)
        }
        callbacks.allowResult = true
        let status = try word("extension_run", [.i32(ptr), .i32(length)])
        callbacks.allowResult = false
        _ = try instance.exports[function: "extension_free"]?([.i32(ptr), .i32(length)])
        if callbacks.denied { throw Failure("denied", "Document read was not granted") }
        if callbacks.invalid { throw Failure("guest_error", "Guest sent an invalid callback") }
        var response: [String: Any] = ["status": status == 0 ? "ok" : "guest_error",
                                       "guest_status": status, "logs": callbacks.logs]
        if status == 0 {
            guard let result = callbacks.result, jsonDepthWithin(result, limit: callbacks.policy.maxJSONDepth),
                  let json = try? JSONSerialization.jsonObject(with: result, options: [.fragmentsAllowed]) else {
                throw Failure("guest_error", "Guest did not emit valid JSON")
            }
            response["value"] = json
        }
        return response
    }
}
