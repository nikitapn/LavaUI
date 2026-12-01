// The guest's Trace: the same API as LavaUI's (Sources/LavaUI/Trace.swift),
// with no profiler behind it. Tracy is a native client with a socket; a
// guest has neither.
public enum Trace {
    public static var isCompiled: Bool { false }

    @inline(__always)
    public static func zone<R>(_ name: StaticString, file: StaticString = #fileID, function: StaticString = #function,
                               line: UInt32 = #line, _ body: () throws -> R) rethrows -> R {
        try body()
    }

    public struct Zone {
        public func end() {}
        public func text(_ text: @autoclosure () -> String) {}
        public func value(_ value: Int) {}
    }

    public static func begin(_ name: StaticString, file: StaticString = #fileID, function: StaticString = #function,
                             line: UInt32 = #line) -> Zone { Zone() }
    public static func frameMark() {}
    public static func frameMark(_ set: FrameSet) {}
    public static func plot(_ name: StaticString, _ value: Double) {}
    public static func message(_ text: @autoclosure () -> String) {}

    public final class FrameSet: @unchecked Sendable {
        public init(_ name: StaticString) {}
    }
}
