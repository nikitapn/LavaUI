import LavaUIGuest
import SwiftTestProtocol

/// Shared store updated by `GuestChannel` callbacks and read by `RunnerView`.
final class RunnerStore {
    nonisolated(unsafe) static let shared = RunnerStore()

    var connected = false
    var snapshot = RunnerSnapshot()

    func installChannelHandlers() {
        let decoder = BinaryDecoder()
        GuestChannel.onReset {
            self.connected = true
            ViewInvalidation.markGlobalsChanged()
        }
        GuestChannel.onMessage { bytes in
            guard let message = try? decoder.decode(ModelToView.self, from: bytes) else { return }
            switch message {
            case .snapshot(let next):
                self.connected = true
                self.snapshot = next
                ViewInvalidation.markGlobalsChanged()
            }
        }
    }
}

@_cdecl("lava_start")
func start() -> Int32 {
    let editor = Editor()
    let fonts = LavaResources.fontsDirectory
    guard let font = HostFonts.viewport()
            ?? UIFont(path: fonts + "/Figtree-Regular.ttf", pixelSize: 14) else {
        return 1
    }
    font.useFallbacks(HostFonts.fallbacks(pixelSize: font.pixelSize), into: editor)
    let bold: UIFont
    if let loaded = UIFont(path: fonts + "/Figtree-SemiBold.ttf", pixelSize: font.pixelSize),
       loaded.registerWithEngine(editor) {
        bold = loaded
        bold.useFallbacks(HostFonts.fallbacks(pixelSize: bold.pixelSize), into: editor)
    } else {
        bold = font
    }

    RunnerStore.shared.installChannelHandlers()
    GuestApp.start(editor: editor, font: font) {
        SwiftTestRunnerView(
            bold: bold,
            connected: RunnerStore.shared.connected,
            snapshot: RunnerStore.shared.snapshot
        )
    }
    return 0
}

@_cdecl("lava_frame")
func frame(width: Float, height: Float, scale: Float) -> Int32 {
    GuestApp.frame(width: width, height: height, scale: scale)
}

@_cdecl("lava_input")
func input(kind: Int32, x: Float, y: Float, dx: Float, dy: Float, code: Int32, mods: Int32, flags: Int32) -> Int32 {
    GuestApp.input(kind: kind, x: x, y: y, dx: dx, dy: dy, code: code, mods: mods, flags: flags)
}

@_cdecl("lava_channel_event")
func channelEvent() -> Int32 {
    GuestApp.channelEvent()
}
