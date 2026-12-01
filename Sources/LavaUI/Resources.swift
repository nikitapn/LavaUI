#if os(WASI)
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
#else
import Foundation
import LavaUIResources

/// SwiftPM resource bundle for LavaUI defaults (fonts).
///
/// Engine SPIR-V is `CanvasResources` in the canvas package; app-owned images
/// belong on the executable's own `Bundle.module`.
public enum LavaResources {
    /// Directory containing `fonts/` (backed by `LavaUIResources`).
    public static var root: String { LavaUIResources.root }

    /// The bundled `fonts` directory under `root`.
    public static var fontsDirectory: String {
        (root as NSString).appendingPathComponent("fonts")
    }
}

/// Faces LavaUI ships beside its defaults, by file name without `.ttf`.
///
/// Figtree (Regular, SemiBold, Bold) is the desktop's UI face and Caprasimo
/// its display face for headings; both are OFL, licences beside them. Here
/// rather than in each app so the panel and the editor load the same bytes —
/// fonts are content-addressed, so one file is one set of atlas glyphs for
/// every client that asks for it.
public enum BundledFont {
    /// Absolute path to `name.ttf` in `LavaResources.fontsDirectory`, or nil
    /// when the file is not there.
    public static func path(_ name: String) -> String? {
        let path = (LavaResources.fontsDirectory as NSString)
            .appendingPathComponent(name + ".ttf")
        return FileManager.default.fileExists(atPath: path) ? path : nil
    }
}
#endif
