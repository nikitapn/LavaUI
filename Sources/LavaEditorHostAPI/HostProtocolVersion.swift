/// The protocol version `idl/editor_host.npidl` describes, which `Hello`
/// exchanges. Bumped on any change a host and an editor of different builds
/// could disagree about; npidl has no constants, so it lives here.
public enum HostProtocolVersion {
    public static let current: UInt32 = 3
}

/// The name every host's certificate is made for, and the one an editor
/// checks it against (`RpcBuilder.quicClientServerName`). A host is reached
/// at whatever address the laptop has for it, which its certificate cannot
/// know; what identifies it is the certificate itself, pinned by the
/// bootstrap.
public enum HostCertificate {
    public static let serverName = "lava-editor-host"
}
