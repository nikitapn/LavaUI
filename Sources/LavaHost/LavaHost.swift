import Foundation
import LavaSystem
import LavaUI
#if LAVA_HAS_CLIENT
import LavaClient
import NPRPC
#endif

/// Selects the process that hosts a LavaUI app from the runtime environment.
///
/// This stays above LavaUI so the framework does not acquire NPRPC or a
/// compositor dependency merely to support application entry points.
public enum LavaHost {
    #if LAVA_HAS_CLIENT
    /// Borrow after `open` in client mode. The host owns this runtime;
    /// application RPCs share its transport and already-running worker pool.
    public static var rpcRuntime: Rpc? { LavaClient.rpcRuntime }
    #endif

    /// Whether `LAVA_CLIENT=1` is set, which makes `open` go through the compositor.
    public static var isClient: Bool {
        ProcessInfo.processInfo.environment["LAVA_CLIENT"] == "1"
    }

    /// Opens through the compositor when `LAVA_CLIENT=1`; otherwise opens a
    /// local window. Client-side chrome is the default, while
    /// `LAVA_FRAME=server` requests compositor chrome. The same goes for a
    /// local window on macOS, where that is the system's title bar.
    public static func open(
        title: String,
        assetsRoot: String? = nil,
        width: Float = 1280,
        height: Float = 800,
        dialogParent: UInt32? = nil
    ) -> Editor? {
        let serverFrame =
            ProcessInfo.processInfo.environment["LAVA_FRAME"] == "server"
        guard isClient else {
            #if os(macOS)
            prepareForFinder()
            #endif
            return LavaApp.open(
                title: title, assetsRoot: assetsRoot,
                width: width, height: height, ownFrame: !serverFrame
            )
        }

        #if LAVA_HAS_CLIENT
        // A dialog is the compositor's notion; a windowed app has no
        // compositor of ours to tell, so `dialogParent` is client-only.
        return LavaClient.open(
            title: title, width: width, height: height,
            frame: serverFrame ? .server : .client,
            dialogParent: dialogParent
        )
        #else
        FileHandle.standardError.write(
            Data("LAVA_CLIENT=1 requires the LavaClient product\n".utf8)
        )
        return nil
        #endif
    }

    #if os(macOS)
    /// What a shell gives an app and Finder does not: a language, so that
    /// file names are not taken for bytes, and a folder to be in.
    private static func prepareForFinder() {
        LaunchEnvironment.completeLanguage()
        if Bundle.main.bundleURL.pathExtension == "app",
           FileManager.default.currentDirectoryPath == "/" {
            FileManager.default.changeCurrentDirectoryPath(NSHomeDirectory())
        }
        CocoaOpenFiles.install()
    }
    #endif

    /// The files and folders Finder started this app with, once `open` has
    /// returned. Finder does not pass them as arguments. Empty elsewhere, where
    /// they are in `CommandLine.arguments`.
    public static func takeLaunchFiles() -> [String] {
        #if os(macOS)
        CocoaOpenFiles.takePending().map(\.path)
        #else
        []
        #endif
    }

    /// Hears files opened with this app: the ones it was started with, at once,
    /// and those opened, or dropped on its Dock icon, while it runs. Only ever
    /// called on macOS; elsewhere each open starts a process of its own.
    public static func onOpenFiles(_ open: @escaping ([String]) -> Void) {
        #if os(macOS)
        let started = takeLaunchFiles()
        if !started.isEmpty { open(started) }
        CocoaOpenFiles.onOpen { open($0.map(\.path)) }
        #endif
    }

    /// Runs the editor through the same host selected by `open`.
    public static func run<V: View>(
        editor: Editor,
        menu: (() -> MenuBar)? = nil,
        onRawKey: ((InputEvent) -> Bool)? = nil,
        makeRoot: @escaping () -> V
    ) {
        #if LAVA_HAS_CLIENT
        if isClient {
            LavaClient.run(
                editor: editor, menu: menu,
                onRawKey: onRawKey, makeRoot: makeRoot
            )
        }
        #endif

        LavaApp.run(
            editor: editor, menu: menu,
            onRawKey: onRawKey, makeRoot: makeRoot
        )
    }

    /// States the smallest size at which the app's layout remains usable.
    /// Applies through GLFW locally or through the compositor in client mode.
    public static func setMinimumSize(
        editor: Editor, width: Float, height: Float
    ) {
        #if LAVA_HAS_CLIENT
        if isClient {
            LavaClient.setMinimumSize(width: width, height: height)
            return
        }
        #endif

        editor.setMinimumSize(width: width, height: height)
    }

    /// Enables or disables user resizing of the window (while keeping it movable).
    /// Applies through GLFW locally or through the compositor in client mode.
    public static func setResizable(editor: Editor, resizable: Bool) {
        #if LAVA_HAS_CLIENT
        if isClient {
            LavaClient.setResizable(resizable)
            return
        }
        #endif

        editor.setResizable(resizable)
    }

    /// Programmatically resizes the main window (e.g. when switching between
    /// fixed-size layouts). Applies through GLFW locally or the compositor in
    /// client mode.
    public static func setSize(editor: Editor, width: Float, height: Float) {
        #if LAVA_HAS_CLIENT
        if isClient {
            LavaClient.setSize(width: width, height: height)
            return
        }
        #endif

        editor.setWindowSize(width: width, height: height)
    }

    /// Frost the desktop behind this window. Client mode only; a windowed
    /// app has no desktop behind it to sample. `radius` 0 turns it off.
    public static func setBackdropBlur(radius: Float) {
        #if LAVA_HAS_CLIENT
        if isClient {
            LavaClient.setBackdropBlur(radius: radius)
        }
        #endif
    }

    /// Tells the file index the user opened `path`, so it shows under Recent
    /// in LavaFind. Both modes: a windowed app opens files too. Does nothing
    /// without the control plane, or without a running `lava-index`, and
    /// never waits for either.
    ///
    /// Call it for an open the *user* asked for — a double-click, a file on
    /// the command line — not for every file an app touches on the way.
    public static func noteOpened(_ path: String, appId: String) {
        #if LAVA_HAS_CLIENT
        FileIndex.noteOpened(path, appId: appId)
        #endif
    }

    /// Bend the rim of that frost like glass, by up to `px` pixels; 0 is flat
    /// and the default. Client mode only, like the frost itself.
    public static func setBackdropRefraction(px: Float) {
        #if LAVA_HAS_CLIENT
        if isClient {
            LavaClient.setBackdropRefraction(px: px)
        }
        #endif
    }

    /// A workspace of the desktop's, and what the user called it.
    public struct Workspace: Equatable, Sendable {
        /// 0-based; Mod+1 is 0.
        public var index: Int
        /// From `[workspaces]` in `lava.conf` (`2 = Work`). Empty when the
        /// user gave this one no name.
        public var name: String

        public init(index: Int, name: String) {
            self.index = index
            self.name = name
        }
    }

    /// The workspace this app's window will open on — the one on screen —
    /// with its name. For an app that keeps profiles: started on the
    /// workspace called "Work", open the "Work" profile.
    ///
    /// Ask before `open`, so the profile is chosen before the first frame.
    /// Nil in a windowed app, which has no desktop of ours to be on, and
    /// against a compositor too old to say.
    public static func workspace() -> Workspace? {
        #if LAVA_HAS_CLIENT
        guard isClient, let answer = LavaClient.workspaceNames() else { return nil }
        let index = Int(answer.current)
        let name = index < answer.names.count ? answer.names[index] : ""
        return Workspace(index: index, name: name)
        #else
        return nil
        #endif
    }

    /// Brings the window to the front and focuses it, as a click on its
    /// dock entry would. Client mode only: a windowed app is the toolkit's.
    public static func raise() {
        #if LAVA_HAS_CLIENT
        if isClient { LavaClient.raise() }
        #endif
    }

    /// Give that frost the grain of frosted glass, 0…1; 0 is none and the
    /// default. Client mode only, like the frost itself.
    public static func setBackdropFrost(_ frost: Float) {
        #if LAVA_HAS_CLIENT
        if isClient {
            LavaClient.setBackdropFrost(frost)
        }
        #endif
    }
}
