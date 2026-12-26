"""Models what LavaForge's people carry, in Blender, and exports it.

Run it with: blender -b --factory-startup --python make_held.py
held.blend beside this file is what it made.

What forge/client/held.cpp reads:
  - the face looks along Blender's -Y with its top at +Z, and the origin is in
    the middle of the body: the engine puts that before the eyes
  - objects named needle* and radial* turn about their origin on the dial
  - the dial, the display and the paper are drawn by the engine, in the places
    that DIAL, DISPLAY and PAPER say here and HeldShape says there
"""

import math
import os

here = os.path.dirname(os.path.abspath(__file__))
# Its helpers, and not the parts it makes.
exec(open(os.path.join(here, "make_parts.py")).read().split("def insulator(")[0])

BODY = material("Receiver Body", (0.86, 0.58, 0.12), 0.1, 0.5)
RUBBER = material("Rubber", (0.07, 0.075, 0.08), 0.0, 0.8)
GLOVE = material("Glove", (0.23, 0.17, 0.12), 0.0, 0.9)
RED = material("Needle Red", (0.90, 0.10, 0.07), 0.1, 0.4)
WHITE = material("Needle White", (0.92, 0.92, 0.88), 0.1, 0.4)
AMBER = material("Needle Amber", (1.0, 0.72, 0.10), 0.1, 0.4)
BOARD = material("Clipboard", (0.36, 0.23, 0.13), 0.0, 0.7)

DIAL = (0.0, 0.050)            # x, z of its middle
DISPLAY = (0.0, -0.062)
FRONT = -0.018


def ball(bm, at, r):
    for v in bmesh.ops.create_uvsphere(bm, u_segments=20, v_segments=12, radius=1)["verts"]:
        v.co = [at[k] + v.co[k] * r[k] for k in range(3)]


def capsule(bm, points):
    for (a, ra), (b, rb) in zip(points, points[1:]):
        way = Vector(b) - Vector(a)
        turn = Vector((0, 0, 1)).rotation_difference(way).to_matrix().to_4x4()
        bmesh.ops.create_cone(bm, cap_ends=True, segments=20, radius1=ra, radius2=rb, depth=way.length,
                              matrix=Matrix.Translation((Vector(a) + Vector(b)) / 2) @ turn)
    for a, r in points:
        ball(bm, a, (r, r, r))


def rounded(o, wide, steps=4):
    m = o.modifiers.new("round", "BEVEL")
    m.width, m.segments, m.limit_method = wide, steps, "ANGLE"
    return o


def shape(points, y, thick):
    """A flat figure of (x, z) points that looks along -Y."""
    bm = bmesh.new()
    front = [bm.verts.new((x, y - thick, z)) for x, z in points]
    back = [bm.verts.new((x, y, z)) for x, z in points]
    bm.faces.new(front)
    bm.faces.new(back[::-1])
    for i in range(len(points)):
        j = (i + 1) % len(points)
        bm.faces.new((front[i], back[i], back[j], front[j]))
    return bm


def receiver():
    p = Part("Forge Receiver")
    rounded(p.add("body", box(bmesh.new(), (-0.074, FRONT, -0.115), (0.074, 0.02, 0.120)), BODY, smooth=True), 0.012)
    for x in (-1, 1):
        rounded(p.add("grip", box(bmesh.new(), (x * 0.078 - 0.006, -0.014, -0.105), (x * 0.078 + 0.006, 0.016, -0.02)), RUBBER), 0.004)
    # The bowl of the compass, with a mark that says where one looks.
    p.add("bezel", lathe(bmesh.new(), [(0.0555, 0.002), (0.0555, -0.008), (0.058, -0.0105), (0.063, -0.0105), (0.0665, -0.006), (0.0665, 0.002)], "Y", closed=True, steps=72),
          BRONZE, (DIAL[0], FRONT, DIAL[1]))
    p.add("mark", shape([(-0.005, 0.0625), (0.005, 0.0625), (0, 0.0475)], 0, 0.0015), WHITE, (DIAL[0], FRONT - 0.0095, DIAL[1]), smooth=False)
    frame = p.add("frame", box(bmesh.new(), (-0.062, FRONT - 0.003, -0.092), (0.062, FRONT + 0.002, -0.032)), RUBBER)
    rounded(frame, 0.003, 3)
    knob = lathe(bmesh.new(), [(0, 0), (0.013, 0), (0.013, 0.014), (0.011, 0.017), (0, 0.017)], "Z", steps=28)
    p.add("knob", knob, RUBBER, (0.048, 0.002, 0.119))
    aerial = bmesh.new()
    capsule(aerial, [((-0.052, 0.002, 0.115), 0.0075), ((-0.052, 0.002, 0.15), 0.0065), ((-0.052, 0.002, 0.205), 0.005)])
    p.add("aerial", aerial, RUBBER)
    # Each about the middle of the dial.
    red = shape([(-0.0052, 0), (0.0052, 0), (0, 0.044)], 0, 0.0012)
    p.add("needle_n", red, RED, (DIAL[0], FRONT - 0.0045, DIAL[1]), smooth=False)
    p.add("needle_s", shape([(-0.0052, 0), (0, -0.044), (0.0052, 0)], 0, 0.0012), WHITE, (DIAL[0], FRONT - 0.0045, DIAL[1]), smooth=False)
    p.add("radial", shape([(-0.0012, -0.040), (0.0012, -0.040), (0.0012, 0.030), (0.0045, 0.030), (0, 0.047), (-0.0045, 0.030), (-0.0012, 0.030)], 0, 0.001),
          AMBER, (DIAL[0], FRONT - 0.0072, DIAL[1]), smooth=False)
    p.add("pin", lathe(bmesh.new(), [(0, 0), (0.0055, 0), (0.0045, -0.0035), (0, -0.0045)], "Y", steps=24), BRONZE, (DIAL[0], FRONT - 0.0068, DIAL[1]))

    # A right hand: the palm behind, the thumb before, and fingers round the back.
    hand, sleeve = bmesh.new(), bmesh.new()
    ball(hand, (0.050, 0.040, -0.085), (0.046, 0.026, 0.050))
    capsule(hand, [((0.088, 0.030, -0.110), 0.017), ((0.094, 0.000, -0.082), 0.015), ((0.082, -0.026, -0.052), 0.0125), ((0.070, -0.031, -0.036), 0.011)])
    for k in range(4):
        z = -0.050 - 0.021 * k
        capsule(hand, [((0.03, 0.040, z - 0.008), 0.012), ((-0.066, 0.036, z), 0.0112), ((-0.090, 0.012, z), 0.0105), ((-0.086, -0.012, z + 0.001), 0.0095)])
    capsule(hand, [((0.060, 0.045, -0.115), 0.031), ((0.074, 0.058, -0.165), 0.029)])
    capsule(sleeve, [((0.074, 0.058, -0.165), 0.037), ((0.120, 0.105, -0.42), 0.050)])
    p.add("hand", hand, GLOVE)
    p.add("sleeve", sleeve, SHIRT)
    p.export("receiver.glb")


def clipboard():
    p = Part("Forge Clipboard")
    rounded(p.add("board", box(bmesh.new(), (-0.176, -0.002, -0.142), (0.176, 0.003, 0.150)), BOARD), 0.002, 2)
    # Sheets under the one that is drawn on.
    p.add("sheets", box(bmesh.new(), (-0.1615, -0.0036, -0.1315), (0.1615, -0.002, 0.1115)), WHITE, smooth=False)
    rounded(p.add("clip", box(bmesh.new(), (-0.055, -0.011, 0.106), (0.055, -0.002, 0.140)), STEEL), 0.004)
    p.add("roll", lathe(bmesh.new(), [(0, -0.058), (0.0065, -0.058), (0.0065, 0.058), (0, 0.058)], "X", steps=20), STEEL, (0, -0.010, 0.137))
    # A left hand under it.
    hand, sleeve = bmesh.new(), bmesh.new()
    ball(hand, (-0.120, 0.034, -0.095), (0.050, 0.028, 0.050))
    capsule(hand, [((-0.165, 0.026, -0.125), 0.017), ((-0.190, 0.004, -0.098), 0.015), ((-0.184, -0.013, -0.070), 0.0125), ((-0.171, -0.0155, -0.052), 0.0105)])
    capsule(hand, [((-0.130, 0.042, -0.125), 0.031), ((-0.145, 0.055, -0.175), 0.029)])
    capsule(sleeve, [((-0.145, 0.055, -0.175), 0.037), ((-0.190, 0.105, -0.43), 0.050)])
    p.add("hand", hand, GLOVE)
    p.add("sleeve", sleeve, SHIRT)
    p.export("clipboard.glb")


receiver()
clipboard()
bpy.data.libraries.write(os.path.join(REPO, "tools/forge-parts/held.blend"),
                         {s for s in bpy.data.scenes if s.name.startswith("Forge ")}, fake_user=True)
