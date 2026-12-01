#if os(WASI)
import WASILibc
#else
import Foundation
#endif


/// A value that can be interpolated between two endpoints.
public protocol Animatable {
    /// The value a fraction `t` of the way from `from` to `to`.
    ///
    /// `t` is 0 at `from` and 1 at `to`. It can leave that range — a spring
    /// overshoots — and implementations should extrapolate rather than clamp.
    static func interpolate(_ from: Self, _ to: Self, _ t: Float) -> Self
}

extension Float: Animatable {
    /// Linear interpolation.
    public static func interpolate(_ from: Float, _ to: Float, _ t: Float) -> Float {
        from + (to - from) * t
    }
}

extension Color: Animatable {
    /// Interpolates each channel, alpha included, linearly in sRGB.
    public static func interpolate(_ from: Color, _ to: Color, _ t: Float) -> Color {
        Color(
            r: from.r + (to.r - from.r) * t,
            g: from.g + (to.g - from.g) * t,
            b: from.b + (to.b - from.b) * t,
            a: from.a + (to.a - from.a) * t
        )
    }
}

/// How an animation's progress maps onto time.
public enum AnimationCurve: Equatable, Sendable {
    /// Constant speed from start to end.
    case linear
    /// Fast out, settling in — the right default for a press or hover, where
    /// the response should feel immediate and the settle should not.
    case easeOut
    /// Slow at both ends, fastest in the middle.
    case easeInOut
    /// A damped harmonic response. `response` is the undamped period in
    /// seconds; lower values react faster. Values below one for
    /// `dampingFraction` overshoot, one is critically damped, and values above
    /// one settle without overshoot.
    case spring(response: Double, dampingFraction: Double)

    func apply(_ t: Float, duration: Double = 1) -> Float {
        switch self {
        case .linear: return t
        case .easeOut: return 1 - (1 - t) * (1 - t)
        case .easeInOut: return t < 0.5 ? 2 * t * t : 1 - 2 * (1 - t) * (1 - t)
        case .spring(let response, let dampingFraction):
            let response = max(0.01, response)
            let damping = max(0.01, dampingFraction)
            let elapsed = Double(t) * duration
            let omega = 2 * Double.pi / response
            if damping < 1 {
                let root = sqrt(1 - damping * damping)
                let phase = omega * root * elapsed
                let envelope = exp(-damping * omega * elapsed)
                return Float(1 - envelope * (
                    cos(phase) + damping / root * sin(phase)
                ))
            }
            if damping == 1 {
                return Float(1 - exp(-omega * elapsed) * (1 + omega * elapsed))
            }
            let root = sqrt(damping * damping - 1)
            let slow = -omega * (damping - root)
            let fast = -omega * (damping + root)
            let slowWeight = (damping + root) / (2 * root)
            let fastWeight = -(damping - root) / (2 * root)
            return Float(1 - slowWeight * exp(slow * elapsed)
                - fastWeight * exp(fast * elapsed))
        }
    }
}

/// A property that moves toward a target over time.
///
/// Lives on the **node**, not in a view. Views are rebuilt every frame and
/// carry no identity; nodes persist, already own visual state like `fillColor`
/// and `scrollOffset`, and can therefore interpolate without re-running a
/// single `body`. Driving animation from the view side would recompute the
/// whole tree — `Mirror`-based state transplant included — sixty times a second
/// to change a colour.
public struct Animated<T: Animatable> {
    /// The value to draw this frame.
    public private(set) var current: T
    /// The value being animated toward; equal to `current` once the animation settles.
    public private(set) var target: T
    private var origin: T
    private var startedAt: Double = 0
    private var duration: Double = 0
    private var curve: AnimationCurve = .easeOut

    /// Starts at rest on `value`.
    public init(_ value: T) {
        current = value
        target = value
        origin = value
    }

    /// Whether an animation is in flight.
    public var isAnimating: Bool { duration > 0 }

    /// Starts moving toward `value`. Retargeting mid-flight restarts from
    /// wherever the value currently is, so an interrupted animation continues
    /// smoothly rather than jumping back to its original start.
    public mutating func animate(
        to value: T, duration seconds: Double = 0.12, curve: AnimationCurve = .easeOut
    ) {
        guard seconds > 0 else { return snap(to: value) }
        origin = current
        target = value
        startedAt = FrameScheduler.now()
        duration = seconds
        self.curve = curve
    }

    /// Jumps immediately, cancelling any animation in flight.
    public mutating func snap(to value: T) {
        current = value
        target = value
        origin = value
        duration = 0
    }

    /// Advances to `now`. Returns true while still animating.
    public mutating func step(_ now: Double) -> Bool {
        guard duration > 0 else { return false }
        let elapsed = now - startedAt
        if elapsed >= duration {
            current = target
            duration = 0
            return false
        }
        let t = curve.apply(Float(max(0, elapsed / duration)), duration: duration)
        current = T.interpolate(origin, target, t)
        return true
    }
}

/// Which nodes actually painted on the most recent `DrawList.emitTree()`
/// pass — the source of truth `AnimationDriver` consults to stop paying for
/// nodes nobody can currently see: scrolled out of a `ScrollView`, behind a
/// collapsed `Expand`, or covered by an overlay.
///
/// Rebuilt from scratch every `emitTree()` rather than written as a flag on
/// the node itself, because the cheap subtree-skip in `DrawList` (a
/// container failing its cull check returns before visiting any of its
/// children) means a culled node's descendants are never visited at all
/// that frame — a flag only ever written by visited nodes would stay stale
/// at whatever it last saw, exactly the case this exists to catch. Absence
/// this frame *is* "not visible", not "unknown".
///
/// Per window (`WindowScope.visibleNodes`) for the same reason: "rebuilt from
/// scratch every frame" and "one set for the process" cannot both hold once
/// two windows emit — whichever drew last would have cleared the other's
/// nodes, and every animation in the window that did not just draw would stop.
enum NodeVisibility {
    static func beginFrame() {
        WindowScope.currentOrMain.visibleNodes.removeAll(keepingCapacity: true)
    }

    static func mark(_ id: NodeID) {
        WindowScope.currentOrMain.visibleNodes.insert(id)
    }

    /// One frame stale by construction: `AnimationDriver.tick()` runs before
    /// `emitTree()` in the loop, so this reflects the previous frame's cull
    /// result, not the one about to be drawn. Harmless — worst case a node
    /// ticks one extra frame after leaving the screen, or resumes one frame
    /// late after returning to it.
    static func isVisible(_ id: NodeID) -> Bool {
        isVisible(id, in: WindowScope.currentOrMain)
    }

    /// The window is named explicitly by `AnimationDriver`, which ticks every
    /// registrant in one pass and so has no single ambient scope to fall back
    /// on.
    static func isVisible(_ id: NodeID, in scope: WindowScope) -> Bool {
        scope.visibleNodes.contains(id)
    }
}

/// Steps every node with animation in flight, once per frame.
///
/// A registry rather than a tree walk: only animating nodes are visited, so an
/// idle window does no work at all and a single animating button does not cost
/// a traversal of the whole tree.
public enum AnimationDriver {
    /// A stepper plus the window it animates in. One registry for the whole
    /// process — `NodeID` is unique process-wide, so there is nothing to
    /// separate — but each entry remembers its window, because "is this node
    /// on screen" and "which window should redraw" are both per-window
    /// questions and `tick()` answers them for every registrant in one pass.
    private struct Entry {
        let step: () -> Bool
        let scope: WindowScope
    }

    /// Steppers keyed by node, returning whether that node is still animating.
    nonisolated(unsafe) private static var active: [NodeID: Entry] = [:]

    /// Registers `step` to run once per frame for node `id`, replacing any
    /// stepper it already had. `step` returns `false` once the node has settled,
    /// which removes it. Also asks for the next frame, so an animation started
    /// during mount or reconcile does not wait for unrelated input.
    public static func register(_ id: NodeID, step: @escaping () -> Bool) {
        active[id] = Entry(step: step, scope: .currentOrMain)
        // Registering has to ask for the next frame itself, because `tick()`
        // runs before `renderFrame` in the loop — anything that starts an
        // animation during mount or reconcile, which is where transitions
        // start, has already missed this frame's tick. Without this the loop
        // blocks in `pumpEvents` and the animation stays frozen at its first
        // value until some unrelated input happens to wake it.
        FrameScheduler.requestWake(in: 1.0 / 60.0)
    }

    /// Removes node `id`'s stepper, if it has one. Call when the node goes away.
    public static func unregister(_ id: NodeID) { active[id] = nil }

    /// Drops every animation belonging to a closing window. By scope rather
    /// than by node id, since the entries already know which window they are
    /// in and nothing else has to walk the tree to find out.
    static func unregisterAll(in scope: WindowScope) {
        active = active.filter { $0.value.scope !== scope }
    }

    /// Whether any node still has an animation in flight.
    public static var isAnimating: Bool { !active.isEmpty }

    /// Call once after a frame has emitted, i.e. after `NodeVisibility` was
    /// just refreshed. `tick()` reads visibility captured *before* that same
    /// frame's `emitTree` — one iteration stale by design — so a node whose
    /// box just scrolled, resized, or expanded into view has no wake queued
    /// yet: the `tick()` earlier this same iteration still saw it as
    /// off-screen and correctly asked for nothing. Without this, such a node
    /// stays frozen until some unrelated input happens to wake the loop,
    /// rather than resuming on its own next frame. A no-op once nothing is
    /// registered, and otherwise just re-arms the same 60fps wake `tick()`
    /// would have asked for had it seen current visibility — it does not
    /// step or mark redraw itself, so an actually-still-invisible node costs
    /// nothing beyond one harmless extra wake that `tick()` immediately
    /// suppresses again.
    public static func requestRevisibilityCheck() {
        guard !active.isEmpty else { return }
        FrameScheduler.requestWake(in: 1.0 / 60.0)
    }

    /// Advances every registered animation. Everything still gets stepped —
    /// cheap, and it is what lets a `[weak self]` stepper on a since-deallocated
    /// node reap itself out of `active` even while its node was invisible — but
    /// only a *visible* node's progress justifies a redraw and another 60fps
    /// wake. A `Canvas(continuousRedraw: true)` scrolled out of view, or
    /// collapsed behind an `Expand`, otherwise never stops asking for one:
    /// its own stepper has no notion of "am I on screen", only of the state
    /// the widget handed it (playing/not playing).
    /// A minimized window's registrants are stepped but never counted as
    /// visible, which is the per-window form of the gate the frame loop used
    /// to apply to `tick()` as a whole. That gate could only say "no window is
    /// visible"; with two windows it would have let a minimized one keep
    /// asking for 60fps as long as the other was up.
    public static func tick() {
        guard !active.isEmpty else { return }
        var finished: [NodeID] = []
        /// Windows with a visible animating node, so each gets its own redraw
        /// rather than every window repainting because one of them animated.
        var needsRedraw: [WindowScope] = []
        var stillRunning = false

        for (id, entry) in active {
            let visible = entry.scope.windowVisible
                && NodeVisibility.isVisible(id, in: entry.scope)
            if visible, !needsRedraw.contains(where: { $0 === entry.scope }) {
                needsRedraw.append(entry.scope)
            }
            if entry.step() {
                if visible { stillRunning = true }
            } else {
                finished.append(id)
            }
        }
        for id in finished { active[id] = nil }

        for scope in needsRedraw { scope.raise(.redraw) }
        if stillRunning {
            // ~60fps while something visible is in flight; the loop sleeps
            // otherwise — including while every registrant is off-screen.
            FrameScheduler.requestWake(in: 1.0 / 60.0)
        }
    }
}
