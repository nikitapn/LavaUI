#if LAVA_TRACY && os(Linux)
import CTracy
#endif

/// A Tracy zone around `body`, for the engine's own share of work that the C
/// libraries already zone inside (CMS meshing, mesh uploads): their zones then
/// nest under the engine step that asked for them. Compiles to the call alone
/// unless built with `LAVA_TRACY=1`. Names are `StaticString`, as Tracy keys
/// zones by the address of their name.
@inline(__always) @discardableResult
func traceZone<R>(_ name: StaticString, value: UInt64? = nil,
                  file: StaticString = #fileID, function: StaticString = #function,
                  line: UInt = #line, _ body: () throws -> R) rethrows -> R {
    #if LAVA_TRACY && os(Linux)
    // As LavaUI's Trace.begin does it.
    let zone = name.withUTF8Buffer { name in
        function.withUTF8Buffer { function in
            file.withUTF8Buffer { file in
                lava_trace_zone_begin(name.baseAddress, name.count,
                                      function.baseAddress, function.count,
                                      file.baseAddress, file.count,
                                      UInt32(truncatingIfNeeded: line), 0)
            }
        }
    }
    if let value { lava_trace_zone_value(zone, value) }
    defer { lava_trace_zone_end(zone) }
    return try body()
    #else
    return try body()
    #endif
}
