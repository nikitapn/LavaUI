import BinaryCoding
import Foundation
import XCTest

/// Not a test of correctness: sizes and speed against Foundation's JSON, printed.
final class MeasureBinaryCoding: XCTestCase {
    struct Row: Codable, Equatable {
        var name: String
        var status: String
        var seconds: Double
        var line: Int
        var tags: [String]
    }

    func testMeasure() throws {
        let rows = (0..<10_000).map {
            Row(name: "test\($0)", status: $0 % 7 == 0 ? "failed" : "passed", seconds: Double($0) / 997,
                line: $0 * 3, tags: $0 % 2 == 0 ? ["fast"] : [])
        }
        func time(_ body: () throws -> Void) rethrows -> Double {
            let start = DispatchTime.now().uptimeNanoseconds
            for _ in 0..<5 { try body() }
            return Double(DispatchTime.now().uptimeNanoseconds - start) / 5e6
        }
        let binary = try BinaryEncoder().encode(rows)
        let json = try JSONEncoder().encode(rows)
        let plist: Data = try { let e = PropertyListEncoder(); e.outputFormat = .binary; return try e.encode(rows) }()
        let encodeBinary = try time { _ = try BinaryEncoder().encode(rows) }
        let decodeBinary = try time { _ = try BinaryDecoder().decode([Row].self, from: binary) }
        let encodeJSON = try time { _ = try JSONEncoder().encode(rows) }
        let decodeJSON = try time { _ = try JSONDecoder().decode([Row].self, from: json) }
        print(String(format: "10,000 rows: binary %d bytes (encode %.1f ms, decode %.1f ms); JSON %d bytes (%.1f ms, %.1f ms); binary plist %d bytes",
                     binary.count, encodeBinary, decodeBinary, json.count, encodeJSON, decodeJSON, plist.count))
    }
}
