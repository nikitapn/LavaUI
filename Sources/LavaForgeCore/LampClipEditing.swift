// What a keyframe editor does to a clip, kept apart from any window so it
// can be tested: keys stay sorted by time, a key made at the playhead holds
// the pose the clip already has there (so making it changes nothing on
// screen until it is edited), and a bone renamed is renamed everywhere.

extension LampClip.BonePose {
    /// A pose as a key would hold it: a ball when its ends meet, a rod with
    /// a `profile` when its outline is not a straight taper.
    public init(name: String, pose p: LampClip.Pose) {
        func array(_ v: Vec3) -> [Float] { [v.x, v.y, v.z] }
        let rod = p.to != p.at
        let straight = SIMD2(p.radius + (p.endRadius - p.radius) / 3,
                             p.radius + (p.endRadius - p.radius) * 2 / 3)
        let curved = rod && (abs(p.middleRadii.x - straight.x) > 1e-4 || abs(p.middleRadii.y - straight.y) > 1e-4)
        self.init(
            name: name, at: array(p.at), to: rod ? array(p.to) : nil, radius: p.radius,
            endRadius: rod && !curved ? p.endRadius : nil,
            profile: curved ? [p.radius, p.middleRadii.x, p.middleRadii.y, p.endRadius] : nil,
            squash: p.squash == 1 ? nil : p.squash, heat: p.heat)
    }

    public var isRod: Bool { to != nil }

    /// The four radii along it, start to end, whichever way they were given.
    public var radii: [Float] {
        if let profile, profile.count == 4 { return profile }
        let end = endRadius ?? radius
        return [radius, radius + (end - radius) / 3, radius + (end - radius) * 2 / 3, end]
    }

    /// Makes it a rod reaching `length` up from where it is, or a ball.
    public mutating func setRod(_ on: Bool, length: Float = 0.5) {
        if on, to == nil {
            to = [at[0], at[1] + length, at[2]]
            endRadius = radius * 0.5
        } else if !on {
            to = nil
            endRadius = nil
            profile = nil
        }
    }
}

extension LampClip {
    /// The keys in time order. Every edit below keeps them so.
    public mutating func sortKeys() {
        keys.sort { $0.time < $1.time }
    }

    /// The key at `t`, within `tolerance` seconds.
    public func keyIndex(near t: Float, tolerance: Float = 0.02) -> Int? {
        keys.indices.min { abs(keys[$0].time - t) < abs(keys[$1].time - t) }
            .flatMap { abs(keys[$0].time - t) <= tolerance ? $0 : nil }
    }

    /// A key at `t` holding every bone's pose there — the one already there
    /// if there is one. Answers its index.
    @discardableResult
    public mutating func insertKey(at t: Float) -> Int {
        if let i = keyIndex(near: t) { return i }
        let bones = boneNames.compactMap { name in
            pose(of: name, at: t).flatMap { p in
                max(p.radius, p.endRadius, p.middleRadii.max()) > 1e-4 ? BonePose(name: name, pose: p) : nil
            }
        }
        keys.append(Key(time: t, bones: bones))
        sortKeys()
        return keys.firstIndex { $0.time == t } ?? keys.count - 1
    }

    /// Moves key `index` to `t`, keeping it apart from its neighbours.
    /// Answers where it is now.
    @discardableResult
    public mutating func setKeyTime(_ index: Int, _ t: Float) -> Int {
        guard keys.indices.contains(index) else { return index }
        var time = max(t, 0)
        // Two keys at one time would make the way between them a jump.
        while keys.enumerated().contains(where: { $0.offset != index && abs($0.element.time - time) < 0.01 }) {
            time += 0.01
        }
        keys[index].time = time
        let moved = keys[index]
        sortKeys()
        return keys.firstIndex(of: moved) ?? index
    }

    public mutating func removeKey(_ index: Int) {
        guard keys.indices.contains(index) else { return }
        keys.remove(at: index)
    }

    /// A name no bone of the clip has, from `base`.
    public func unusedBoneName(_ base: String) -> String {
        let names = Set(boneNames)
        if !names.contains(base) { return base }
        var n = 2
        while names.contains("\(base)\(n)") { n += 1 }
        return "\(base)\(n)"
    }

    /// Renames a bone in every key and release. Refused (false) when
    /// another bone already has `new`.
    @discardableResult
    public mutating func renameBone(_ old: String, to new: String) -> Bool {
        guard !new.isEmpty, new == old || !boneNames.contains(new) else { return false }
        for k in keys.indices {
            for b in keys[k].bones.indices where keys[k].bones[b].name == old {
                keys[k].bones[b].name = new
            }
        }
        for r in (releases ?? []).indices where releases![r].bone == old {
            releases![r].bone = new
        }
        return true
    }

    /// A name no clip in `clips` has, from `base`.
    public static func unusedName(_ base: String, among clips: [LampClip]) -> String {
        let names = Set(clips.map(\.name))
        if !names.contains(base) { return base }
        var n = 2
        while names.contains("\(base) \(n)") { n += 1 }
        return "\(base) \(n)"
    }

    /// Something to start from: a head that grows on a stem out of the pool
    /// and lets go, the stem sinking back.
    public static func starter(named name: String) -> LampClip {
        let head = { (y: Float, r: Float, squash: Float) in
            BonePose(name: "head", at: [0, y, 0], radius: r, squash: squash, heat: 0.15)
        }
        let stem = { (top: Float, r: Float, tip: Float) in
            BonePose(name: "stem", at: [0, -0.05, 0], to: [0, top, 0], radius: r,
                     profile: [r * 1.3, r * 0.75, tip * 1.4, tip])
        }
        return LampClip(
            name: name, keys: [
                Key(time: 0, bones: [head(0, 0.12, 0.9), stem(0.05, 0.12, 0.1)]),
                Key(time: 4, bones: [head(0.7, 0.34, 0.75), stem(0.55, 0.28, 0.12)]),
                Key(time: 7, bones: [head(1.2, 0.4, 0.65), stem(1.0, 0.3, 0.04)]),
                Key(time: 8.5, bones: [stem(0.4, 0.2, 0.03)]),
                Key(time: 10, bones: []),
            ],
            releases: [Release(time: 7, bone: "head", roll: true)])
    }
}
