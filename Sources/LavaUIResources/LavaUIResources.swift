import Foundation

/// SwiftPM resource bundle for LavaUI's bundled defaults (fonts).
///
/// Kept in its own target — like `CanvasResources` — so `LavaUI` itself has no
/// `resources:` declaration and SwiftPM does not synthesize a `Bundle.module`
/// accessor (which imports `Foundation`) when `LavaUI` is built for WASI.
public enum LavaUIResources {
    /// Directory containing `fonts/`.
    public static var root: String {
        if let url = Bundle.module.resourceURL {
            return url.path
        }
        return FileManager.default.currentDirectoryPath
    }
}
