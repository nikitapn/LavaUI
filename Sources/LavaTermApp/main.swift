import Foundation
import LavaHost
import LavaUI
import LavaTermCore
import LavaTerminal

/// LavaTerm — a minimal terminal emulator built with LavaUI.
///
/// Architecture:
/// - `LavaTermCore` owns the VT grid + ANSI parser (headless, unit-tested)
/// - `PtySession` forks `$SHELL` on a Linux PTY
/// - `TerminalView` paints cells with `Canvas` and routes keys via `FocusManager`
///
/// Client mode (`LAVA_CLIENT=1`): same app under the compositor — no local
/// window/GPU; frames go to a shared-memory arena (see HelloWorldApp).
Theme.current = .dark
WindowBackdrop.current = .blur(radius: 10)

// `LAVA_CLIENT=1` runs under the compositor: no window, no GPU, frames
// published into shared memory for another process to draw. The PTY
// session and view tree are unchanged — only the host differs.
let client = LavaHost.isClient
// Client-framed by default under the compositor: the app draws
// WindowControls + a path strip and owns the drag region, so a second
// compositor title bar would only add a duplicate "LavaTerm" label.
// `LAVA_FRAME=server` puts the server chrome back for comparison.
let editorOrNil = LavaHost.open(title: "LavaTerm", width: 1024, height: 640)
guard let editor = editorOrNil else { exit(1) }

if client {
    FileHandle.standardError.write(
        Data("LavaTerm: client mode (LAVA_CLIENT=1)\n".utf8)
    )
}

let mono = TerminalFont.load(into: editor)
    ?? FontStore.default
guard let mono else {
    FileHandle.standardError.write(
        Data("LavaTerm: no font available\n".utf8)
    )
    exit(1)
}

// "Open Terminal Here" and a folder dropped on the Dock icon, on macOS.
// Elsewhere the folder is the one this process was started in.
let session = TerminalSession(workingDirectory: LavaHost.takeLaunchFiles().first.map {
    var isFolder: ObjCBool = false
    let url = URL(fileURLWithPath: $0)
    return FileManager.default.fileExists(atPath: $0, isDirectory: &isFolder) && isFolder.boolValue
        ? url : url.deletingLastPathComponent()
})
FrameTasks.after {
    session.start {
        LavaApp.closeWindow(.main)
    }
}

let menu = {
    MenuBar {
        Menu("Terminal", id: "app") {
            MenuItem("About LavaTerm", id: "app.about") {
                FileHandle.standardError.write(
                    Data("LavaTerm · LavaUI terminal emulator\n".utf8)
                )
            }
            MenuSeparator()
            MenuItem(
                "Quit",
                id: "app.quit",
                shortcut: KeyShortcut(KeyCode.q, .primary)
            ) {
                session.stop()
                editor.requestClose()
            }
        }
        Menu("Edit", id: "edit") {
            MenuItem(
                "Copy",
                id: "edit.copy",
                shortcut: KeyShortcut(KeyCode.c, .primary, .shift)
            ) {
                _ = session.copySelection()
            }
            MenuItem(
                "Paste",
                id: "edit.paste",
                shortcut: KeyShortcut(KeyCode.v, .primary, .shift)
            ) {
                session.paste()
            }
        }
        Menu("View", id: "view") {
            MenuItem(
                "Toggle Theme",
                id: "view.theme",
                shortcut: KeyShortcut(KeyCode.t, .primary)
            ) {
                Theme.current = (Theme.current == .dark) ? .light : .dark
                ViewInvalidation.markDirty()
            }
        }
    }
}

let root = {
    TerminalView(session: session, mono: mono)
}

LavaHost.run(editor: editor, menu: menu, makeRoot: root)
session.stop()
