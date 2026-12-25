import Foundation

/// Which program is the engine (`forge/engine`), for whoever starts it: the
/// editor, and what has a scene in its window (`LavaBakedScene`).
public enum EngineProgram {
    /// Where Meson leaves it in this repository: `run-forge-cpp.sh`'s own
    /// folder and the one of an installation.
    static let builds = ["build-forge", "build-release"]

    public static func path() -> String {
        let me = (try? FileManager.default.destinationOfSymbolicLink(atPath: "/proc/self/exe"))
            ?? CommandLine.arguments[0]
        return find(from: me, environment: ProcessInfo.processInfo.environment)
    }

    /// `LAVA_FORGE_ENGINE`, or the newest build of the repository `program`
    /// was built in, or what lies beside it. In a repository the last one is
    /// never taken: a Swift engine from before the C++ one may still be there.
    static func find(from program: String, environment: [String: String]) -> String {
        if let explicit = environment["LAVA_FORGE_ENGINE"], !explicit.isEmpty { return explicit }
        let files = FileManager.default
        let beside = URL(fileURLWithPath: program).standardizedFileURL.deletingLastPathComponent()
        var folder = beside
        while folder.path != "/" {
            if files.fileExists(atPath: folder.appendingPathComponent("forge/meson.build").path) {
                let all = builds.map { folder.appendingPathComponent("\($0)/forge/LavaForgeEngine").path }
                func made(_ path: String) -> Date? {
                    (try? files.attributesOfItem(atPath: path))?[.modificationDate] as? Date
                }
                return all.filter { files.isExecutableFile(atPath: $0) }
                    .max { made($0) ?? .distantPast < made($1) ?? .distantPast } ?? all[0]
            }
            folder.deleteLastPathComponent()
        }
        return beside.appendingPathComponent("LavaForgeEngine").path
    }

    /// What to tell somebody when it does not start.
    public static func missing(_ path: String) -> String {
        FileManager.default.isExecutableFile(atPath: path)
            ? "Could not start \(path)."
            : "There is no engine at \(path). ./run-forge-cpp.sh builds it."
    }
}
