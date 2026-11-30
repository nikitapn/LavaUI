import CExtensionABI
import FoundationEssentials

public protocol Extension {
    associatedtype Request: Decodable
    associatedtype Result: Encodable
    mutating func run(context: Context, request: Request) throws -> Result
}

public struct Context {
    public func log(_ message: String) {
        let bytes = Array(message.utf8)
        _ = bytes.withUnsafeBytes { guest_log($0.baseAddress, UInt32($0.count)) }
    }

    public func readDocument() throws -> String {
        var bytes = [UInt8](repeating: 0, count: 65_536)
        let count = bytes.withUnsafeMutableBytes { guest_read_document($0.baseAddress, UInt32($0.count)) }
        guard count >= 0, count <= bytes.count else { throw GuestError.documentUnavailable }
        return String(decoding: bytes.prefix(Int(count)), as: UTF8.self)
    }
}

public enum GuestError: Error {
    case documentUnavailable
}

public enum GuestABI {
    public static func allocate(_ length: UInt32) -> UnsafeMutableRawPointer? {
        guard length <= 65_536 else { return nil }
        return UnsafeMutableRawPointer.allocate(byteCount: max(Int(length), 1), alignment: 1)
    }

    public static func run<Guest: Extension>(
        _ guest: inout Guest, _ address: UnsafeRawPointer?, _ length: UInt32
    ) -> Int32 {
        guard let address, length <= 65_536 else { return 1 }
        do {
            let bytes = UnsafeRawBufferPointer(start: address, count: Int(length))
            let request = try JSONDecoder().decode(Guest.Request.self, from: Data(bytes))
            let result = try guest.run(context: Context(), request: request)
            let payload = try JSONEncoder().encode(result)
            return payload.withUnsafeBytes { guest_emit($0.baseAddress, UInt32($0.count)) }
        } catch {
            Context().log(String(describing: error))
            return 1
        }
    }
}
