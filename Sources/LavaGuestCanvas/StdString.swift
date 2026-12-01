#if os(WASI)
// The guest's CxxStdlib: `std.string`, the one C++ type LavaUI's font layer
// hands the engine. Natively it is libc++'s string through C++ interop;
// here, the Swift string it was made from.
public enum std {
    public struct string {
        public let value: String
        public init(_ value: String) { self.value = value }
    }
}

extension String {
    public init(_ string: std.string) { self = string.value }
}
#endif
