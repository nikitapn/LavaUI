/// Identifies one window of an `Editor`.
///
/// A value, not a reference: it stays valid to hold after the window closes,
/// where every call taking it becomes a no-op rather than a crash. Ids are
/// never reused, so a stale handle can never address a window that opened
/// later — which is the failure a raw index would have.
public struct WindowID: Hashable, Sendable {
    let raw: UInt32

    init(raw: UInt32) { self.raw = raw }

    /// Engine id. `0` names the window the app started with; an id from
    /// `openWindow` is never zero and is never reused.
    public var rawValue: UInt32 { raw }

    /// The window an app opens with, and what every `window:` parameter
    /// defaults to.
    public static let main = WindowID(raw: 0)
}
