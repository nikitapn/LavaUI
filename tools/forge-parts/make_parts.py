"""Models LavaForge's power parts in Blender and exports them.

Run in Blender's text editor, or: blender -b --python make_parts.py -- <repo>
Each part gets a scene of its own; no other scene is touched. parts.blend
beside this file is what it made, to edit by hand and export instead.

What LavaForge reads (partPieces in BuildController.swift):
  - the origin is the middle of the part's footprint, at ground level
  - water flows along Blender's -Y, which is the part's own +Z
  - an object named rotor* turns about its own Y axis through its origin
  - an object named glow* shines as much as the part gets power
  - objects named cutter* are not exported: they only shape the others
  - an empty named terminal is where cables are tied
One material an object; its colour, metallic and roughness are used.
"""

import math
import os
import sys

import bmesh
import bpy

REPO = globals().get("REPO") or (sys.argv[sys.argv.index("--") + 1] if "--" in sys.argv else None)
if not REPO:
    REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
OUT = os.path.join(REPO, "Sources/LavaForgeEngine/Resources/Parts")


def material(name, srgb, metallic, roughness):
    m = bpy.data.materials.get("Forge " + name) or bpy.data.materials.new("Forge " + name)
    m.use_nodes = True
    b = next(n for n in m.node_tree.nodes if n.type == "BSDF_PRINCIPLED")
    linear = [c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4 for c in srgb]
    b.inputs["Base Color"].default_value = (*linear, 1)
    b.inputs["Metallic"].default_value = metallic
    b.inputs["Roughness"].default_value = roughness
    m.diffuse_color = (*linear, 1)
    return m


class Part:
    def __init__(self, name):
        old = bpy.data.scenes.get(name)
        if old:
            for o in list(old.objects):
                bpy.data.objects.remove(o)
            bpy.data.scenes.remove(old)
        self.name, self.scene = name, bpy.data.scenes.new(name)

    def add(self, name, bm, mat, at=(0, 0, 0), smooth=True):
        me = bpy.data.meshes.new(name)
        bmesh.ops.recalc_face_normals(bm, faces=bm.faces)
        if smooth:
            for f in bm.faces:
                f.smooth = True
            for e in bm.edges:
                e.smooth = len(e.link_faces) == 2 and e.calc_face_angle(0) < math.radians(35)
        bm.to_mesh(me)
        bm.free()
        o = bpy.data.objects.new(name, me)
        o.location = at
        if mat:
            me.materials.append(mat)
        self.scene.collection.objects.link(o)
        return o

    def empty(self, name, at):
        o = bpy.data.objects.new(name, None)
        o.empty_display_size, o.location = 0.15, at
        self.scene.collection.objects.link(o)

    def export(self, file):
        with bpy.context.temp_override(scene=self.scene, view_layer=self.scene.view_layers[0]):
            for o in self.scene.objects:
                o.select_set(not o.name.startswith("cutter"), view_layer=self.scene.view_layers[0])
            bpy.ops.export_scene.gltf(
                filepath=os.path.join(OUT, file), export_format="GLB", use_selection=True, use_active_scene=True,
                export_apply=True, export_yup=True, export_animations=False, export_extras=False)


def box(bm, lo, hi):
    c = [(a + b) / 2 for a, b in zip(lo, hi)]
    verts = bmesh.ops.create_cube(bm, size=1)["verts"]
    for v in verts:
        v.co = [c[k] + v.co[k] * (hi[k] - lo[k]) for k in range(3)]
    return bm


def lathe(bm, profile, axis="Z", at=(0, 0, 0), steps=40, closed=False):
    """Turns (radius, along) points about an axis; closed joins the ends."""
    rings = []
    for r, h in profile:
        ring = []
        for i in range(steps if r > 1e-6 else 1):
            a = 2 * math.pi * i / steps
            x, y = r * math.cos(a), r * math.sin(a)
            p = {"Z": (x, y, h), "Y": (x, h, y), "X": (h, x, y)}[axis]
            ring.append(bm.verts.new([p[k] + at[k] for k in range(3)]))
        rings.append(ring)
    pairs = list(zip(rings, rings[1:])) + ([(rings[-1], rings[0])] if closed else [])
    for a, b in pairs:
        for i in range(steps):
            q = [a[i % len(a)], a[(i + 1) % len(a)], b[(i + 1) % len(b)], b[i % len(b)]]
            f = list(dict.fromkeys(q))
            if len(f) > 2:
                bm.faces.new(f)
    return bm


CEMENT = material("Cement", (0.66, 0.65, 0.62), 0.0, 0.9)
STEEL = material("Steel", (0.50, 0.53, 0.56), 0.75, 0.38)
BRONZE = material("Bronze", (0.80, 0.56, 0.26), 0.85, 0.30)
PAINT = material("Turbine Green", (0.16, 0.38, 0.34), 0.25, 0.45)
DARK = material("Dark Steel", (0.20, 0.22, 0.24), 0.6, 0.5)
CERAMIC = material("Ceramic", (0.62, 0.30, 0.18), 0.0, 0.25)
WOOD = material("Pole Wood", (0.38, 0.27, 0.18), 0.0, 0.85)
GLOW = material("Glow", (1.0, 0.86, 0.62), 0.0, 0.4)


def insulator(bm, at):
    lathe(bm, [(0, 0), (0.05, 0), (0.05, 0.03), (0.028, 0.045), (0.05, 0.07), (0.028, 0.095), (0.045, 0.12), (0.02, 0.15), (0, 0.15)],
          at=at, steps=16)


def turbine():
    """A dam section 3 m wide and a metre thick, level with the 2 m wall."""
    p = Part("Forge Turbine")
    bore, height = 0.66, 0.86
    axis = (0, 0, height)
    body = p.add("body", box(bmesh.new(), (-1.5, -0.5, -1), (1.5, 0.5, 2)), CEMENT, smooth=False)
    cut = p.add("cutter", lathe(bmesh.new(), [(0, -0.7), (0.72, -0.7), (bore, -0.35), (bore, 0.3), (0.78, 0.7), (0, 0.7)], "Y", steps=64),
                None, axis)
    cut.display_type = "WIRE"
    cut.hide_render = True
    m = body.modifiers.new("bore", "BOOLEAN")
    m.operation, m.object, m.solver = "DIFFERENCE", cut, "EXACT"

    # The steel throat, standing a little proud downstream.
    p.add("throat", lathe(bmesh.new(), [(0.80, -0.54), (0.72, -0.54), (bore - 0.02, -0.33), (bore - 0.02, 0.28), (0.74, 0.54), (0.84, 0.54),
                                        (0.84, 0.49), (bore + 0.02, 0.28), (bore + 0.02, -0.33), (0.80, -0.49)], "Y", closed=True, steps=64),
          STEEL, axis)

    # Guide vanes upstream, holding the bulb the rotor turns on.
    vanes = lathe(bmesh.new(), [(0, 0.46), (0.06, 0.44), (0.12, 0.38), (0.155, 0.28), (0.16, 0.02), (0, 0.02)], "Y")
    for i in range(7):
        a = 2 * math.pi * i / 7 + 0.2
        ux, uz = math.cos(a), math.sin(a)
        quads = []
        for r in (0.14, bore - 0.01):
            for y, shift in ((0.06, 0.09), (0.24, 0.0)):
                for t in (-0.012, 0.012):
                    s = shift + t
                    quads.append(vanes.verts.new((ux * r - uz * s, y, uz * r + ux * s)))
        a0, a1, b0, b1, c0, c1, d0, d1 = quads
        for f in ((a0, a1, b1, b0), (c0, d0, d1, c1), (a0, b0, d0, c0), (a1, c1, d1, b1), (b0, b1, d1, d0), (a0, c0, c1, a1)):
            vanes.faces.new(f)
    p.add("vanes", vanes, DARK, axis)

    # A propeller: a hub with a nose and four blades twisting to the tip.
    rotor = lathe(bmesh.new(), [(0, 0), (0.158, 0), (0.158, -0.22), (0.13, -0.33), (0.07, -0.42), (0, -0.45)], "Y")
    blades, spans, chords = 4, 8, 8
    for b in range(blades):
        grid = {}
        for i in range(spans + 1):
            s = i / spans
            r = 0.13 + s * (bore - 0.035 - 0.13)
            pitch = math.radians(62 - 40 * s)  # steep at the hub, flat at the tip
            chord = 0.20 + 0.24 * math.sin(math.pi * (0.15 + 0.75 * s))
            for j in range(chords + 1):
                c = j / chords - 0.5
                thick = 0.022 * (1 - 0.6 * s) * math.sqrt(max(0.0, 1 - (2 * c) ** 2))
                camber = 0.10 * chord * (0.25 - c * c)
                for side in (-1, 1):
                    along = -0.12 + math.sin(pitch) * c * chord * 0.55 + math.cos(pitch) * (camber + side * thick)
                    turn = 2 * math.pi * b / blades + (math.cos(pitch) * c * chord - math.sin(pitch) * (camber + side * thick)) / r
                    grid[i, j, side] = rotor.verts.new((r * math.cos(turn), along, r * math.sin(turn)))
        for i in range(spans):
            for j in range(chords):
                for side in (-1, 1):
                    rotor.faces.new([grid[i, j, side], grid[i + 1, j, side], grid[i + 1, j + 1, side], grid[i, j + 1, side]])
            for j in (0, chords):
                rotor.faces.new([grid[i, j, -1], grid[i, j, 1], grid[i + 1, j, 1], grid[i + 1, j, -1]])
        for i in (0, spans):
            for j in range(chords):
                rotor.faces.new([grid[i, j, -1], grid[i, j + 1, -1], grid[i, j + 1, 1], grid[i, j, 1]])
    bmesh.ops.remove_doubles(rotor, verts=rotor.verts, dist=1e-5)
    p.add("rotor", rotor, BRONZE, axis)

    # The generator on the crest, geared up from the shaft.
    gen = lathe(bmesh.new(), [(0, 2.0), (0.50, 2.0), (0.50, 2.08), (0.42, 2.10), (0.42, 2.80), (0.34, 2.92), (0.12, 2.96), (0.12, 3.04), (0, 3.04)], steps=48)
    box(gen, (0.36, -0.17, 2.30), (0.72, 0.17, 2.72))
    p.add("generator", gen, PAINT)
    fins = bmesh.new()
    for i in range(24):
        a = 2 * math.pi * i / 24
        if abs(math.atan2(math.sin(a), math.cos(a))) < 0.5:
            continue  # the terminal box is there
        x, y = math.cos(a), math.sin(a)
        n = len(fins.verts)
        box(fins, (0.40, -0.012, 2.18), (0.475, 0.012, 2.74))
        fins.verts.ensure_lookup_table()
        for v in fins.verts[n:]:
            v.co = (v.co.x * x - v.co.y * y, v.co.x * y + v.co.y * x, v.co.z)
    lathe(fins, [(0, 2.0), (0.56, 2.0), (0.56, 2.04), (0, 2.04)], steps=48)
    p.add("fins", fins, DARK, smooth=False)
    ins = bmesh.new()
    for y in (-0.1, 0.1):
        insulator(ins, (0.6, y, 2.72))
    p.add("insulators", ins, CERAMIC)
    p.empty("terminal", (0.6, 0, 2.88))

    # Bars that keep logs out, upstream.
    rack = bmesh.new()
    for i in range(9):
        x = -0.72 + 0.18 * i
        box(rack, (x - 0.012, 0.56, 0.02), (x + 0.012, 0.60, 1.70))
    for z in (0.02, 1.66):
        box(rack, (-0.80, 0.50, z), (0.80, 0.60, z + 0.05))
    p.add("rack", rack, DARK, smooth=False)
    p.export("turbine.glb")
    return p


def lamp():
    p = Part("Forge Lamp")
    post = lathe(bmesh.new(), [(0, -0.25), (0.16, -0.25), (0.16, 0.05), (0.07, 0.12), (0.045, 3.0), (0, 3.0)], steps=24)
    box(post, (-0.03, -0.42, 2.92), (0.03, 0.03, 2.98))
    lathe(post, [(0, 3.0), (0.08, 2.99), (0.26, 2.86), (0.27, 2.80), (0.22, 2.80), (0, 2.90)], at=(0, -0.42, 0), steps=32)
    p.add("post", post, DARK)
    p.add("glow", lathe(bmesh.new(), [(0, 2.68), (0.09, 2.70), (0.15, 2.76), (0.17, 2.83), (0, 2.86)], steps=32), GLOW, (0, -0.42, 0))
    ins = bmesh.new()
    insulator(ins, (0, 0, 3.0))
    p.add("insulators", ins, CERAMIC)
    p.empty("terminal", (0, 0, 3.15))
    p.export("lamp.glb")


def pole():
    p = Part("Forge Pole")
    post = lathe(bmesh.new(), [(0, -0.5), (0.13, -0.5), (0.10, 5.0), (0, 5.02)], steps=20)
    p.add("post", post, WOOD)
    arm = box(bmesh.new(), (-0.55, -0.05, 4.60), (0.55, 0.05, 4.72))
    p.add("arm", arm, WOOD, smooth=False)
    ins = bmesh.new()
    for x in (-0.45, 0, 0.45):
        insulator(ins, (x, 0, 4.72 if x else 5.02))
    p.add("insulators", ins, CERAMIC)
    p.empty("terminal", (0, 0, 5.17))
    p.export("pole.glb")


os.makedirs(OUT, exist_ok=True)
lamp()
pole()
made = turbine()
# Only the new scenes, so that whatever else is open stays the user's own.
bpy.data.libraries.write(os.path.join(REPO, "tools/forge-parts/parts.blend"),
                         {bpy.data.scenes[n] for n in ("Forge Turbine", "Forge Lamp", "Forge Pole")}, fake_user=True)
print("made", [o.name for o in made.scene.objects])
