import Foundation
import LavaForgeAPI
import LavaForgeCore
import LavaForgeMath

/// What somebody on foot does with the mouse while the app holds the pointer:
/// look about, use what the middle of the view is on, and work a touchscreen
/// with a cursor of its own.
extension Engine {
    /// How far off things can be used, metres from the head.
    static let walkReach: Double = 6

    /// What the app draws in the middle of the view (`WalkAim`).
    enum WalkAimState: UInt8 { case none, usable, panel, carrying, liftable, helm, standing, flying, landing }

    /// The app holds the pointer, or gave it back.
    func setWalkPointer(_ held: Bool) {
        guard walk != nil, walkView.aiming != held else { return }
        walkView.aiming = held
        walkView.panel = nil
        walkView.aimed = nil
        if !held { forgetAim() }
        dirty = true
    }

    /// What they hold down moves them, unless they work a touchscreen.
    func pressWalk() { walk?.press(walkView.panel == nil ? flyKeys : []) }

    /// Puts out what the aim had lit.
    func forgetAim() {
        buildGateHover = nil
        hmi.hover(nil, at: nil, pointing: false, engine: self)
    }

    /// Once a frame, as the walker and what is before it both move.
    func aimWalk(_ walk: Walk) {
        guard walkView.aiming else { return }
        var state = WalkAimState.none
        if let id = walk.helm {
            walkView.panel = nil
            forgetAim()
            state = ships[id]?.engines != true ? .standing : ships[id]!.landing ? .landing : .flying
        } else if let panel = walkView.panel, scene.part(panel.ref) != nil {
            hmi.hover(panel.ref, at: panel.at, pointing: true, engine: self)
            state = .panel
        } else if buildActive, buildMode != 3 {
            walkView.panel = nil
            updateBuildHover(x: 0.5, y: 0.5)
        } else if walk.hold != nil {
            walkView.panel = nil
            forgetAim()
            state = .carrying
        } else {
            walkView.panel = nil
            let target = walkTarget(walk)
            if target?.hit != buildGateHover {
                buildGateHover = target?.hit
                dirty = true
            }
            hmi.hover(target?.screen == nil ? nil : target?.hit.ref, at: target?.screen, pointing: false, engine: self)
            if target != nil { state = .usable } else if liftable(walk) != nil { state = .liftable } else if helmable(walk) != nil { state = .helm }
        }
        if state != walkView.aimed {
            walkView.aimed = state
            // Not to be lost: the next one may be a long time coming.
            let raw = state.rawValue
            outbox?.send("WalkAim") { try await $0.walkAim(state: raw) }
        }
    }

    /// The thing to use in the middle of the view and in reach, and for a
    /// touchscreen where on it.
    private func walkTarget(_ walk: Walk) -> (hit: ConstructPartHit, screen: SIMD2<Float>?)? {
        guard let ray = buildWorldRay(x: 0.5, y: 0.5), let hit = operableHit(ray) else { return nil }
        let off = ray.origin + ray.dir * Double(hit.distance) - walk.head
        guard (off * off).sum() < Self.walkReach * Self.walkReach else { return nil }
        // Nor behind something that can be lifted out of the way.
        if let thing = liftable(walk), thing.far < Double(hit.distance) { return nil }
        guard isHMI(hit) else { return (hit, nil) }
        // Not its back, nor its frame.
        guard let at = hmi.screenPixel(worldRay: ray, hit: hit, engine: self) else { return nil }
        return (hit, SIMD2(at.px, at.py))
    }

    /// A mouse button with the pointer held: 0 left, 1 right.
    func walkButton(_ button: UInt8, pressed: Bool) {
        guard let walk, walkView.aiming else { return }
        if walk.helm != nil {
            if button == 0, pressed { helmButton(walk) }
            return
        }
        if let panel = walkView.panel {
            if button == 0, pressed { ask(.press(panel.ref, panel.at), by: walk) }
            if button == 1, pressed {
                walkView.panel = nil
                dirty = true
            }
            return
        }
        if walk.hold != nil {
            if pressed { ask(.letGo(throwing: button == 1), by: walk) }
            return
        }
        guard button == 0 else { return }
        if buildActive, buildMode != 3 {
            if pressed { pointerDown(x: 0.5, y: 0.5) } else { pointerUp(x: 0.5, y: 0.5, moved: 0) }
            return
        }
        guard pressed else { return }
        guard let target = walkTarget(walk) else {
            if let thing = liftable(walk) {
                ask(.lift(thing.node), by: walk)
            } else if let ship = helmable(walk) {
                ask(.takeHelm(ship), by: walk)
            }
            return
        }
        if let screen = target.screen {
            walkView.panel = (target.hit.ref, screen)
            dirty = true
        } else if isPLC(target.hit) {
            operate(target.hit, x: 0.5, y: 0.5) // its editor opens here only
        } else {
            ask(.use(target.hit.ref), by: walk)
        }
    }

    /// The mouse moves the cursor on the touchscreen, as fast across the view
    /// as a pointer would go.
    func moveWalkCursor(_ walk: Walk, dx: Float, dy: Float) {
        guard let panel = walkView.panel, let (construct, part) = scene.part(panel.ref) else { return }
        let host = construct.hostNodeId >= 0 ? (worldMatrix(of: construct.hostNodeId) ?? .identity) : .identity
        let at = host.transformPoint(Vec3(construct.cellCenterInHost(part.cell)))
        let off = (at - Vec3(camera.preciseEye)).length
        let screen = ProceduralPartMeshes.hmiScreenRect(cellSize: construct.cellSize)
        let metresPerPixel = 2 * off * tanf(camera.fovY / 2) / Float(max(height, 1))
        let speed = min(max(metresPerPixel * HMILayout.width / (screen.maxX - screen.minX), 0.4), 3)
        walkView.panel?.at = SIMD2(min(max(panel.at.x + dx * speed, 0), HMILayout.width - 1),
                               min(max(panel.at.y + dy * speed, 0), HMILayout.height - 1))
        dirty = true
    }
}

extension ConstructPartHit {
    var ref: PartRef { PartRef(construct: constructId, part: partInstanceId) }
}
