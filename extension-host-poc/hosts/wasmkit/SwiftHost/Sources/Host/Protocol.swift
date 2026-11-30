import Foundation

struct Policy: Decodable {
    let abi, maxPayload, maxFrame, maxModule, maxMemory, maxTable, maxInstances, maxCachedModules: Int
    let maxJSONDepth: Int
    let maxLogs, maxLogBytes, epochMilliseconds, deadlineMilliseconds: Int
    let fuel: UInt64
    let exports: [String: String]
    var imports: [String: [String: String]]
}

struct Failure: Error {
    let status: String
    let diagnostic: String
    init(_ status: String, _ diagnostic: String) {
        self.status = status
        self.diagnostic = diagnostic
    }
}

func serve() throws {
    let args = CommandLine.arguments
    guard args.count >= 2 else { throw Failure("host_error", "Expected an ABI policy path") }
    var policy = try JSONDecoder().decode(Policy.self, from: Data(contentsOf: URL(fileURLWithPath: args[1])))
    let testControls = args.contains("--test-controls")
    if testControls { policy.imports["host_test"] = ["block": ":"] }
    let host = Host(policy: policy, metered: !args.contains("--unmetered"), testControls: testControls)
    let input = FileHandle.standardInput
    let output = FileHandle.standardOutput
    while let header = try read(input, count: 4) {
        let length = header.reduce(0) { ($0 << 8) | Int($1) }
        guard length > 0, length <= policy.maxFrame, let data = try read(input, count: length) else {
            throw Failure("validation_error", "Invalid frame")
        }
        let begin = DispatchTime.now().uptimeNanoseconds
        var id: Any = NSNull()
        var shutdown = false
        var result: [String: Any]
        do {
            guard jsonDepthWithin(data, limit: policy.maxJSONDepth),
                  let request = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any],
                  request["jsonrpc"] as? String == "2.0",
                  let requestID = request["id"] as? String,
                  let method = request["method"] as? String,
                  let params = request["params"] as? [String: Any] else {
                throw Failure("validation_error", "Invalid JSON-RPC request")
            }
            id = requestID
            shutdown = method == "shutdown"
            result = try host.handle(method, params)
        } catch let failure as Failure {
            result = ["status": failure.status, "diagnostic": String(failure.diagnostic.prefix(2048))]
        } catch {
            result = ["status": "host_error", "diagnostic": String(String(describing: error).prefix(2048))]
        }
        result["elapsed_ns"] = DispatchTime.now().uptimeNanoseconds - begin
        let response = try JSONSerialization.data(withJSONObject: ["jsonrpc": "2.0", "id": id, "result": result])
        var lengthBE = UInt32(response.count).bigEndian
        try output.write(contentsOf: Data(bytes: &lengthBE, count: 4))
        try output.write(contentsOf: response)
        if shutdown { return }
    }
}

private func read(_ file: FileHandle, count: Int) throws -> Data? {
    var data = Data()
    while data.count < count {
        guard let chunk = try file.read(upToCount: count - data.count), !chunk.isEmpty else {
            if data.isEmpty { return nil }
            throw Failure("validation_error", "Truncated frame")
        }
        data.append(chunk)
    }
    return data
}

// Scan before handing guest-controlled bytes to a recursive JSON decoder.
func jsonDepthWithin(_ data: Data, limit: Int) -> Bool {
    var depth = 0
    var quoted = false
    var escaped = false
    for byte in data {
        // JSON cannot contain raw NUL. Reject UTF-16/32 autodetection as well.
        if byte == 0 { return false }
        if quoted {
            if escaped { escaped = false }
            else if byte == 92 { escaped = true }
            else if byte == 34 { quoted = false }
            continue
        }
        switch byte {
        case 34: quoted = true
        case 91, 123:
            depth += 1
            if depth > limit { return false }
        case 93, 125:
            depth -= 1
            if depth < 0 { return false }
        default: break
        }
    }
    return depth == 0 && !quoted
}
