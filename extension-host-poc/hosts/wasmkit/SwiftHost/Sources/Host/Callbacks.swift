import Foundation
import Glibc
import WasmKit

final class Callbacks {
    let policy: Policy
    let documentAllowed: Bool
    var active = false
    var allowResult = false
    var denied = false
    var invalid = false
    var document = Data()
    var result: Data?
    var logs: [String] = []

    init(policy: Policy, documentAllowed: Bool) {
        self.policy = policy
        self.documentAllowed = documentAllowed
    }

    func clear() {
        active = false
        allowResult = false
        denied = false
        invalid = false
        document = Data()
        result = nil
        logs.removeAll(keepingCapacity: true)
    }

    static func valid(_ memory: Memory, _ ptr: UInt32, _ length: UInt32) -> Bool {
        UInt64(ptr) + UInt64(length) <= UInt64(memory.byteCount)
    }

    func call(_ name: String, _ memory: Memory?, _ args: [Value]) throws -> UInt32 {
        let rejected: UInt32 = name == "read_document" ? .max : 1
        guard active, let memory, case .i32(let ptr) = args[0], case .i32(let size) = args[1] else {
            return rejected
        }
        if name == "read_document", !documentAllowed {
            denied = true
            return rejected
        }
        let limit = name == "log" ? policy.maxLogBytes : policy.maxPayload
        guard size <= limit, Self.valid(memory, ptr, size) else {
            invalid = true
            return rejected
        }
        switch name {
        case "log":
            guard logs.count < policy.maxLogs else { return rejected }
            guard let line = try memory.withUnsafeBufferPointer(offset: UInt(ptr), count: Int(size), {
                String(bytes: $0, encoding: .utf8)
            }) else { invalid = true; return rejected }
            logs.append(line)
        case "emit_result":
            guard allowResult, result == nil else { invalid = true; return rejected }
            result = try memory.withUnsafeBufferPointer(offset: UInt(ptr), count: Int(size)) { Data($0) }
        case "read_document":
            guard size >= document.count else { return rejected }
            try memory.withUnsafeMutableBufferPointer(offset: UInt(ptr), count: document.count) {
                _ = document.copyBytes(to: $0)
            }
            return UInt32(document.count)
        default:
            return rejected
        }
        return 0
    }

    func wasi(_ name: String, _ memory: Memory?, _ args: [Value]) throws -> UInt32 {
        let fault: UInt32 = 21
        let invalid: UInt32 = 28
        let notCapable: UInt32 = 76
        func word(_ index: Int) -> UInt32 {
            if case .i32(let value) = args[index] { return value }
            return 0
        }
        func write<T: FixedWidthInteger>(_ value: T, at ptr: UInt32) throws -> Bool {
            let length = MemoryLayout<T>.size
            guard let memory, Self.valid(memory, ptr, UInt32(length)) else { return false }
            try memory.withUnsafeMutableBufferPointer(offset: UInt(ptr), count: length) { buffer in
                var little = value.littleEndian
                withUnsafeBytes(of: &little) { buffer.copyMemory(from: $0) }
            }
            return true
        }
        switch name {
        case "proc_exit":
            throw Failure("trap", "Guest exited with status \(word(0))")
        case "args_get", "environ_get":
            return 0
        case "args_sizes_get", "environ_sizes_get":
            return try write(UInt32(0), at: word(0)) && write(UInt32(0), at: word(1)) ? 0 : fault
        case "clock_res_get", "clock_time_get":
            guard word(0) < 2 else { return invalid }
            let clock = word(0) == 0 ? CLOCK_REALTIME : CLOCK_MONOTONIC
            var time = timespec()
            let rc = name == "clock_res_get" ? clock_getres(clock, &time) : clock_gettime(clock, &time)
            guard rc == 0 else { return invalid }
            let nanos = UInt64(time.tv_sec) * 1_000_000_000 + UInt64(time.tv_nsec)
            return try write(nanos, at: word(name == "clock_res_get" ? 1 : 2)) ? 0 : fault
        case "random_get":
            let size = word(1)
            let ptr = word(0)
            guard size <= policy.maxPayload, let memory, Self.valid(memory, ptr, size) else { return fault }
            return try memory.withUnsafeMutableBufferPointer(offset: UInt(ptr), count: Int(size)) { buffer in
                guard let start = buffer.baseAddress else { return 0 }
                for offset in stride(from: 0, to: buffer.count, by: 256) {
                    if getentropy(start + offset, min(256, buffer.count - offset)) != 0 { return 29 }
                }
                return 0
            }
        default:
            return notCapable
        }
    }
}
