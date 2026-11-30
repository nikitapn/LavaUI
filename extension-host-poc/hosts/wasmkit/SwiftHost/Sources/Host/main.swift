import Foundation
import WasmKit
import WAT

if CommandLine.arguments.count == 4 && CommandLine.arguments[1] == "--compile-wat" {
    let source = try String(contentsOfFile: CommandLine.arguments[2], encoding: .utf8)
    try Data(wat2wasm(source)).write(to: URL(fileURLWithPath: CommandLine.arguments[3]))
    exit(0)
}

try serve()
