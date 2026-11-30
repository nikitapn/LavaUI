/// The protocol version `idl/editor_host.npidl` describes, which `Hello`
/// exchanges. Bumped on any change a host and an editor of different builds
/// could disagree about; npidl has no constants, so it lives here.
public enum HostProtocolVersion {
    public static let current: UInt32 = 1
}
