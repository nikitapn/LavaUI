// The guest's LavaResources: where LavaUI's bundled fonts are, said as the
// host's path. A guest has no filesystem of its own — a font is named by a
// path and the host opens it (`resource_register_font`, `font_load`) — so
// this is a name the host resolves to its own copy of LavaUI's resources.

public enum LavaResources {
    public static var root: String { "/lavaui" }
    public static var fontsDirectory: String { root + "/fonts" }
}

public enum BundledFont {
    /// Not checked here: only the host can see whether it is there.
    public static func path(_ name: String) -> String? {
        LavaResources.fontsDirectory + "/" + name + ".ttf"
    }
}

/// What `WindowControls` asks of the app: a guest's window is the editor's,
/// which a guest does not close.
public enum LavaApp {
    public static func closeWindow(_ window: WindowID) {}
}
