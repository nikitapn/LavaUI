import Foundation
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

        let session = ForgeSession(host: editor.resources)

        // From the first frame, as LavaPlayer does: in client mode the
        // compositor connection, and with it the video target, only exists
        // once `run` has created the surface.
        FrameTasks.after { session.link.start() }

        LavaHost.run(
            editor: editor,
            menu: {
                MenuBar {
                    Menu("LavaForge", id: "app") {
                        MenuItem(
                            "Quit", id: "app.quit",
                            shortcut: KeyShortcut(KeyCode.q, .primary)
                        ) { editor.requestClose() }
                    }
                    Menu("Engine", id: "engine") {
                        MenuItem(
                            session.scene.paused ? "Play" : "Pause", id: "engine.pause",
                            shortcut: KeyShortcut(KeyCode.space, .primary)
                        ) { session.togglePaused() }
                        MenuItem("Restart Engine", id: "engine.restart") { session.restartEngine() }
                        MenuSeparator()
                        MenuItem("Crash Engine", id: "engine.crash") { session.crashEngine() }
                    }
                }
            },
            makeRoot: { ForgeView(session: session) }
        )
    }
}
