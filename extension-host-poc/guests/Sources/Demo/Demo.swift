import ExtensionGuest

private struct Demo: Extension {
    struct Request: Decodable {
        var op: String
        var text: String?
        var callbacks: Int?
    }

    struct Result: Encodable {
        var count: Int
        var text: String
    }

    enum Failure: Error { case deliberate }
    var count = 0

    mutating func run(context: Context, request: Request) throws -> Result {
        var text = request.text ?? ""
        switch request.op {
        case "throw": throw Failure.deliberate
        case "fatal": fatalError("deliberate Swift fixture trap")
        case "document": text = try context.readDocument()
        case "upper": text = text.uppercased()
        default: break
        }
        for _ in 0..<min(max(request.callbacks ?? 0, 0), 1_000) {
            context.log("demo")
        }
        count += 1
        return Result(count: count, text: text)
    }
}

nonisolated(unsafe) private var demo = Demo()

@_cdecl("extension_init")
func initializeExtension() -> Int32 { 0 }

@_cdecl("extension_alloc")
func allocate(_ length: UInt32) -> UnsafeMutableRawPointer? { GuestABI.allocate(length) }

@_cdecl("extension_free")
func release(_ address: UnsafeMutableRawPointer?, _ length: UInt32) { address?.deallocate() }

@_cdecl("extension_run")
func runExtension(_ address: UnsafeRawPointer?, _ length: UInt32) -> Int32 {
    GuestABI.run(&demo, address, length)
}
