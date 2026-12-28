#if os(macOS)
import AppKit

/// Files and folders macOS hands to the app: opened with it from Finder,
/// dropped on its Dock icon, or named to `open -a`.
///
/// They come as an Apple event, not as arguments. The application delegate is
/// GLFW's and does not answer it, which macOS reports to the user as "cannot
/// open files in this format", so the event is taken before it gets there.
public enum CocoaOpenFiles {
    nonisolated(unsafe) private static var receiver: Receiver?

    /// Call before the first window opens: files the app was started with
    /// arrive while that is happening.
    public static func install() {
        guard receiver == nil else { return }
        receiver = Receiver()
    }

    /// What has arrived so far and no `onOpen` heard.
    public static func takePending() -> [URL] {
        defer { receiver?.pending = [] }
        return receiver?.pending ?? []
    }

    /// Hears everything from now on, on the main thread, between frames.
    public static func onOpen(_ open: @escaping ([URL]) -> Void) {
        receiver?.open = open
    }

    private final class Receiver: NSObject, @unchecked Sendable {
        var pending: [URL] = []
        var open: (([URL]) -> Void)?

        override init() {
            super.init()
            // The first moment a handler of ours is not replaced by AppKit's.
            NotificationCenter.default.addObserver(
                self, selector: #selector(register),
                name: NSApplication.willFinishLaunchingNotification, object: nil)
        }

        @objc private func register() {
            NSAppleEventManager.shared().setEventHandler(
                self, andSelector: #selector(handle(_:reply:)),
                forEventClass: AEEventClass(kCoreEventClass), andEventID: AEEventID(kAEOpenDocuments))
        }

        @objc private func handle(_ event: NSAppleEventDescriptor, reply: NSAppleEventDescriptor) {
            guard let list = event.paramDescriptor(forKeyword: keyDirectObject) else { return }
            // One file may come as itself rather than as a list of one.
            let items = list.numberOfItems > 0
                ? (1...list.numberOfItems).compactMap { list.atIndex($0) } : [list]
            pending += items.compactMap { $0.fileURLValue }
            guard !pending.isEmpty, open != nil else { return }
            // The event arrives inside `pumpEvents`, which has the engine to
            // itself: handed over after it. From another thread, since waking
            // the loop from this one would be a second access to the engine.
            DispatchQueue.global(qos: .userInitiated).async {
                MainQueue.async {
                    let urls = CocoaOpenFiles.takePending()
                    if !urls.isEmpty { self.open?(urls) }
                }
            }
        }
    }
}
#endif
