import CLavaForgePhysics
import Foundation
import LavaForgeAPI
import LavaForgeCore
import LavaForgeMath

/// What a player can ask for besides moving and looking (`Walk.press`, `turn`):
/// it is looked into and done at the next tick, in the order it was asked in,
/// so that of two who reach for the same thing one gets it. Whoever is at this
/// screen has no other way to do any of it than somebody elsewhere.
enum PlayerAction {
    case lift(Int32)
    /// What they carry is put down, or thrown where they look.
    case letGo(throwing: Bool)
    case takeHelm(Int32)
    /// Puts the ship they fly down, or has it go on.
    case land(Bool)
    case leaveHelm
    /// Opens or shuts a gate, switches a turbine.
    case use(PartRef)
    /// A press on a touchscreen.
    case press(PartRef, SIMD2<Float>)
}

extension Engine {
    /// The player at this screen. Only what is about the screen goes by it: the
    /// camera, the aim, the editor. The world goes by `players`.
    static let me: Int32 = 1
    var walk: Walk? { player(Self.me) }

    func player(_ id: Int32) -> Walk? { players.first { $0.id == id } }
    /// Who has a thing in their hands.
    func holder(of node: Int32) -> Walk? { players.first { $0.hold?.node == node } }
    func pilot(of ship: Int32) -> Walk? { players.first { $0.helm == ship } }

    /// Puts somebody on the ground under `p`, down to `far` metres.
    func join(_ id: Int32, at p: SIMD3<Double>, looking: Vec3, down far: Double = Walk.reach) throws {
        guard player(id) == nil else { return }
        let solid = solidWorld(), volumes = volumeFrames()
        let up = up(at: p, volumes)
        let next = Walk(id: id, looking: Walk.across(looking, up), in: solid)
        next.up = up
        next.position = p
        surround(solid, volumes, scene.worldMatrices(), falling: syncLoose(solid, scene.worldMatrices()), waiting: true, joining: next)
        try stand(next, above: p, down: far)
    }

    /// `next` has the ground round it already.
    func stand(_ next: Walk, above p: SIMD3<Double>, down far: Double = Walk.reach) throws {
        let fall = next.cast(p, next.up * -Float(far))
        guard fall < 1 else { throw EngineFailure(message: "There is no ground to stand on there") }
        next.position = p - SIMD3<Double>(next.up * (fall * Float(far)))
        next.lastGround = next.position
        next.shown = next.position
        // Always in the same order, whoever came first.
        players.insert(next, at: players.firstIndex { $0.id > next.id } ?? players.count)
        dirty = true
    }

    /// Lets go of everything they had; their ship lands by itself.
    func leave(_ id: Int32) {
        guard let walk = player(id) else { return }
        letGo(walk, throwing: false)
        players.removeAll { $0.id == id }
        asked.removeAll { $0.player == id }
        dirty = true
    }

    func forgetPlayers() {
        players = []
        asked = []
        walkView = WalkView()
    }

    func ask(_ action: PlayerAction, by walk: Walk) { asked.append((walk.id, action)) }

    /// Does what was asked for since the last tick.
    func doAsked() {
        for (id, action) in asked { if let walk = player(id) { perform(action, walk) } }
        asked = []
    }

    /// Nothing that was asked is taken for possible: things have moved since
    /// it was, or somebody else was sooner.
    private func perform(_ action: PlayerAction, _ walk: Walk) {
        dirty = true
        switch action {
        case .lift(let node):
            guard let thing = solid?.loose[node], canLift(node, thing, walk),
                  Vec3(thing.middle - walk.head).length < Walk.armsReach + Float(thing.reach) else { return }
            pickUp(node, walk)
        case .letGo(let throwing): letGo(walk, throwing: throwing)
        case .takeHelm(let ship): if helmable(walk) == ship { takeHelm(ship, walk) }
        case .land(let down): if let id = walk.helm, ships[id]?.engines == true { ships[id]!.landing = down }
        case .leaveHelm: if let id = walk.helm, ships[id]?.engines != true { leaveHelm(walk) }
        case .use(let ref):
            guard reaches(walk, ref) else { return }
            if turnGate(ref) { return }
            if let (_, part) = scene.part(ref), turbineSpec(part) { toggleTurbine(ref) }
        case .press(let ref, let at): if reaches(walk, ref) { hmi.press(ref, at: at, engine: self) }
        }
    }

    /// The nearest of a part can be nearer than its middle, by some metres for
    /// the largest that is used.
    private func reaches(_ walk: Walk, _ ref: PartRef) -> Bool {
        guard let (construct, part) = scene.part(ref) else { return false }
        let host = construct.hostNodeId >= 0 ? worldMatrix(of: construct.hostNodeId) ?? .identity : .identity
        let at = SIMD3<Double>(host.transformPoint(Vec3(construct.cellCenterInHost(part.cell))))
        return Double(Vec3(at - walk.head).length) < Self.walkReach + 6
    }

    // MARK: Aboard

    /// Everybody in a ship goes with it, and looks round with it.
    func carryPlayers(_ solid: SolidWorld) {
        for walk in players {
            guard let id = walk.ship else { continue }
            guard let thing = solid.loose[id], !thing.lost, isShip(id), let ship = ships[id] else {
                alight(walk)
                continue
            }
            let up = thing.turn.matrix.transformDirection(Vec3(0, 1, 0))
            if walk.helm != nil {
                let forward = thing.turn.matrix.transformDirection(Vec3(0, 0, -1))
                walk.position = thing.at + SIMD3<Double>(thing.turn.matrix.transformDirection(ShipModel.helm))
                (walk.heading, walk.facing) = (forward, forward)
                walk.holding = 0.7
            } else if let ride = walk.ride {
                let moved = (thing.turn * ride.turn.conjugate).normalized.matrix
                walk.position = thing.at + SIMD3<Double>(thing.turn.matrix.transformDirection(ride.at))
                walk.heading = Walk.across(moved.transformDirection(walk.heading), up)
                walk.facing = Walk.across(moved.transformDirection(walk.facing), up)
                walk.ride!.turn = thing.turn
                walk.holding = 0
            }
            walk.up = up
            walk.lastGround = walk.position
            walk.walker.velocity = (ship.velocity.x, ship.velocity.y, ship.velocity.z)
            (walk.stride, walk.swim, walk.lean, walk.depth) = (0, 0, 0, 0)
        }
    }

    /// Those who stand in the cabin when it takes off stay where they are in it.
    func seat(in id: Int32, _ thing: Loose) {
        let box = ShipModel.hold, back = thing.turn.conjugate.matrix
        for walk in players where walk.ship == nil {
            let feet = back.transformDirection(Vec3(walk.position - thing.at))
            let p = back.transformDirection(Vec3(walk.position + SIMD3<Double>(walk.up * 0.9) - thing.at))
            guard p.x > box.min.x, p.x < box.max.x, p.y > box.min.y, p.y < box.max.y, p.z > box.min.z, p.z < box.max.z else { continue }
            walk.ride = (id, feet, thing.turn)
        }
    }

    /// They stand on their own feet again.
    func alight(_ walk: Walk) {
        guard walk.ship != nil else { return }
        (walk.helm, walk.ride) = (nil, nil)
        walk.walker = LFWalker()
        walk.up = up(at: walk.position, volumeFrames())
        walk.heading = Walk.across(walk.heading, walk.up)
        walk.facing = Walk.across(walk.facing, walk.up)
        walk.lastGround = walk.position
        dirty = true
    }
}
