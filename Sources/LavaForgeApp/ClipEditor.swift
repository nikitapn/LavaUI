import Foundation
import LavaForgeCore
import LavaUI

/// The keyframe editor for a lamp volume's clips, below the viewport.
///
/// Everything it changes goes to the engine as it is typed
/// (`ForgeSession.setClips`), and the clip stands still at the playhead
/// meanwhile, so an edit shows in the viewport at once. Play and Loop hand
/// the clip to the lamp's physics, releases and all. Save Scene keeps it.
struct ClipEditor: View {
    let session: ForgeSession

    var body: some View {
        VStack(flexGrow: 1, spacing: 0) {
            header
            if let clip = session.currentClip {
                clipFields(clip)
                transport(clip)
                ClipTimeline(session: session, clip: clip)
                ReleaseEditor(session: session, clip: clip)
                KeyEditor(session: session, clip: clip)
                    .flexGrow(1)
                    .flexShrink(1)
                    .frame(minHeight: 0)
            } else {
                VStack(padding: 12, spacing: 0) {
                    Text("This lamp has no clips: it plays its built-in plume. New makes one to start from.",
                         color: Theme.current.textDim)
                    Spacer()
                }
                .flexGrow(1)
            }
        }
        .flexShrink(1)
        .frame(minHeight: 0)
        .background(Theme.current.panel)
        .agentId("clip-editor")
    }

    private var header: some View {
        let clips = session.clips
        let selection = Binding<Int>(get: { session.clipIndex }, set: { session.selectClip($0) })
        return HStack(height: .pt(40), padding: 8, alignment: .center, spacing: 8) {
            Text("CLIPS", color: Theme.current.textDim)
            if !clips.isEmpty {
                ComboBox(
                    selection: selection,
                    items: clips.enumerated().map { ComboBoxItem($0.element.name, tag: $0.offset) },
                    width: .pt(180)
                )
                .agentId("clip-picker")
            }
            Button("New", style: ClipStyle.button) { session.newClip() }.agentId("clip-new")
            if session.currentClip != nil {
                Button("Duplicate", style: ClipStyle.button) { session.duplicateClip() }
                Button("Delete", style: ClipStyle.button) { session.deleteClip() }
            }
            Spacer()
            Text("Save Scene keeps clips in the scene file.", color: Theme.current.textDim, lineLimit: 1)
                .flexShrink(1)
            Button("Close", style: ClipStyle.button) {
                session.stopAudition()
                session.showsClips = false
            }
        }
    }

    private func clipFields(_ clip: LampClip) -> some View {
        let id = "\(session.scene.selected)/\(session.clipIndex)"
        let scale = clip.scale ?? [1, 1]
        return HStack(padding: 8, alignment: .center, spacing: 6) {
            ClipLabel("Name")
            ClipTextField(text: clip.name, identity: id + "/name", width: 150) { name in
                guard !name.isEmpty, !session.clips.enumerated().contains(where: {
                    $0.offset != session.clipIndex && $0.element.name == name
                }) else { return }
                session.editClip { $0.name = name }
            }
            ClipLabel("Weight")
            ClipNumber(value: clip.weight ?? 1, identity: id + "/weight") { v in
                session.editClip { $0.weight = max(v ?? 1, 0) }
            }
            ClipLabel("Scale")
            ClipNumber(value: scale.first ?? 1, identity: id + "/scale0") { v in
                session.editClip { $0.scale = [max(v ?? 1, 0.1), scale.count > 1 ? scale[1] : 1] }
            }
            ClipNumber(value: scale.count > 1 ? scale[1] : 1, identity: id + "/scale1") { v in
                session.editClip { $0.scale = [scale.first ?? 1, max(v ?? 1, 0.1)] }
            }
            ClipLabel("Length")
            ClipNumber(value: clip.length, identity: id + "/length") { v in
                session.editClip { $0.duration = v.map { max($0, 0.1) } }
            }
            Spacer()
        }
    }

    private func transport(_ clip: LampClip) -> some View {
        let mode = session.clipMode
        let k = session.keyIndex
        return HStack(padding: 8, alignment: .center, spacing: 6) {
            Button("Play", style: mode == .play ? ClipStyle.active : ClipStyle.button) {
                session.play(loop: false)
            }
            .agentId("clip-play")
            Button("Loop", style: mode == .loop ? ClipStyle.active : ClipStyle.button) {
                session.play(loop: true)
            }
            .agentId("clip-loop")
            Button("Hold", style: mode == .hold ? ClipStyle.active : ClipStyle.button) {
                session.hold(at: session.playhead)
            }
            Button("Lamp", style: mode == .off ? ClipStyle.active : ClipStyle.button) {
                session.stopAudition()
            }
            .agentId("clip-stop")
            Text(String(format: "%.2f / %.2f s", session.playhead, clip.length),
                 color: ForgeColors.warning, lineLimit: 1)
                .frame(width: .pt(110))
            Button("Key at playhead", style: ClipStyle.button) { session.addKeyAtPlayhead() }
                .agentId("clip-add-key")
            if let k, clip.keys.indices.contains(k) {
                Button("Delete key", style: ClipStyle.button) { session.deleteKey() }
            }
            Spacer()
        }
    }
}

enum ClipStyle {
    static var button: ButtonStyle {
        ButtonStyle(background: Theme.current.background, hover: Theme.current.hover, cornerRadius: 6, padding: 6)
    }
    static var active: ButtonStyle {
        ButtonStyle(background: Theme.current.selectionFill, hover: Theme.current.selectionFill,
                    cornerRadius: 6, padding: 6)
    }
}

/// Seconds across the clip: keys as dots, releases as ticks below with
/// their bone's name, the playhead as a line. A press scrubs; a press on a
/// key selects it, and dragging it moves it in time.
private struct ClipTimeline: View {
    let session: ForgeSession
    let clip: LampClip
    @State private var draggingKey = false

    static let inset: Float = 14

    var body: some View {
        Canvas(
            label: "clip-timeline",
            height: .pt(58),
            onGesture: { g in
                let w = max(g.frame.w - 2 * Self.inset, 1)
                let length = max(clip.length, 0.1)
                let t = min(max((g.localX - Self.inset) / w * length, 0), length)
                switch g.phase {
                case .began:
                    FocusManager.clear()
                    let near = clip.keys.indices.min {
                        abs(x(clip.keys[$0].time, w) - g.localX) < abs(x(clip.keys[$1].time, w) - g.localX)
                    }
                    if let near, abs(x(clip.keys[near].time, w) - g.localX) < 8, g.localY < 34 {
                        draggingKey = true
                        session.selectKey(near)
                    } else {
                        draggingKey = false
                        session.hold(at: t)
                    }
                case .moved:
                    if draggingKey { session.setKeyTime(t) } else { session.hold(at: t) }
                case .ended:
                    draggingKey = false
                }
            },
            paint: paint
        )
        .agentId("clip-timeline")
    }

    private func x(_ t: Float, _ w: Float) -> Float {
        Self.inset + t / max(clip.length, 0.1) * w
    }

    private func paint(_ list: DrawList, _ frame: CanvasFrame) {
        let w = max(frame.w - 2 * Self.inset, 1)
        let length = max(clip.length, 0.1)
        func px(_ t: Float) -> Float { frame.x + x(t, w) }
        list.rect(x: frame.x, y: frame.y, w: frame.w, h: frame.h, color: Theme.current.background)
        let font = Environment.current.font ?? FontStore.default
        // A tick a second, labelled every other.
        var s: Float = 0
        while s <= length + 1e-3 {
            let major = Int(s) % 2 == 0
            list.rect(x: px(s), y: frame.y, w: 1, h: major ? 8 : 4, color: Theme.current.textDim)
            if major, let font {
                list.text("\(Int(s))", x: px(s) - 4, y: frame.y + 6, w: 30, h: font.lineHeight,
                          color: Theme.current.textDim, font: font)
            }
            s += 1
        }
        let track = frame.y + 30
        list.rect(x: px(0), y: track - 1, w: w, h: 2, color: Theme.current.hover)
        for (i, key) in clip.keys.enumerated() {
            let selected = i == session.keyIndex
            list.circle(cx: px(key.time), cy: track, radius: selected ? 6 : 4.5,
                        color: selected ? ForgeColors.warning : Theme.current.textSecondary)
        }
        for r in clip.releases ?? [] {
            let rx = px(r.time)
            list.rect(x: rx - 1, y: track + 8, w: 2, h: 8, color: ForgeColors.axisY)
            if let font {
                list.text(r.bone, x: rx - 2, y: track + 10, w: 80, h: font.lineHeight,
                          color: ForgeColors.axisY, font: font)
            }
        }
        list.rect(x: px(session.playhead) - 1, y: frame.y, w: 2, h: frame.h, color: ForgeColors.error)
    }
}

/// The selected key: its time and easing, and a row per bone.
private struct KeyEditor: View {
    let session: ForgeSession
    let clip: LampClip

    var body: some View {
        guard let k = session.keyIndex, clip.keys.indices.contains(k) else {
            return AnyView(VStack(padding: 10, spacing: 0) {
                Text("Click a key on the timeline to edit it, or make one at the playhead.",
                     color: Theme.current.textDim)
                Spacer()
            })
        }
        let key = clip.keys[k]
        let id = "\(session.scene.selected)/\(session.clipIndex)/\(k)"
        let linear = Binding<Bool>(
            get: { key.ease == "linear" },
            set: { on in session.editClip { $0.keys[k].ease = on ? "linear" : nil } }
        )
        return AnyView(VStack(flexGrow: 1, padding: 8, spacing: 4) {
            HStack(alignment: .center, spacing: 6) {
                Text("KEY \(k + 1) of \(clip.keys.count)", color: Theme.current.textDim)
                ClipLabel("at")
                ClipNumber(value: key.time, identity: id + "/time") { v in
                    if let v { session.setKeyTime(v) }
                }
                ClipLabel("s")
                Toggle("Linear in", isOn: linear)
                Spacer()
                Button("+ Ball", style: ClipStyle.button) { session.addBone(rod: false) }
                Button("+ Rod", style: ClipStyle.button) { session.addBone(rod: true) }
            }
            ScrollView(.vertical) {
                VStack(spacing: 10) {
                    ForEach(Array(key.bones.enumerated()), id: \.offset) { b, bone in
                        BoneRow(session: session, clip: clip, bone: bone, index: b, identity: "\(id)/\(bone.name)")
                    }
                }
                .padding(EdgeInsets(top: 0, leading: 0, bottom: 8, trailing: 0))
            }
            .flexGrow(1)
            .flexShrink(1)
            .frame(minHeight: 0)
        }
        .flexShrink(1)
        .frame(minHeight: 0))
    }
}

/// One bone of the key: where it is on the first line, its size on the
/// second.
private struct BoneRow: View {
    let session: ForgeSession
    let clip: LampClip
    let bone: LampClip.BonePose
    let index: Int
    let identity: String

    var body: some View {
        let rod = Binding<Bool>(
            get: { bone.isRod },
            set: { on in session.editBone(index) { $0.setRod(on) } }
        )
        return VStack(spacing: 4) {
            HStack(alignment: .center, spacing: 4) {
                ClipTextField(text: bone.name, identity: identity + "/name", width: 96) { name in
                    let old = bone.name
                    session.editClip { _ = $0.renameBone(old, to: name) }
                }
                Toggle("rod", isOn: rod)
                ClipLabel(" at")
                ForEach(Array(0..<3), id: \.self) { axis in
                    ClipNumber(value: bone.at.count > axis ? bone.at[axis] : 0, identity: identity + "/at\(axis)") { v in
                        session.editBone(index) { b in
                            while b.at.count < 3 { b.at.append(0) }
                            b.at[axis] = v ?? 0
                        }
                    }
                }
                if let to = bone.to {
                    ClipLabel(" to")
                    ForEach(Array(0..<3), id: \.self) { axis in
                        ClipNumber(value: to.count > axis ? to[axis] : 0, identity: identity + "/to\(axis)") { v in
                            session.editBone(index) { b in
                                var t = b.to ?? b.at
                                while t.count < 3 { t.append(0) }
                                t[axis] = v ?? 0
                                b.to = t
                            }
                        }
                    }
                }
                Spacer()
                Button("×", style: ClipStyle.button) { session.removeBone(index) }
            }
            HStack(alignment: .center, spacing: 4) {
                Spacer().frame(width: .pt(96))
                if bone.isRod {
                    ClipLabel("outline")
                    let radii = bone.radii
                    ForEach(Array(0..<4), id: \.self) { i in
                        ClipNumber(value: radii[i], identity: identity + "/r\(i)") { v in
                            session.editBone(index) { b in
                                var r = b.radii
                                r[i] = max(v ?? 0, 0)
                                b.profile = r
                                b.radius = r[0]
                                b.endRadius = nil
                            }
                        }
                    }
                } else {
                    ClipLabel("radius")
                    ClipNumber(value: bone.radius, identity: identity + "/r") { v in
                        session.editBone(index) { $0.radius = max(v ?? 0, 0) }
                    }
                }
                ClipLabel(" squash")
                ClipNumber(value: bone.squash ?? 1, identity: identity + "/squash") { v in
                    session.editBone(index) { $0.squash = v.map { max($0, 0.1) } }
                }
                ClipLabel(" heat")
                ClipNumber(value: bone.heat, identity: identity + "/heat", placeholder: "core") { v in
                    session.editBone(index) { $0.heat = v }
                }
                Spacer()
            }
        }
    }
}

/// When bones are handed to the physics: a row of them under the timeline.
private struct ReleaseEditor: View {
    let session: ForgeSession
    let clip: LampClip

    var body: some View {
        let releases = clip.releases ?? []
        let names = clip.boneNames
        return HStack(padding: 8, alignment: .center, spacing: 6) {
            Text("RELEASES", color: Theme.current.textDim)
            ForEach(Array(releases.enumerated()), id: \.offset) { i, r in
                HStack(padding: 4, alignment: .center, spacing: 4) {
                    ClipNumber(value: r.time, identity: "\(session.scene.selected)/\(session.clipIndex)/release\(i)") { v in
                        session.editClip { $0.releases?[i].time = max(v ?? 0, 0) }
                    }
                    ComboBox(
                        selection: Binding<String>(
                            get: { r.bone },
                            set: { name in session.editClip { $0.releases?[i].bone = name } }),
                        items: names.map { ComboBoxItem($0, tag: $0) }, width: .pt(110))
                    Toggle("rim", isOn: Binding<Bool>(
                        get: { r.roll == true },
                        set: { on in session.editClip { $0.releases?[i].roll = on ? true : nil } }))
                    Button("×", style: ClipStyle.button) {
                        session.editClip { $0.releases?.remove(at: i) }
                    }
                }
                .background(Theme.current.background)
            }
            Button("+ Release at playhead", style: ClipStyle.button) {
                let t = session.playhead
                session.editClip { c in
                    c.releases = (c.releases ?? []) + [.init(time: t, bone: c.boneNames.first ?? "head")]
                }
            }
            Spacer()
        }
    }
}

private struct ClipLabel: View {
    let text: String
    init(_ text: String) { self.text = text }
    var body: some View { Text(text, color: Theme.current.textSecondary, lineLimit: 1) }
}

/// A number typed in place. It commits as soon as what is typed parses, so
/// the viewport follows the typing; an empty field is nil where `placeholder`
/// says what nil means.
private struct ClipNumber: View {
    let value: Float?
    let identity: String
    var placeholder: String? = nil
    let onCommit: (Float?) -> Void

    @State private var draft = ""
    @State private var editing = false
    @State private var lastIdentity = ""
    @State private var lastValue: Float? = nil

    var body: some View {
        let binding = Binding<String>(
            get: {
                if editing, lastIdentity == identity, lastValue == value { return draft }
                return value.map(Self.format) ?? ""
            },
            set: { text in
                editing = true
                draft = text
                lastIdentity = identity
                let trimmed = text.trimmingCharacters(in: .whitespaces)
                if trimmed.isEmpty, placeholder != nil {
                    lastValue = nil
                    onCommit(nil)
                } else if let v = Float(trimmed), v.isFinite {
                    lastValue = v
                    onCommit(v)
                } else {
                    lastValue = value
                }
            }
        )
        return TextField(
            text: binding,
            placeholder: placeholder ?? "",
            selectionOnFocus: .all,
            onCancel: { editing = false },
            onSubmit: { editing = false }
        )
        .frame(width: .pt(50), height: .pt(24))
    }

    static func format(_ v: Float) -> String {
        var s = String(format: "%.3f", v)
        while s.hasSuffix("0") { s.removeLast() }
        if s.hasSuffix(".") { s.removeLast() }
        return s == "-0" ? "0" : s
    }
}

/// Text committed on Enter (a name: renaming on every keystroke would rename
/// through every prefix of the new name).
private struct ClipTextField: View {
    let text: String
    let identity: String
    let width: Float
    let onCommit: (String) -> Void

    @State private var draft = ""
    @State private var editing = false
    @State private var lastIdentity = ""

    var body: some View {
        let binding = Binding<String>(
            get: { editing && lastIdentity == identity ? draft : text },
            set: {
                editing = true
                lastIdentity = identity
                draft = $0
            }
        )
        return TextField(
            text: binding,
            selectionOnFocus: .all,
            onCancel: { editing = false },
            onSubmit: {
                editing = false
                let name = draft.trimmingCharacters(in: .whitespaces)
                if !name.isEmpty, name != text { onCommit(name) }
            }
        )
        .frame(width: .pt(width), height: .pt(24))
    }
}
