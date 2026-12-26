import Foundation
import LavaForgeCore
import LavaHost
import LavaUI

/// LavaForge — a 3D engine's editor, as a prototype.
///
/// Two processes. This one is a LavaUI app: the scene tree, the toolbar, and
/// the viewport, which draws frames it did not render. `LavaForgeEngine` holds
/// the scene and its Swift scripts and renders with Vulkan on the compositor's
/// GPU, into dma-bufs it hands here; this side attaches them to the compositor
/// and names each finished one. See `EngineLink` and idl/forge.npidl.
///
/// `LavaForge <project>` opens a project: a folder whose `Scripts/` package
/// builds the scripts the scene names (Examples/ForgeDemo). Without one the
/// scene stands still.
///
/// Client mode only for now (`LAVA_CLIENT=1`): windowed, there is no
/// compositor to import the engine's buffers, and the window says so.
@main
struct LavaForgeApp {
    static func main() {
        AppSettings.configure(appName: "LavaForge")

        guard let editor = LavaHost.open(title: "LavaForge", width: 1200, height: 760) else {
            exit(1)
        }
        LavaHost.setMinimumSize(editor: editor, width: 640, height: 360)

        let session = ForgeSession(host: editor.resources, project: projectArgument())

        // From the first frame, as LavaPlayer does: in client mode the
        // compositor connection, and with it the video target, only exists
        // once `run` has created the surface.
        FrameTasks.after { session.start() }

        LavaHost.run(
            editor: editor,
            menu: {
                MenuBar {
                    Menu("Forge", id: "app") {
                        MenuItem(
                            "New Scene", id: "app.new",
                            shortcut: KeyShortcut(KeyCode.n, .primary)
                        ) { session.newScene() }
                        MenuItem(
                            "Open Scene…", id: "app.open",
                            shortcut: KeyShortcut(KeyCode.o, .primary)
                        ) { session.openSceneDialog() }
                        MenuItem(
                            "Save Scene", id: "app.save",
                            shortcut: KeyShortcut(KeyCode.s, .primary)
                        ) { session.saveScene() }
                        MenuItem(
                            "Save Scene As…", id: "app.saveAs",
                            shortcut: KeyShortcut(KeyCode.s, [.primary, .shift])
                        ) { session.saveSceneAsDialog() }
                        MenuSeparator()
                        MenuItem(
                            "Import Model…", id: "app.import",
                            shortcut: KeyShortcut(KeyCode.i, .primary)
                        ) { session.importModel() }
                        MenuSeparator()
                        MenuItem(
                            "Quit", id: "app.quit",
                            shortcut: KeyShortcut(KeyCode.q, .primary)
                        ) { editor.requestClose() }
                    }
                    Menu("Edit", id: "edit") {
                        // Ctrl+Z, Ctrl+Shift+Z and Ctrl+Y are ForgeView's
                        // keys, not shortcuts here: a menu shortcut runs
                        // before a focused field, and the rename field
                        // wants them for its own text.
                        MenuItem(
                            session.scene.undoLabel.isEmpty ? "Undo" : "Undo \(session.scene.undoLabel)",
                            id: "edit.undo", isEnabled: !session.scene.undoLabel.isEmpty
                        ) { session.undo() }
                        MenuItem(
                            session.scene.redoLabel.isEmpty ? "Redo" : "Redo \(session.scene.redoLabel)",
                            id: "edit.redo", isEnabled: !session.scene.redoLabel.isEmpty
                        ) { session.redo() }
                    }
                    Menu("Object", id: "object") {
                        MenuItem("Add Cube", id: "object.cube") { session.addNode(kind: 1) }
                        MenuItem("Add Sphere", id: "object.sphere") { session.addNode(kind: 2) }
                        MenuItem("Add Plane", id: "object.plane") { session.addNode(kind: 3) }
                        MenuItem("Add Crate", id: "object.crate") { session.addNode(kind: 8) }
                        MenuItem("Add Ship", id: "object.ship") { session.addNode(kind: 10) }
                        MenuItem("Add Moon", id: "object.moon") { session.addNode(kind: 9) }
                        MenuItem("Add Group", id: "object.group") { session.addNode(kind: 0) }
                        MenuItem("Add Fluid Volume", id: "object.volume") { session.addNode(kind: 4) }
                        MenuItem("Add Camera", id: "object.camera") { session.addNode(kind: 5) }
                        MenuItem("Add Light", id: "object.light") { session.addNode(kind: 6) }
                        MenuSeparator()
                        MenuItem(
                            "Duplicate", id: "object.duplicate",
                            shortcut: KeyShortcut(KeyCode.d, .primary)
                        ) { session.duplicateSelected() }
                        MenuItem("Delete", id: "object.delete") { session.deleteSelected() }
                    }
                    Menu("Engine", id: "engine") {
                        MenuItem(
                            session.scene.paused ? "Play" : "Pause", id: "engine.pause",
                            shortcut: KeyShortcut(KeyCode.space, .primary)
                        ) { session.togglePaused() }
                        MenuItem("Reset Scene", id: "engine.reset") { session.resetScene() }
                        MenuItem(
                            "Build Scripts", id: "engine.build",
                            shortcut: KeyShortcut(KeyCode.b, .primary)
                        ) { session.buildScripts() }
                        MenuItem("Restart Engine", id: "engine.restart") { session.restartEngine() }
                        MenuSeparator()
                        MenuItem(
                            "Ray Tracing", id: "engine.rayTracing",
                            isEnabled: session.isRunning && !session.isSwitchingRayTracing,
                            isChecked: session.rayTracingEnabled
                        ) { session.toggleRayTracing() }
                        Menu("Anti-Aliasing", id: "engine.msaa") {
                            for choice in ForgeSession.sampleChoices {
                                MenuItem(
                                    choice.label,
                                    id: "engine.msaa.\(choice.count)",
                                    isEnabled: session.isRunning,
                                    isChecked: session.scene.samples == choice.count
                                ) { session.setSamples(choice.count) }
                            }
                        }
                        MenuItem(
                            "Water Aging", id: "engine.waterAging",
                            isEnabled: session.isRunning, isChecked: session.scene.waterAging
                        ) { session.toggleWaterAging() }
                        Menu("GPU", id: "engine.gpu") {
                            for gpu in session.availableGPUs {
                                MenuItem(
                                    gpu.label,
                                    id: "engine.gpu.\(gpu.id)",
                                    isChecked: session.gpuPreference == gpu.id
                                ) { session.setGPUPreference(gpu.id) }
                            }
                        }
                        MenuSeparator()
                        MenuItem("Crash Engine", id: "engine.crash") { session.crashEngine() }
                    }
                    Menu("Transform", id: "transform") {
                        MenuItem(
                            "Move", id: "transform.move",
                            shortcut: KeyShortcut(KeyCode.w, .primary)
                        ) { session.setGizmoMode(.move) }
                        MenuItem(
                            "Rotate", id: "transform.rotate",
                            shortcut: KeyShortcut(KeyCode.e, .primary)
                        ) { session.setGizmoMode(.rotate) }
                        MenuItem(
                            "Scale", id: "transform.scale",
                            shortcut: KeyShortcut(KeyCode.r, .primary)
                        ) { session.setGizmoMode(.scale) }
                    }
                    Menu("View", id: "view") {
                        MenuItem("Fullscreen", id: "view.fullscreen") {
                            session.toggleFullscreen()
                        }
                    }
                }
            },
            makeRoot: { ForgeView(session: session) }
        )
    }
}

/// The first argument that is not an option, as an absolute path.
private func projectArgument() -> String? {
    guard let raw = CommandLine.arguments.dropFirst().first(where: { !$0.hasPrefix("-") }) else {
        return nil
    }
    let url = raw.hasPrefix("/")
        ? URL(fileURLWithPath: raw)
        : URL(fileURLWithPath: FileManager.default.currentDirectoryPath).appendingPathComponent(raw)
    return url.standardizedFileURL.path
}
