import Foundation
import CoreFoundation
import Glibc

final class Host {
    private struct Entry {
        var compiled: Compiled
        var documentAllowed: Bool
        var guest: Guest?
        var failures: [ContinuousClock.Instant] = []
        var generation = 0
    }

    private let runtime: Runtime
    private let testControls: Bool
    private var entries: [String: Entry] = [:]
    private var cache: [(Data, Compiled)] = []
    private var generations = 0
    private var policy: Policy { runtime.policy }

    init(policy: Policy, metered: Bool, testControls: Bool) {
        self.testControls = testControls
        runtime = Runtime(policy: policy, metered: metered)
    }

    func handle(_ method: String, _ params: [String: Any]) throws -> [String: Any] {
        switch method {
        case "ping", "shutdown":
            return ["status": "ok"]
        case "list":
            let list = entries.keys.sorted().map { id -> [String: Any] in
                let entry = entries[id]!
                return ["extension": id, "generation": entry.generation, "ready": entry.guest != nil]
            }
            return ["status": "ok", "value": list]
        case "test_abort" where testControls:
            abort()
        case "load", "unload", "invoke":
            break
        default:
            throw Failure("validation_error", "Unknown method")
        }

        guard let id = params["extension"] as? String, id.utf8.count <= 128, !id.isEmpty,
              id.utf8.allSatisfy({ (48...57).contains($0) || (65...90).contains($0) ||
                  (97...122).contains($0) || [45, 46, 95].contains($0) }) else {
            throw Failure("validation_error", "Invalid extension ID")
        }
        if method == "load" { return try load(id, params) }
        guard var entry = entries[id] else { throw Failure("validation_error", "Extension not loaded") }
        if method == "unload" {
            entries.removeValue(forKey: id)
            return ["status": "ok"]
        }
        guard let request = params["request"] else { throw Failure("validation_error", "Missing request") }
        let payload = try JSONSerialization.data(withJSONObject: request, options: [.fragmentsAllowed, .withoutEscapingSlashes])
        let document = Data((params["document"] as? String ?? "").utf8)
        guard payload.count <= policy.maxPayload, document.count <= policy.maxPayload else {
            throw Failure("resource_limit", "Payload exceeds policy")
        }

        defer { entries[id] = entry }
        entry.failures.removeAll { $0.duration(to: .now) > .seconds(60) }
        guard entry.failures.count < 3 else {
            return ["status": "resource_limit", "diagnostic": "Extension restart cutoff", "generation": entry.generation]
        }
        do {
            if entry.guest == nil {
                entry.guest = try runtime.instantiate(entry.compiled, documentAllowed: entry.documentAllowed)
                generations += 1
                entry.generation = generations
            }
            guard let guest = entry.guest else { throw Failure("host_error", "Missing instance") }
            runtime.resetBudget(guest.store)
            var response = try guest.invoke(payload, document: document)
            response["generation"] = entry.generation
            return response
        } catch {
            let failure = classify(error)
            if ["trap", "timeout", "resource_limit"].contains(failure.status) {
                entry.guest = nil
                entry.failures.append(.now)
            }
            return ["status": failure.status, "diagnostic": String(failure.diagnostic.prefix(2048)),
                    "generation": entry.generation]
        }
    }

    private func load(_ id: String, _ params: [String: Any]) throws -> [String: Any] {
        guard entries[id] == nil else { throw Failure("validation_error", "Extension already loaded") }
        guard entries.count < policy.maxInstances else { throw Failure("resource_limit", "Instance limit reached") }
        guard let manifest = params["manifest"] as? [String: Any],
              manifest["id"] as? String == id,
              let abi = manifest["abi"] as? NSNumber, CFGetTypeID(abi) != CFBooleanGetTypeID(),
              manifest["abi"] as? Int == policy.abi,
              let module = manifest["entrypoint"] as? String, module.hasPrefix("/"),
              let permissions = manifest["permissions"] as? [String],
              permissions.allSatisfy({ $0 == "document.read" }) else {
            throw Failure("validation_error", "Invalid manifest")
        }
        let grants = params["grants"] as? [String] ?? []
        let attributes = try FileManager.default.attributesOfItem(atPath: module)
        guard attributes[.type] as? FileAttributeType == .typeRegular else {
            throw Failure("validation_error", "Expected a regular module file")
        }
        guard let size = attributes[.size] as? Int, size <= policy.maxModule else {
            throw Failure("resource_limit", "Module exceeds policy")
        }
        let file = try FileHandle(forReadingFrom: URL(fileURLWithPath: module))
        defer { try? file.close() }
        let bytes = try file.read(upToCount: policy.maxModule + 1) ?? Data()
        guard bytes.count <= policy.maxModule else { throw Failure("resource_limit", "Module exceeds policy") }
        let hit = cache.firstIndex { $0.0 == bytes }
        let compiled: Compiled
        if let hit {
            let cached = cache.remove(at: hit)
            cache.append(cached)
            compiled = cached.1
        } else {
            compiled = try runtime.compile(bytes)
            if cache.count == policy.maxCachedModules { cache.removeFirst() }
            cache.append((bytes, compiled))
        }
        let documentAllowed = permissions.contains("document.read") && grants.contains("document.read")
        let begin = DispatchTime.now().uptimeNanoseconds
        let guest = try runtime.instantiate(compiled, documentAllowed: documentAllowed)
        let instantiateNS = DispatchTime.now().uptimeNanoseconds - begin
        generations += 1
        entries[id] = Entry(compiled: compiled, documentAllowed: documentAllowed, guest: guest, generation: generations)
        return ["status": "ok", "generation": generations, "cache_hit": hit != nil,
                "compile_ns": hit == nil ? compiled.compileNS : 0, "instantiate_ns": instantiateNS]
    }
}
