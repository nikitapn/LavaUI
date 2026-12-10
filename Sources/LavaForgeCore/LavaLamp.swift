#if canImport(Glibc)
import Glibc
#elseif canImport(Darwin)
import Darwin
#endif

// A lava lamp's wax as a handful of bodies rather than a fluid.
//
// The GPU fluid (FLIP with a density constraint, shaders/fluid_*) keeps wax
// together and moves it with heat, but a lamp's look is a neck a few percent
// of the bottle wide pinching off a plume, and at a grid that runs in real
// time that neck is a few cells — below what a grid can resolve. So this
// models what a lamp is seen to do, with the physics that drives it kept:
//
// - The pool is a thin layer on the floor. The coil heats its core, and when
//   the core is hot enough a plume grows out of it: a head that fills from
//   the pool and rises on a stem, the stem thinning as the head climbs until
//   it snaps at a height that differs each time. What is left of the stem
//   falls back.
// - A free blob has its own heat. Hotter than the crossover it rises, cooler
//   it sinks, against drag; it trades heat with liquid that is a little
//   warmer over the coil than under the cap, slower the bigger it is. So a
//   blob climbs, hangs under the cap while it cools, sinks, may warm and
//   bob back up on the way, and merges into the pool when it lands there.
// - Blobs press against the cap, the glass and each other, stretch into an
//   egg while they move and flatten where they rest. Touching blobs merge
//   only after a long contact, as wax in a lamp does.
//
// Everything is in the volume's own space and conserves the wax's volume.
// It is drawn as bones (Bones.swift): each owner keeps its ids through
// every stage, and `rig` eases the drawn bones toward `targetBones`, so a
// stage can change what it draws without the surface jumping. The surface
// between bones that come close — a blob joining the pool — is the field's.
// The knobs are `FluidParams`', so the same sliders work for either model.

public struct LavaLampModel: Sendable {
    /// A free blob of wax.
    public struct Body: Equatable, Sendable {
        /// Its bones' ids: `id` for the blob, `id + 1` for the rim under a
        /// young head. A plume's head keeps its id when it lets go, and a
        /// knob its own when it drips, so neither is a new shape.
        public var id: UInt32 = 0
        public var position: Vec3
        public var velocity: Vec3
        public var volume: Float
        public var temperature: Float
        /// Vertical over horizontal radius: above 1 an egg, below a lens.
        public var stretch: Float = 1
        /// How fast `stretch` is changing: the shape is a damped spring,
        /// so a blob that lets go as a disk wobbles through an egg before it
        /// settles, as a drop of low surface tension does.
        var stretchRate: Float = 0
        /// Seconds since it let go of its stem.
        var age: Float = 100
        /// How long it has been pressed against another blob.
        var contact: Float = 0
        /// Landing in the pool: its volume is draining into it.
        var merging = false

        /// The horizontal and vertical radii of a body of this volume.
        public var radii: (horizontal: Float, vertical: Float) {
            let s = max(stretch, 0.2)
            let r = cbrtf(3 * volume / (4 * .pi * s))
            return (r, r * s)
        }
    }

    /// The plume growing out of the pool, and what is left of its stem.
    struct Plume: Sendable {
        var head: Body
        /// The stem's bones: the rod and the foot where it flares into the pool.
        var stemID: UInt32
        /// Where its stem meets the pool, on the floor.
        var base: SIMD2<Float>
        /// The head's volume when it lets go.
        var targetVolume: Float
        /// How far above the pool's surface it lets go.
        var detachHeight: Float
    }

    /// The stem a head left behind. It stands a moment as a point; the wax
    /// still running up it gathers at the tip into a knob that sags on a
    /// thinning neck and lets go as a small blob of its own; then what is
    /// left slides back into the pool. Not every stem makes a knob.
    struct Remnant: Sendable {
        enum Phase: Sendable { case standing, knob, retracting }
        /// The plume's stem's, carried on.
        var stemID: UInt32
        var knobID: UInt32
        var base: SIMD2<Float>
        var top: Float
        /// Its tip's radius, and its flare's where it meets the pool.
        var radius: Float
        var baseRadius: Float
        /// The stem as it was drawn the moment the head let go — its top and
        /// its tip — which it eases from, so the snap is not a jump.
        var snapTop: Float
        var snapTip: Float
        var temperature: Float
        var phase: Phase = .standing
        /// Seconds in the current phase.
        var age: Float = 0
        var standSeconds: Float
        /// The knob's wax, taken from the pool, and what it grows to (0: none).
        var knobVolume: Float = 0
        var knobTarget: Float
        /// The neck under the knob, 1 as wide as the stem, 0 parted.
        var neck: Float = 1
    }

    public let box: Box
    public private(set) var bodies: [Body] = []
    public private(set) var poolVolume: Float
    public private(set) var poolTemperature: Float
    /// The pool's core over the coil, which a plume grows out of.
    public private(set) var coreTemperature: Float
    var plume: Plume?
    var remnant: Remnant?
    var rng: SplitMix
    public private(set) var time: Float = 0
    /// The scenarios a plume plays (LampClip.swift); none, and the plume is
    /// the built-in one, `growPlume` and `updateRemnant`.
    public private(set) var clips: [LampClip]
    /// What an editor has asked to see instead of the lamp's own choice.
    public private(set) var audition: Audition = .off

    /// An editor's hold on which clip plays.
    public enum Audition: Equatable, Sendable {
        /// The lamp picks its clips itself.
        case off
        /// `clip` stands still at `time`: its bones as keyed there, nothing
        /// released — for scrubbing.
        case hold(clip: String, time: Float)
        /// `clip` plays from `from`, now, whatever the pool says; then again
        /// if `loop`, else the lamp goes back to choosing.
        case play(clip: String, from: Float, loop: Bool)
    }

    /// The clip playing and how far in, in its own seconds.
    public var playback: (clip: String, time: Float)? {
        playing.map { ($0.clip.name, $0.t) }
    }
    var playing: Playing?
    /// The crossover the last step ran with, for a clip bone's `heat`.
    var crossover: Float

    /// A clip being played out of the pool.
    struct Playing: Sendable {
        var clip: LampClip
        /// Seconds into it, at the clip's own pace.
        var t: Float = 0
        var base: SIMD2<Float>
        /// Clip units to the volume's: the half-width times this playing's
        /// scale.
        var unit: Float
        var ids: [String: UInt32]
        var released: Set<String> = []
        /// Wax the bones to be released hold, already taken from the pool.
        var reserved: Float = 0
        /// Where each bone's middle was last step, for a release's velocity.
        var last: [String: Vec3] = [:]
    }

    /// The next id to hand out; each owner takes four.
    var nextID: UInt32 = 16
    /// The bones as drawn.
    public private(set) var rig = BoneRig()

    static let poolID: UInt32 = 1
    static let coreID: UInt32 = 2

    mutating func newID() -> UInt32 {
        defer { nextID &+= 4 }
        return nextID
    }

    /// The most free blobs at once; a plume waits while there are this many.
    static let maxBodies = 5
    static let remnantSeconds: Float = 1.4

    /// A lamp in `box` (a volume's box: the bottle's inside, floor at
    /// min.y). `seed` makes the run reproducible.
    public init(box: Box, crossover: Float = 0.43, seed: UInt64 = 1, clips: [LampClip] = []) {
        self.box = box
        self.clips = clips
        self.crossover = crossover
        rng = SplitMix(seed: seed)
        let blob = Self.typicalVolume(box)
        poolVolume = 3.0 * blob
        poolTemperature = crossover - 0.08
        coreTemperature = crossover - 0.02
        // A lamp seen warm: one blob hanging under the cap, one on its way
        // down, the pool about to send up another.
        let h = box.max.y - box.min.y
        let c = center
        bodies = [
            Body(id: 4, position: Vec3(c.x + 0.04 * halfWidth, box.min.y + 0.84 * h, c.y - 0.03 * halfWidth),
                 velocity: .zero, volume: 1.3 * blob, temperature: crossover + 0.03),
            Body(id: 8, position: Vec3(c.x - 0.12 * halfWidth, box.min.y + 0.55 * h, c.y + 0.08 * halfWidth),
                 velocity: Vec3(0, -0.03, 0), volume: 0.9 * blob, temperature: crossover - 0.06),
        ]
    }

    // MARK: - Geometry

    var height: Float { box.max.y - box.min.y }
    var halfWidth: Float { 0.5 * min(box.max.x - box.min.x, box.max.z - box.min.z) }
    var center: SIMD2<Float> {
        SIMD2((box.min.x + box.max.x) * 0.5, (box.min.z + box.max.z) * 0.5)
    }
    /// Under the cap's glass.
    var ceiling: Float { box.max.y - 0.02 * height }

    /// A blob's volume when nothing has grown or merged it.
    static func typicalVolume(_ box: Box) -> Float {
        let r = 0.34 * 0.5 * min(box.max.x - box.min.x, box.max.z - box.min.z)
        return 4 / 3 * .pi * r * r * r
    }

    /// The inside radius of the bottle at height `y`, the lathe profile of
    /// Examples/ForgeDemo/Assets/make_lamp.py — the same curve as
    /// `bottleRadius` in shaders/volume_common.glsl: a cubic Hermite through
    /// the table, with slopes from the neighbouring points.
    public func bottleRadius(atY y: Float) -> Float {
        let t = min(max((y - box.min.y) / max(height, 1e-4), 0), 1)
        let ts: [Float] = [0.00, 0.08, 0.22, 0.36, 0.55, 0.73, 0.89, 1.00]
        let rs: [Float] = [0.76, 0.90, 0.96, 0.95, 0.86, 0.72, 0.57, 0.46]
        var i = 0
        while i < 6 && t > ts[i + 1] { i += 1 }
        let h = ts[i + 1] - ts[i]
        let m0 = i == 0 ? (rs[1] - rs[0]) / (ts[1] - ts[0])
                        : (rs[i + 1] - rs[i - 1]) / (ts[i + 1] - ts[i - 1])
        let m1 = i == 6 ? (rs[7] - rs[6]) / (ts[7] - ts[6])
                        : (rs[i + 2] - rs[i]) / (ts[i + 2] - ts[i])
        let x = (t - ts[i]) / h
        let x2 = x * x, x3 = x2 * x
        let a = (2 * x3 - 3 * x2 + 1) * rs[i] + (x3 - 2 * x2 + x) * h * m0
        let b = (-2 * x3 + 3 * x2) * rs[i + 1] + (x3 - x2) * h * m1
        return (a + b) * halfWidth
    }

    /// The pool's surface: its volume spread over the floor.
    public var poolTop: Float {
        let r = bottleRadius(atY: box.min.y)
        return box.min.y + poolVolume / (.pi * r * r * 0.85)
    }

    /// All the wax there is, which nothing changes.
    public var totalVolume: Float {
        poolVolume + bodies.reduce(0) { $0 + $1.volume } + (plume?.head.volume ?? 0)
            + (remnant?.knobVolume ?? 0) + (playing?.reserved ?? 0)
    }

    // MARK: - Stepping

    /// Advances `dt` seconds (in steps of at most a 60th, and at most a
    /// tenth of a second in all: a stall is not a reason to jump).
    public mutating func step(_ dt: Float, _ p: FluidParams) {
        let total = min(max(dt, 0), 0.1)
        var left = total
        while left > 1e-5 {
            let h = min(left, 1.0 / 60)
            substep(h, p)
            left -= h
        }
        // Paused (no time at all), the bones go straight where they are
        // asked: an editor scrubbing a held clip must see the pose it
        // chose, and a paused engine draws only the frames it is asked for.
        rig.follow(targetBones, dt: total > 0 ? total : 1)
    }

    mutating func substep(_ h: Float, _ p: FluidParams) {
        time += h
        let crossover = p.crossoverTemp
        let heater = max(p.heaterPower, 0)

        // The pool sits a little under the crossover; its core, over the
        // coil, warms toward hot and gives some back to the pool.
        poolTemperature += h * 0.05 * ((crossover - 0.08) - poolTemperature)
        coreTemperature += h * (0.03 * heater * (1 - coreTemperature)
            - 0.04 * (coreTemperature - poolTemperature))

        self.crossover = crossover
        if clips.isEmpty {
            growPlume(h, p)
            if plume == nil, remnant == nil, bodies.count < Self.maxBodies,
               coreTemperature > crossover + 0.12, poolVolume > 2.2 * Self.typicalVolume(box) {
                startPlume(crossover)
            }
            updateRemnant(h)
        } else {
            playClip(h, p)
            if playing == nil, audition == .off, bodies.count < Self.maxBodies,
               coreTemperature > crossover + 0.12 {
                startClip()
            }
        }

        for i in bodies.indices { moveBody(i, h, p) }
        collideBodies(h)
        bodies.removeAll { $0.volume < 1e-6 }
    }

    // MARK: - Clips

    mutating func startClip() {
        func weight(_ c: LampClip) -> Float { c.keys.isEmpty ? 0 : max(c.weight ?? 1, 0) }
        let total = clips.reduce(0) { $0 + weight($1) }
        guard total > 0 else { return }
        var pick = rng.uniform(0, total)
        var clip = clips.last { weight($0) > 0 }!
        for c in clips where weight(c) > 0 {
            pick -= weight(c)
            if pick <= 0 { clip = c; break }
        }
        let unit = unit(for: clip)
        // Only if the pool has the wax for it, and keeps its floor covered.
        let needs = clip.releasedVolume * unit * unit * unit
        let releases = clip.releases?.count ?? 0
        guard poolVolume - needs > 1.2 * Self.typicalVolume(box),
              bodies.count + releases <= Self.maxBodies + 1 else { return }
        begin(clip, unit: unit, at: 0)
    }

    mutating func unit(for clip: LampClip) -> Float {
        let range = clip.scale ?? [1, 1]
        let lo = range.first ?? 1, hi = range.count > 1 ? range[1] : lo
        return halfWidth * rng.uniform(min(lo, hi), max(lo, hi))
    }

    /// Starts `clip` at `t`; a release before `t` is taken as done.
    mutating func begin(_ clip: LampClip, unit: Float, at t: Float) {
        let wander = 0.10 * halfWidth
        let base = center + SIMD2(rng.uniform(-wander, wander), rng.uniform(-wander, wander))
        var ids: [String: UInt32] = [:]
        for name in clip.boneNames { ids[name] = newID() }
        var play = Playing(clip: clip, t: t, base: base, unit: unit, ids: ids)
        if case .play = audition {
            for r in clip.releases ?? [] where r.time < t { play.released.insert(r.bone) }
        }
        playing = play
    }

    /// Stops the clip playing, giving back the wax it held.
    mutating func endClip() {
        guard let play = playing else { return }
        poolVolume += play.reserved
        playing = nil
    }

    /// Replaces the clips — an editor's edit — without starting the lamp
    /// over: a clip playing carries on as its new version, its bones under
    /// the ids they had.
    public mutating func setClips(_ new: [LampClip]) {
        clips = new
        guard var play = playing else { return }
        guard let clip = new.first(where: { $0.name == play.clip.name }), !clip.keys.isEmpty else {
            endClip()
            return
        }
        play.clip = clip
        for name in clip.boneNames where play.ids[name] == nil { play.ids[name] = newID() }
        playing = play
    }

    /// Takes the choice of clip from the lamp (`audition`), or gives it back.
    public mutating func setAudition(_ next: Audition) {
        let was = audition
        audition = next
        switch next {
        case .off:
            if case .hold = was { endClip() }
        case .hold(let name, let t):
            guard let clip = clips.first(where: { $0.name == name }), !clip.keys.isEmpty else {
                audition = .off
                return
            }
            if var play = playing, play.clip.name == name, case .hold = was {
                play.t = t
                playing = play
            } else {
                endClip()
                begin(clip, unit: unit(for: clip), at: t)
            }
        case .play(let name, let from, _):
            guard let clip = clips.first(where: { $0.name == name }), !clip.keys.isEmpty else {
                audition = .off
                return
            }
            endClip()
            begin(clip, unit: unit(for: clip), at: from)
        }
    }

    /// Where a clip's point is in the volume: from the plume's base on the
    /// pool's surface as it is now.
    func place(_ local: Vec3, _ play: Playing) -> Vec3 {
        Vec3(play.base.x, poolTop, play.base.y) + local * play.unit
    }

    func clipTemperature(_ pose: LampClip.Pose) -> Float {
        pose.heat.map { crossover + $0 } ?? coreTemperature
    }

    mutating func playClip(_ h: Float, _ p: FluidParams) {
        guard var play = playing else { return }
        var held = false
        if case .hold = audition { held = true }
        // More heat under it, a quicker plume.
        if !held { play.t += h * min(max(p.heaterPower / 1.5, 0.3), 2) }
        // It carries the core's heat away with it.
        coreTemperature -= h * 0.03 * (coreTemperature - poolTemperature)

        // What is to be released is taken from the pool as it grows.
        let cube = play.unit * play.unit * play.unit
        var reserved: Float = 0
        for r in play.clip.releases ?? [] where !play.released.contains(r.bone) {
            reserved += (play.clip.pose(of: r.bone, at: play.t)?.ballVolume ?? 0) * cube
        }
        poolVolume -= reserved - play.reserved
        play.reserved = reserved

        for r in play.clip.releases ?? [] where !held && r.time <= play.t && !play.released.contains(r.bone) {
            play.released.insert(r.bone)
            guard let pose = play.clip.pose(of: r.bone, at: play.t), let id = play.ids[r.bone] else { continue }
            let volume = pose.ballVolume * cube
            play.reserved -= volume
            guard volume > 1e-7 else { continue }
            let position = place(pose.at, play)
            let velocity = play.last[r.bone].map { (position - $0) / max(h, 1e-4) } ?? .zero
            bodies.append(Body(
                id: id, position: position, velocity: velocity, volume: volume,
                temperature: clipTemperature(pose), stretch: pose.squash,
                age: r.roll == true ? 0 : Self.rollSeconds))
        }
        for name in play.clip.boneNames where !play.released.contains(name) {
            if let pose = play.clip.pose(of: name, at: play.t) { play.last[name] = place(pose.at, play) }
        }

        if !held, play.t >= play.clip.length {
            // What was held for a release that never came goes back.
            poolVolume += play.reserved
            coreTemperature = poolTemperature + 0.02
            playing = nil
            if case .play(let name, _, let loop) = audition {
                if loop, let clip = clips.first(where: { $0.name == name }) {
                    begin(clip, unit: unit(for: clip), at: 0)
                } else {
                    audition = .off
                }
            }
            return
        }
        playing = play
    }

    mutating func startPlume(_ crossover: Float) {
        let blob = Self.typicalVolume(box)
        let wander = 0.10 * halfWidth
        let base = center + SIMD2(rng.uniform(-wander, wander), rng.uniform(-wander, wander))
        let start = 0.12 * blob
        poolVolume -= start
        let head = Body(
            id: newID(), position: Vec3(base.x, poolTop, base.y), velocity: .zero,
            volume: start, temperature: coreTemperature, stretch: 0.9)
        plume = Plume(
            head: head, stemID: newID(), base: base,
            targetVolume: blob * rng.uniform(0.7, 1.5),
            detachHeight: height * rng.uniform(0.30, 0.45))
    }

    mutating func growPlume(_ h: Float, _ p: FluidParams) {
        guard var plume else { return }
        // The head fills from the pool, faster with more heat under it.
        let fill = min(plume.targetVolume / 7 * max(p.heaterPower, 0.2) * h,
                       max(plume.targetVolume - plume.head.volume, 0),
                       // The pool never drains: a lamp's floor is always covered.
                       max(poolVolume - 1.2 * Self.typicalVolume(box), 0))
        plume.head.volume += fill
        poolVolume -= fill
        plume.head.temperature += h * 0.5 * (coreTemperature - plume.head.temperature)
        // It carries the core's heat away with it.
        coreTemperature -= h * 0.03 * (coreTemperature - poolTemperature)

        // Held back by its stem: half a free blob's pace.
        let lift = max(p.buoyancy * (plume.head.temperature - p.crossoverTemp), 0.02)
        let speed = 0.5 * lift / max(p.liquidDrag, 0.2)
        let (_, ry) = plume.head.radii
        let floorOfHead = max(poolTop, plume.head.position.y - ry)
        plume.head.position.y = max(plume.head.position.y, poolTop + ry * 0.4) + speed * h
        plume.head.position.x += (plume.base.x - plume.head.position.x) * min(h * 2, 1)
        plume.head.position.z += (plume.base.y - plume.head.position.z) * min(h * 2, 1)
        plume.head.velocity = Vec3(0, speed, 0)
        // A mushroom: the liquid it pushes up through stops on top of it
        // and presses it flat, and wax fed up the stem spreads it from
        // below, so the head widens into a disk the faster it is fed.
        let progress = min((floorOfHead - poolTop) / plume.detachHeight, 1)
        plume.head.stretch = 0.85 - 0.25 * progress

        if floorOfHead - poolTop >= plume.detachHeight {
            // The neck snaps: the head is a blob of its own, the stem falls.
            var free = plume.head
            free.velocity = Vec3(0, speed * 1.4, 0)
            free.age = 0
            free.stretchRate = 0
            bodies.append(free)
            let knob = rng.uniform(0, 1) < 0.75 && bodies.count < Self.maxBodies
            // The thread under the head snaps back into the column, so what
            // stands is shorter than the head was high, and blunter.
            let flare = stemRadius(plume, at: 0)
            let neck = stemRadius(plume, at: 1)
            remnant = Remnant(
                stemID: plume.stemID, knobID: newID(),
                base: plume.base, top: poolTop + 0.72 * (floorOfHead - poolTop),
                radius: max(neck, 0.2 * flare), baseRadius: flare,
                snapTop: stemTop(plume), snapTip: neck,
                temperature: free.temperature,
                standSeconds: rng.uniform(1.3, 2.0),
                knobTarget: knob ? Self.typicalVolume(box) * rng.uniform(0.06, 0.14) : 0)
            coreTemperature = poolTemperature + 0.02
            self.plume = nil
            return
        }
        self.plume = plume
    }

    mutating func updateRemnant(_ h: Float) {
        guard var r = remnant else { return }
        r.age += h
        switch r.phase {
        case .standing:
            // Wax still runs up it, so the point creeps up a little more.
            r.top += h * 0.03 * height * max(1 - r.age / r.standSeconds, 0)
            if r.age >= r.standSeconds {
                r.phase = r.knobTarget > 0 ? .knob : .retracting
                r.age = 0
            }
        case .knob:
            let fill = min(r.knobTarget / 2.2 * h, r.knobTarget - r.knobVolume,
                           max(poolVolume - 1.2 * Self.typicalVolume(box), 0))
            r.knobVolume += fill
            poolVolume -= fill
            // Once the knob is heavy enough the neck under it draws thin.
            if r.knobVolume > 0.6 * r.knobTarget || r.age > 4 {
                r.neck -= h / 1.1
            }
            if r.neck <= 0 {
                if r.knobVolume > 0 {
                    let (c, _, _) = knob(r)
                    bodies.append(Body(
                        id: r.knobID, position: c, velocity: Vec3(0, 0.02, 0), volume: r.knobVolume,
                        temperature: r.temperature, stretch: Self.knobStretch, age: Self.rollSeconds))
                }
                r.knobVolume = 0
                r.phase = .retracting
                r.age = 0
            }
        case .retracting:
            if r.age >= Self.remnantSeconds {
                remnant = nil
                return
            }
        }
        remnant = r
    }

    /// A knob hangs a little long, as a drop does.
    static let knobStretch: Float = 1.2

    /// Where the knob is and its radii. It sits on the point at first and
    /// sinks over it as it fills — wax heavier than the liquid it hangs in
    /// once it is away from the coil — so the point ends up inside it.
    func knob(_ r: Remnant) -> (center: Vec3, radius: Float, radiusY: Float) {
        let kr = cbrtf(3 * max(r.knobVolume, 1e-9) / (4 * .pi * Self.knobStretch))
        let kry = kr * Self.knobStretch
        let f = min(r.knobVolume / max(r.knobTarget, 1e-9), 1)
        let y = r.top + kry * (0.85 - 0.45 * f) + 0.35 * kry * (1 - r.neck)
        return (Vec3(r.base.x, y, r.base.y), kr, kry)
    }

    /// Where the stem being drawn ends, inside the head.
    func stemTop(_ plume: Plume) -> Float {
        plume.head.position.y - 0.6 * plume.head.radii.vertical
    }

    static let snapSeconds: Float = 1.0

    /// The stem's radius a fraction `t` of the way from the pool (0) to the
    /// head (1): a trumpet at the pool, a neck under the head that thins as
    /// the head climbs.
    func stemRadius(_ plume: Plume, at t: Float) -> Float {
        let (r, ry) = plume.head.radii
        let climbed = min(max((plume.head.position.y - ry - poolTop) / plume.detachHeight, 0), 1)
        let neck = r * (0.42 * (1 - climbed) + 0.10)
        let flare = r * 0.75
        let s = t * t * (3 - 2 * t)
        return flare + (neck - flare) * s
    }

    /// Liquid temperature at height `y`: under the crossover everywhere,
    /// but warmest at the top, where the liquid's own convection carries the
    /// coil's heat. Were it over the crossover anywhere, a blob would find
    /// the height where the two agree and hover there for good (they did,
    /// all six at once); the only heat that lifts wax is the coil's, carried
    /// up by the plume. Warm up there, a blob under the cap cools toward
    /// neutral only slowly and hangs, as a lamp's do; the cooler liquid
    /// below hurries it once it has let go.
    func ambient(atY y: Float, crossover: Float) -> Float {
        let t = min(max((y - box.min.y) / height, 0), 1)
        return crossover - 0.07 + 0.05 * t
    }

    mutating func moveBody(_ i: Int, _ h: Float, _ p: FluidParams) {
        var b = bodies[i]
        let reference = cbrtf(Self.typicalVolume(box) * 3 / (4 * .pi))
        var (r, ry) = b.radii

        if b.merging {
            // Settling into the pool over a few seconds, giving it its wax
            // faster the deeper it is in. Snapping it down to the surface
            // on landing made it vanish into the pool between two frames.
            let submerged = min(max((poolTop - (b.position.y - ry)) / max(2 * ry, 1e-4), 0), 1)
            var drain = b.volume * h * (0.15 + 0.9 * submerged)
            if b.volume - drain < 0.03 * Self.typicalVolume(box) { drain = b.volume }
            b.volume -= drain
            poolVolume += drain
            poolTemperature += (b.temperature - poolTemperature) * min(drain / max(poolVolume, 1e-6), 1)
            b.velocity.y += h * (-0.04 - 2 * b.velocity.y)
            b.velocity.x *= max(1 - 2 * h, 0)
            b.velocity.z *= max(1 - 2 * h, 0)
            b.position += b.velocity * h
            // It spreads as it goes in.
            b.stretchRate += h * (6 * (0.55 - b.stretch) - 3 * b.stretchRate)
            b.stretch = min(max(b.stretch + h * b.stretchRate, 0.3), 1.8)
            keepInsideGlass(&b)
            bodies[i] = b
            return
        }
        b.age += h

        // Heat: toward the liquid around it, slower the bigger it is; and
        // under the cap, toward the room through the glass.
        let surfaceRate = 0.05 * reference / max(r, 1e-3)
        b.temperature += h * surfaceRate * (ambient(atY: b.position.y, crossover: p.crossoverTemp) - b.temperature)
        let atCap = b.position.y + ry >= ceiling - 0.01 * height
        if atCap {
            // Gently: a lamp's blobs hang up there a long while.
            b.temperature += h * 0.02 * p.glassCooling * (p.roomTemp - b.temperature)
        }

        // Buoyancy against drag, and a slow sideways drift.
        let lift = p.buoyancy * (b.temperature - p.crossoverTemp)
        let drag = max(p.liquidDrag, 0.2)
        b.velocity.y += h * (lift - drag * b.velocity.y)
        let wander = SIMD2(rng.uniform(-1, 1), rng.uniform(-1, 1)) * 0.02
        b.velocity.x += h * (wander.x - drag * b.velocity.x)
        b.velocity.z += h * (wander.y - drag * b.velocity.z)
        b.position += b.velocity * h

        // Shape: an egg while it moves, round at rest, a lens under the cap.
        let moving = min(abs(b.velocity.y) / 0.12, 1)
        var target: Float = 1 + 0.22 * moving
        if atCap { target = 0.72 }
        // Surface tension pulls toward the target and the liquid damps it:
        // underdamped, so a fresh disk overshoots into an egg once.
        b.stretchRate += h * (5 * (target - b.stretch) - 2 * b.stretchRate)
        b.stretch = min(max(b.stretch + h * b.stretchRate, 0.35), 1.8)
        (r, ry) = b.radii

        // The cap and the glass.
        if b.position.y + ry > ceiling {
            b.position.y = ceiling - ry
            b.velocity.y = min(b.velocity.y, 0)
        }
        keepInsideGlass(&b)

        // The pool: a sinking blob that reaches it joins it; a rising one
        // rests on it.
        let bottom = b.position.y - ry
        if bottom <= poolTop {
            if b.velocity.y <= 0, b.temperature < p.crossoverTemp + 0.02 {
                b.merging = true
            } else {
                b.position.y = poolTop + ry
                b.velocity.y = max(b.velocity.y, 0)
            }
        }
        bodies[i] = b
    }

    /// Keeps a blob's middle far enough from the glass that it only just
    /// touches it, and takes away what of its velocity went outwards.
    func keepInsideGlass(_ b: inout Body) {
        let r = b.radii.horizontal
        let c = center
        var radial = SIMD2(b.position.x - c.x, b.position.z - c.y)
        let d = (radial * radial).sum().squareRoot()
        let room = max(bottleRadius(atY: b.position.y) - 0.9 * r, 0)
        guard d > room, d > 1e-6 else { return }
        radial *= room / d
        b.position.x = c.x + radial.x
        b.position.z = c.y + radial.y
        let n = radial / max(room, 1e-6)
        let vn = b.velocity.x * n.x + b.velocity.z * n.y
        if vn > 0 {
            b.velocity.x -= vn * n.x
            b.velocity.z -= vn * n.y
        }
    }

    /// Blobs press against each other and part again; held together long
    /// enough, they merge.
    mutating func collideBodies(_ h: Float) {
        var merged = Set<Int>()
        for i in bodies.indices where !bodies[i].merging {
            for j in bodies.indices where j > i && !bodies[j].merging && !merged.contains(j) && !merged.contains(i) {
                let ri = cbrtf(bodies[i].volume * 3 / (4 * .pi))
                let rj = cbrtf(bodies[j].volume * 3 / (4 * .pi))
                var delta = bodies[j].position - bodies[i].position
                // Measured in each one's own shape: vertical distance counts
                // for less when they are eggs.
                delta.y /= max(0.5 * (bodies[i].stretch + bodies[j].stretch), 0.3)
                let d = max((delta * delta).sum().squareRoot(), 1e-5)
                // A little apart, so the metaballs touch rather than bridge.
                let reach = (ri + rj) * 1.1
                guard d < reach else {
                    continue
                }
                bodies[i].contact += h
                bodies[j].contact += h
                // Not past twice a blob's size: under the cap, merging every
                // pair that rested together grew one slab the width of the
                // bottle, where a lamp's big blobs press together and stay two.
                if bodies[i].contact > 9 && bodies[j].contact > 9,
                   bodies[i].volume + bodies[j].volume <= 2 * Self.typicalVolume(box) {
                    // Into the bigger: the merged blob stands at their
                    // middle by volume, so the bigger moves least, and a
                    // drawn blob that jumped there would visibly slide.
                    let (keep, gone) = bodies[i].volume >= bodies[j].volume ? (i, j) : (j, i)
                    merge(into: keep, from: gone)
                    merged.insert(gone)
                    continue
                }
                let n = delta / d
                let push = (reach - d) * 0.5 * min(h * 8, 1)
                let wi = bodies[j].volume / (bodies[i].volume + bodies[j].volume)
                bodies[i].position -= n * push * wi
                bodies[j].position += n * push * (1 - wi)
                let vRel = ((bodies[j].velocity - bodies[i].velocity) * n).sum()
                if vRel < 0 {
                    bodies[i].velocity += n * vRel * 0.5
                    bodies[j].velocity -= n * vRel * 0.5
                }
            }
        }
        for i in bodies.indices { bodies[i].contact = max(bodies[i].contact - h * 0.5, 0) }
        if !merged.isEmpty {
            bodies = bodies.enumerated().filter { !merged.contains($0.offset) }.map(\.element)
        }
    }

    mutating func merge(into i: Int, from j: Int) {
        let a = bodies[i], b = bodies[j]
        let v = a.volume + b.volume
        bodies[i].position = (a.position * a.volume + b.position * b.volume) / v
        bodies[i].velocity = (a.velocity * a.volume + b.velocity * b.volume) / v
        bodies[i].temperature = (a.temperature * a.volume + b.temperature * b.volume) / v
        bodies[i].volume = v
        bodies[i].contact = 0
    }

    // MARK: - Drawing

    /// The bones as drawn this frame, eased toward `targetBones`.
    public var bones: [Bone] { rig.bones }

    /// Where the bones should be now: the pool, the plume's head and stem,
    /// the stem it left and its knob, and every free blob.
    public var targetBones: [Bone] {
        var out: [Bone] = []
        let floorR = bottleRadius(atY: box.min.y)
        let depth = poolTop - box.min.y
        // The pool: a wide lens centred on the floor, so half of it is below
        // the box and the floor closes it; the glass flattens its rim.
        out.append(.ball(id: Self.poolID, center: Vec3(center.x, box.min.y, center.y),
                         radius: floorR * 1.15, radiusY: max(depth * 1.25, 0.01),
                         temperature: poolTemperature))
        // Hotter over the coil.
        out.append(.ball(id: Self.coreID, center: Vec3(center.x, box.min.y, center.y),
                         radius: floorR * 0.45, radiusY: max(depth * 1.45, 0.01),
                         temperature: coreTemperature))

        if let play = playing {
            for name in play.clip.boneNames where !play.released.contains(name) {
                guard let pose = play.clip.pose(of: name, at: play.t), let id = play.ids[name] else { continue }
                out.append(Bone(
                    id: id, start: place(pose.at, play), end: place(pose.to, play),
                    radius: pose.radius * play.unit, endRadius: pose.endRadius * play.unit,
                    middleRadii: pose.middleRadii * play.unit, squash: pose.squash, temperature: clipTemperature(pose)))
            }
        }

        if let plume {
            out.append(contentsOf: Self.bones(of: plume.head))
            let ry = plume.head.radii.vertical
            let climbed = min(max((plume.head.position.y - ry - poolTop) / plume.detachHeight, 0), 1)
            out.append(contentsOf: Self.roll(under: plume.head, amount: climbed))
            out.append(contentsOf: stem(
                id: plume.stemID, base: plume.base,
                topXZ: SIMD2(plume.head.position.x, plume.head.position.z),
                top: stemTop(plume), flare: stemRadius(plume, at: 0), tip: stemRadius(plume, at: 1),
                temperature: plume.head.temperature))
        }

        if let remnant {
            var top = remnant.top
            var tip = remnant.radius
            var flare = remnant.baseRadius
            switch remnant.phase {
            case .standing:
                // The thread snapping back: from the plume's stem to a point.
                let e0 = min(remnant.age / Self.snapSeconds, 1)
                let e = e0 * e0 * (3 - 2 * e0)
                top = remnant.snapTop + (remnant.top - remnant.snapTop) * e
                tip = remnant.snapTip + (remnant.radius - remnant.snapTip) * e
            case .knob:
                // The neck under the knob draws thin.
                tip *= 0.25 + 0.75 * remnant.neck
            case .retracting:
                // Sliding back down, thinning as it goes.
                let f = min(remnant.age / Self.remnantSeconds, 1)
                top = poolTop + (remnant.top - poolTop) * (1 - f) * (1 - f)
                tip *= 1 - f
                flare *= 1 - f
            }
            out.append(contentsOf: stem(
                id: remnant.stemID, base: remnant.base, topXZ: remnant.base,
                top: top, flare: flare, tip: tip, temperature: remnant.temperature))
            if remnant.knobVolume > 0 {
                let (c, kr, kry) = knob(remnant)
                out.append(.ball(id: remnant.knobID, center: c, radius: kr, radiusY: kry,
                                 temperature: remnant.temperature))
            }
        }

        for b in bodies {
            out.append(contentsOf: Self.bones(of: b))
            if !b.merging, b.age < Self.rollSeconds {
                let f = b.age / Self.rollSeconds
                out.append(contentsOf: Self.roll(under: b, amount: (1 - f) * (1 - f)))
            }
        }
        // Drawn by how much they glow, not by temperature.
        for i in out.indices { out[i].temperature = glow(out[i].temperature) }
        return out
    }

    /// A temperature as a bone's glow (`Bone.temperature`, 0…1): what the
    /// wax's colour says about its age. A blob leaves the plume about 0.15
    /// over the crossover and cools in a minute to a little under it; the
    /// pool sits 0.08 under. Read raw, all of that is a band of 0.2 the
    /// colour could not tell apart, and a ball fresh off the plume looked
    /// as old as one that had hung under the cap for a minute.
    func glow(_ temperature: Float) -> Float {
        min(max((temperature - (crossover - 0.07)) / 0.22, 0), 1)
    }

    static func bones(of b: Body) -> [Bone] {
        let (r, ry) = b.radii
        return [.ball(id: b.id, center: b.position, radius: r, radiusY: ry, temperature: b.temperature)]
    }

    /// A stem from the pool up to `top`: a rod tapering to `tip`, and a foot
    /// where it flares into the pool. The plume's and the one it leaves are
    /// the same two bones under the same ids.
    func stem(id: UInt32, base: SIMD2<Float>, topXZ: SIMD2<Float>, top: Float,
              flare: Float, tip: Float, temperature: Float) -> [Bone] {
        let bottom = poolTop - 0.3 * (poolTop - box.min.y)
        let length = max(top - bottom, 0)
        // A trumpet: the radius falls off as (1 − t)², so the stem flares
        // into the pool and curves in to its neck, where a straight taper
        // was a cone.
        func at(_ t: Float) -> Float { tip + (flare - tip) * (1 - t) * (1 - t) }
        return [
            .curve(id: id, from: Vec3(base.x, bottom, base.y),
                   to: Vec3(topXZ.x, bottom + length, topXZ.y),
                   profile: SIMD4(at(0), at(1.0 / 3), at(2.0 / 3), at(1)),
                   temperature: temperature),
            .ball(id: id + 1, center: Vec3(base.x, poolTop, base.y),
                  radius: flare * 1.4, radiusY: min(flare * 0.6, 0.25 * length + 1e-3),
                  temperature: temperature),
        ]
    }

    static let rollSeconds: Float = 3

    /// The rim a rising head rolls up under itself — the liquid it climbs
    /// through runs down round its edge and curls the wax there under, so a
    /// young head is a cap over a wider, flatter ring: a mushroom. Drawn,
    /// not simulated; it fades as the blob rounds off.
    static func roll(under b: Body, amount: Float) -> [Bone] {
        guard amount > 0.02 else { return [] }
        let (r, ry) = b.radii
        return [.ball(
            id: b.id + 1, center: b.position - Vec3(0, ry * 0.55 * amount, 0),
            radius: r * (1 + 0.08 * amount), radiusY: ry * (1 - 0.45 * amount),
            temperature: b.temperature)]
    }
}

/// A small deterministic generator, so a lamp's run can be reproduced.
struct SplitMix: Sendable {
    var state: UInt64
    init(seed: UInt64) { state = seed }
    mutating func next() -> UInt64 {
        state &+= 0x9E37_79B9_7F4A_7C15
        var z = state
        z = (z ^ (z >> 30)) &* 0xBF58_476D_1CE4_E5B9
        z = (z ^ (z >> 27)) &* 0x94D0_49BB_1331_11EB
        return z ^ (z >> 31)
    }
    mutating func uniform(_ lo: Float, _ hi: Float) -> Float {
        lo + (hi - lo) * Float(next() >> 40) / Float(1 << 24)
    }
}
