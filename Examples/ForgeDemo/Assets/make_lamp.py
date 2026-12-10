#!/usr/bin/env python3
"""Writes lamp.glb beside this file: a lava lamp's body, for LavaForge.

Three meshes turned on a lathe from profile curves — the base, the bottle and
the cap — under one node, "Lava Lamp", and the wax: a GPU FLIP/PIC fluid volume
inside the bottle (LavaForge's own `extras.volume`). Standard library only; run
it again after changing anything here.

glTF stores colours linear; the picks below are sRGB, as everything else in
LavaForge is, and converted on the way out.
"""

import json
import math
import struct
from pathlib import Path

SEGMENTS = 64  # around the axis
CREASE = math.radians(35)  # sharper than this between profile segments is an edge

# (radius, height) from the axis outwards and upwards, each closed at the
# axis so the mesh has no holes. Counter-clockwise faces need the profile to
# run bottom to top.
BASE = [(0.0, 0.0), (0.95, 0.0), (0.95, 0.08), (0.55, 1.35), (0.50, 1.40), (0.0, 1.40)]
BOTTLE = [
    (0.0, 1.40), (0.48, 1.40), (0.57, 1.60), (0.62, 1.90), (0.61, 2.20),
    (0.56, 2.60), (0.48, 3.00), (0.39, 3.35), (0.33, 3.60), (0.0, 3.60),
]


def smooth(profile, first, last, steps=8):
    """`profile` with the run from `first` to `last` (inclusive) as a cubic
    Hermite curve of radius over height, `steps` segments a span, slopes from
    the neighbouring points: eight straight pieces made the bottle's outline
    visibly bend at each point. bottleRadius in volume_common.glsl and
    LavaLamp.swift is the same curve, so the wax follows the glass."""
    pts = profile[first:last + 1]
    rs, hs = [p[0] for p in pts], [p[1] for p in pts]
    n = len(pts)

    def slope(i):
        a, b = max(i - 1, 0), min(i + 1, n - 1)
        return (rs[b] - rs[a]) / (hs[b] - hs[a])

    out = []
    for i in range(n - 1):
        h = hs[i + 1] - hs[i]
        m0, m1 = slope(i), slope(i + 1)
        for k in range(steps):
            x = k / steps
            x2, x3 = x * x, x * x * x
            r = ((2 * x3 - 3 * x2 + 1) * rs[i] + (x3 - 2 * x2 + x) * h * m0
                 + (-2 * x3 + 3 * x2) * rs[i + 1] + (x3 - x2) * h * m1)
            out.append((r, hs[i] + x * h))
    out.append(pts[-1])
    return profile[:first] + out + profile[last + 1:]


BOTTLE = smooth(BOTTLE, 1, len(BOTTLE) - 2)
CAP = [(0.0, 3.60), (0.36, 3.60), (0.35, 3.70), (0.15, 4.25), (0.0, 4.25)]

# Name, profile, sRGB colour, glass. The bottle is glass full of liquid, one
# solid of it as far as light is concerned: the colour is the liquid's tint,
# and the standard glTF extensions say how it bends light —
# KHR_materials_transmission that it does, KHR_materials_ior by how much
# (a lava lamp's liquid is mostly water and glycol), KHR_materials_volume
# through how much of it.
# `glow` is the liquid's own light, scattered from the bulb: emissiveFactor.
GLASS = {"ior": 1.38, "thickness": 0.45, "glow": 0.22}
PARTS = [
    ("Base", BASE, (0.55, 0.56, 0.60), None),
    ("Bottle", BOTTLE, (1.0, 0.55, 0.25), GLASS),
    ("Cap", CAP, (0.55, 0.56, 0.60), None),
]

# The wax, in the bottle's space: the volume starts at its floor. Its box is
# a little narrower than the bottle's widest, and blobs stay near the axis
# where the bottle narrows towards the top.
WAX_FLOOR = 1.42
WAX = {
    "box": [-0.58, 0.0, -0.58, 0.58, 2.16, 0.58],
    "resolution": [40, 72, 40],
    "threshold": 0.25,
    "color": [1.0, 0.55, 0.12, 1.0],
    "emissive": 0.75,
}


def linear(c):
    return c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4


def normalize(v):
    length = math.sqrt(sum(x * x for x in v))
    return tuple(x / length for x in v) if length > 0 else v


def lathe(profile):
    """Positions, normals, uvs and indices of `profile` turned about y."""
    # Each profile segment's outward normal in the (r, y) plane.
    seg_normals = []
    for (r0, y0), (r1, y1) in zip(profile, profile[1:]):
        dr, dy = r1 - r0, y1 - y0
        seg_normals.append(normalize((dy, -dr)))

    def end_normal(i, at_start):
        """Segment i's normal at one end: shared with its neighbour there
        when the profile bends gently, its own at a crease."""
        n = seg_normals[i]
        j = i - 1 if at_start else i + 1
        if 0 <= j < len(seg_normals):
            m = seg_normals[j]
            if math.acos(max(-1.0, min(1.0, n[0] * m[0] + n[1] * m[1]))) < CREASE:
                return normalize((n[0] + m[0], n[1] + m[1]))
        return n

    length = [0.0]
    for (r0, y0), (r1, y1) in zip(profile, profile[1:]):
        length.append(length[-1] + math.hypot(r1 - r0, y1 - y0))

    positions, normals, uvs, indices = [], [], [], []
    for i, ((r0, y0), (r1, y1)) in enumerate(zip(profile, profile[1:])):
        rings = []
        for (r, y), n, v in ((( r0, y0), end_normal(i, True), length[i]),
                             ((r1, y1), end_normal(i, False), length[i + 1])):
            ring = len(positions)
            for j in range(SEGMENTS + 1):  # the seam column twice, for its uv
                a = 2 * math.pi * j / SEGMENTS
                c, s = math.cos(a), math.sin(a)
                positions.append((r * c, y, r * s))
                normals.append(normalize((n[0] * c, n[1], n[0] * s)))
                uvs.append((j / SEGMENTS, 1 - v / length[-1]))
            rings.append(ring)
        a, b = rings
        for j in range(SEGMENTS):
            # Counter-clockwise from outside, profile running upwards.
            indices += [a + j, b + j, a + j + 1, a + j + 1, b + j, b + j + 1]
    return positions, normals, uvs, indices


def check_winding(positions, normals, indices):
    """Every triangle with area faces the way its normals do."""
    for t in range(0, len(indices), 3):
        p = [positions[i] for i in indices[t:t + 3]]
        e1 = [p[1][k] - p[0][k] for k in range(3)]
        e2 = [p[2][k] - p[0][k] for k in range(3)]
        face = (e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2],
                e1[0] * e2[1] - e1[1] * e2[0])
        if sum(x * x for x in face) < 1e-12:
            continue  # a sliver at the axis
        n = [sum(normals[i][k] for i in indices[t:t + 3]) for k in range(3)]
        assert sum(face[k] * n[k] for k in range(3)) > 0, f"triangle {t // 3} faces inwards"


def main():
    binary = bytearray()
    views, accessors, meshes, materials, nodes = [], [], [], [], []

    def add_view(data, target):
        while len(binary) % 4:
            binary.append(0)
        views.append({"buffer": 0, "byteOffset": len(binary), "byteLength": len(data), "target": target})
        binary.extend(data)
        return len(views) - 1

    def add_floats(rows, kind):
        flat = [x for row in rows for x in row]
        view = add_view(struct.pack(f"<{len(flat)}f", *flat), 34962)
        width = len(rows[0])
        accessor = {"bufferView": view, "componentType": 5126, "count": len(rows), "type": kind}
        if kind == "VEC3":
            accessor["min"] = [min(r[k] for r in rows) for k in range(width)]
            accessor["max"] = [max(r[k] for r in rows) for k in range(width)]
        accessors.append(accessor)
        return len(accessors) - 1

    for name, profile, colour, glass in PARTS:
        positions, normals, uvs, indices = lathe(profile)
        check_winding(positions, normals, indices)
        p = add_floats(positions, "VEC3")
        n = add_floats(normals, "VEC3")
        t = add_floats(uvs, "VEC2")
        iv = add_view(struct.pack(f"<{len(indices)}I", *indices), 34963)
        accessors.append({"bufferView": iv, "componentType": 5125, "count": len(indices), "type": "SCALAR"})
        pbr = {"baseColorFactor": [linear(c) for c in colour] + [1.0]}
        if not glass:
            pbr["metallicFactor"] = 0.88
            pbr["roughnessFactor"] = 0.28
        material = {
            "name": name,
            "pbrMetallicRoughness": pbr,
        }
        if glass:
            material["emissiveFactor"] = [glass["glow"]] * 3
            material["extensions"] = {
                "KHR_materials_transmission": {"transmissionFactor": 1.0},
                "KHR_materials_ior": {"ior": glass["ior"]},
                "KHR_materials_volume": {"thicknessFactor": glass["thickness"]},
            }
        materials.append(material)
        meshes.append({"name": name, "primitives": [{
            "attributes": {"POSITION": p, "NORMAL": n, "TEXCOORD_0": t},
            "indices": len(accessors) - 1, "material": len(materials) - 1,
        }]})
        nodes.append({"name": name, "mesh": len(meshes) - 1})

    # The wax: a GPU fluid volume node inside the bottle.
    wax = len(nodes)
    nodes.append({
        "name": "Wax", "translation": [0.0, WAX_FLOOR, 0.0],
        "extras": {"volume": WAX},
    })

    # The lamp is drawn at 0.6 of the profile's size, which puts it about as
    # tall as the scene's orbit, standing in the middle of it. Indices above
    # were counted without it; it goes first, so every one moves up by one.
    nodes.insert(0, {"name": "Lava Lamp", "scale": [0.6, 0.6, 0.6], "children": [1, 2, 3, wax + 1]})
    document = {
        "asset": {"version": "2.0", "generator": "make_lamp.py"},
        "extensionsUsed": ["KHR_materials_transmission", "KHR_materials_ior", "KHR_materials_volume"],
        "scene": 0,
        "scenes": [{"nodes": [0]}],
        "nodes": nodes,
        "meshes": meshes,
        "materials": materials,
        "accessors": accessors,
        "bufferViews": views,
        "buffers": [{"byteLength": len(binary)}],
    }

    text = json.dumps(document, separators=(",", ":")).encode()
    text += b" " * (-len(text) % 4)
    binary += b"\0" * (-len(binary) % 4)
    out = struct.pack("<III", 0x46546C67, 2, 12 + 8 + len(text) + 8 + len(binary))
    out += struct.pack("<II", len(text), 0x4E4F534A) + text
    out += struct.pack("<II", len(binary), 0x004E4942) + bytes(binary)
    target = Path(__file__).with_name("lamp.glb")
    target.write_bytes(out)
    print(f"{target}: {len(out)} bytes")


if __name__ == "__main__":
    main()
