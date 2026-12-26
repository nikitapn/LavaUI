#!/usr/bin/env python3
"""Drives the engine itself, by its agent: walks, carries, digs, saves, and
looks at the pictures. Nothing is shown and no compositor is needed.

  forge/tests/test_engine.py build/forge/LavaForgeEngine [unittest arguments]
"""
import base64
import importlib.util
import json
import re
import signal
import collections
import math
import os
import pathlib
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest
import zlib

ENGINE = sys.argv.pop(1) if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else "build/forge/LavaForgeEngine"
ROOT = pathlib.Path(__file__).resolve().parents[2]


def pixels(png):
    """Width, height and rows of RGB triples of an 8 bit PNG."""
    at, data = 8, b""
    while at < len(png):
        size, kind = struct.unpack(">I4s", png[at:at + 8])
        body = png[at + 8:at + 8 + size]
        if kind == b"IHDR":
            width, height, _, colour = struct.unpack(">IIBB", body[:10])
        elif kind == b"IDAT":
            data += body
        at += 12 + size
    n = {2: 3, 6: 4}[colour]
    raw, rows, above = zlib.decompress(data), [], bytearray(width * n)
    for y in range(height):
        start = y * (width * n + 1)
        way, row = raw[start], bytearray(raw[start + 1:start + 1 + width * n])
        for i in range(len(row)):
            left = row[i - n] if i >= n else 0
            up, corner = above[i], above[i - n] if i >= n else 0
            if way == 1:
                row[i] = (row[i] + left) & 255
            elif way == 2:
                row[i] = (row[i] + up) & 255
            elif way == 3:
                row[i] = (row[i] + (left + up) // 2) & 255
            elif way == 4:
                p = left + up - corner
                a, b, c = abs(p - left), abs(p - up), abs(p - corner)
                row[i] = (row[i] + (left if a <= b and a <= c else up if b <= c else corner)) & 255
        rows.append([tuple(row[i:i + 3]) for i in range(0, len(row), n)])
        above = row
    return width, height, rows


def orange(rgb):
    """The coat of a player."""
    return rgb[0] > 90 and rgb[0] > 2.2 * rgb[1] and rgb[0] > 3 * rgb[2]


def wood(rgb):
    return rgb[0] > 60 and 1.15 * rgb[1] < rgb[0] < 1.9 * rgb[1] and rgb[1] > 1.5 * rgb[2]


# Who one is on a server is kept in there, and not among one's own.
STATE = tempfile.TemporaryDirectory()


class Engine:
    def __init__(self, *args, env=None):
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            self.port = s.getsockname()[1]
        self.log = tempfile.TemporaryFile("w+")
        self.process = subprocess.Popen([ENGINE, "--headless", "--size", "480x270", *args], stderr=self.log,
                                        env={**os.environ, "LAVA_FORGE_AGENT_PORT": str(self.port), "XDG_STATE_HOME": STATE.name, **(env or {})})
        for _ in range(200):
            try:
                self.connect().close()
                return
            except OSError:
                if self.process.poll() is not None:
                    raise RuntimeError("the engine did not start:\n" + self.said())
                time.sleep(0.05)
        raise RuntimeError("the engine does not listen")

    def said(self):
        self.log.seek(0)
        return self.log.read()

    def connect(self):
        return socket.create_connection(("127.0.0.1", self.port), timeout=60)

    def lines(self, *asked):
        """All in one go, so that they are done before the same tick."""
        with self.connect() as s, s.makefile("rb") as answers:
            s.sendall(b"".join(json.dumps(a).encode() + b"\n" for a in asked))
            return [json.loads(answers.readline()) for _ in asked]

    def __call__(self, cmd, **args):
        answer = self.lines({"cmd": cmd, **args})[0]
        if not answer["ok"]:
            raise RuntimeError(f"{cmd}: {answer['error']}")
        return answer

    def picture(self, **how):
        return pixels(base64.b64decode(self("screenshot", **how)["png_base64"]))

    def stop(self):
        self.process.terminate()
        return self.process.wait(20)


def count(picture, colour):
    return sum(colour(p) for row in picture[2] for p in row)


class OnFlatGround(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.folder = tempfile.TemporaryDirectory()
        here = pathlib.Path(cls.folder.name)
        scene = {
            "version": 1,
            "camera": {"target": [0, 1, 0], "yaw": 0, "pitch": 0.3, "distance": 9},
            "nodes": [{
                "id": 1, "parent": -1, "name": "Ground",
                "voxel": {"brickDepth": 13, "extent": 16384, "seed": 9,
                          "procedural": str(ROOT / "Examples/ForgeWater/Flat.procedural")},
            }],
        }
        cls.scene = here / "scene.json"
        cls.scene.write_text(json.dumps(scene))
        cls.engine = Engine()

    @classmethod
    def tearDownClass(cls):
        code = cls.engine.stop()
        cls.folder.cleanup()
        assert code == 0, f"the engine ended with {code}:\n{cls.engine.said()}"

    def setUp(self):
        self.engine("set_paused", paused=False)
        self.engine("load_scene", path=str(self.scene))
        self.engine("set_paused", paused=True)

    def player(self, id):
        return next(p for p in self.engine("get_scene")["players"] if p["id"] == id)

    def test_somebody_walks_and_carries_a_crate(self):
        e = self.engine
        me = e("join", at=[0, 0.2, 0], heading=[0, 0, 1])["player"]
        crate = e("crate", at=[0, 0.5, 6])["thing"]
        e("tick", ticks=60)
        self.assertTrue(self.player(me)["on_ground"])
        with self.assertRaisesRegex(RuntimeError, "too far"):
            e("act", player=me, action="lift", thing=crate)

        e("steer", player=me, keys=["forward"], target=[0, 0, 6])
        while self.player(me)["at"][2] < 4.4:
            before = self.player(me)["at"][2]
            e("tick", ticks=20)
            self.assertAlmostEqual(self.player(me)["at"][2] - before, 0.6, delta=0.15, msg="1.8 m/s")
        e("steer", player=me)
        e("act", player=me, action="lift", thing=crate)
        self.assertEqual(self.player(me)["holding"], crate)

        # Off to the side with it, at a run.
        e("steer", player=me, keys=["forward", "boost"], heading=[1, 0, 0])
        e("tick", ticks=120)
        at = self.player(me)["at"]
        self.assertGreater(at[0], 7)
        thing = e("things", kind="loose")["things"][0]
        self.assertLess(math.dist(thing["at"], at), 2.5)
        self.assertGreater(thing["at"][1], 0.7)

        # Both, from where the light comes from.
        e("set_orbit_camera", target=[at[0], 1, at[2]], look_from=[at[0], 1.6, at[2] + 5])
        there = e.picture()
        self.assertGreater(count(there, orange), 50)
        self.assertGreater(count(there, wood), 300)
        e("set_orbit_camera", target=[at[0], 1, at[2] - 50], look_from=[at[0], 1.6, at[2] - 40])
        self.assertEqual(count(e.picture(), orange), 0, "nobody is there")

        e("steer", player=me)
        e("act", player=me, action="put")
        e("tick", ticks=240)
        thing = e("things", kind="loose")["things"][0]
        self.assertTrue(thing["asleep"])
        self.assertAlmostEqual(thing["at"][1], 0.3, delta=0.1)

    def test_two_ask_for_one_crate_at_once(self):
        e = self.engine
        a = e("join", at=[-1, 0.2, 0], heading=[1, 0, 0])["player"]
        b = e("join", at=[1, 0.2, 0], heading=[-1, 0, 0])["player"]
        crate = e("crate", at=[0, 0.4, 0])["thing"]
        e("tick", ticks=60)
        e("set_paused", paused=False)
        one, other = e.lines({"cmd": "act", "player": a, "action": "lift", "thing": crate},
                             {"cmd": "act", "player": b, "action": "lift", "thing": crate})
        self.assertEqual((one["outcome"], other["outcome"]), ("done", "taken"))
        self.assertEqual(one["tick"], other["tick"])
        e("leave", player=a)
        e("act", player=b, action="lift", thing=crate)

    def test_the_picture_follows_the_ground_and_the_water(self):
        e = self.engine
        e("set_orbit_camera", target=[0, 0, 0], look_from=[0, 14, 12])
        before = e.picture()
        e("dig", at=[0, 0, 0], radius=4)
        e("tick", ticks=9)
        pit = e.picture()
        middle = pit[1] // 2, pit[0] // 2
        self.assertLess(sum(pit[2][middle[0]][middle[1]]), sum(before[2][middle[0]][middle[1]]) * 0.6, "a dark pit")
        e("pour", at=[0, 1, 0], radius=3)
        e("tick", ticks=600)
        water = e("get_scene")["water"]
        self.assertGreater(water["stored"], 50)
        self.assertEqual(water["late"], 0, "it was waited for")
        full = e.picture()[2][middle[0]][middle[1]]
        self.assertGreater(full[2], 1.15 * full[0], f"it is blue: {full}")

    def test_a_saved_world_goes_on_where_it_was(self):
        e = self.engine
        me = e("join", at=[0, 0.2, 0], heading=[0, 0, 1])["player"]
        crate = e("crate", at=[0, 0.5, 1.2])["thing"]
        e("dig", at=[8, 0, 0], radius=3)
        e("tick", ticks=60)
        e("act", player=me, action="lift", thing=crate)
        folder = pathlib.Path(self.folder.name) / "save"
        e("save_world", path=str(folder))
        e("set_orbit_camera", target=[4, 0, 0], look_from=[4, 9, -9])
        saved, was = e.picture(), self.player(me)
        e("load_scene", path=str(self.scene))
        self.assertEqual(e("get_scene")["count"], 0)
        e("load_world", path=str(folder))
        self.assertEqual(self.player(me)["holding"], crate)
        self.assertLess(math.dist(self.player(me)["at"], was["at"]), 0.05)
        e("set_orbit_camera", target=[4, 0, 0], look_from=[4, 9, -9])
        again = e.picture()
        off = sum(max(abs(a - b) for a, b in zip(p, q)) > 40 for r, s in zip(saved[2], again[2]) for p, q in zip(r, s))
        self.assertLess(off, 0.01 * saved[0] * saved[1], "it looks the same")
        # They still walk, though the engine counts their input anew.
        e("steer", player=me, keys=["forward"], heading=[0, 0, 1])
        e("tick", ticks=60)
        self.assertGreater(self.player(me)["at"][2], was["at"][2] + 1)

    def test_nonsense_is_answered_and_nothing_more(self):
        e = self.engine
        with e.connect() as s, s.makefile("rb") as answers:
            for line in (b"", b"nonsense", b"[]", b'{"cmd":"fly"}', b'{"cmd":"tick","ticks":-1}', b'{"cmd":"tick","ticks":99999999}',
                         b'{"cmd":"dig","at":[1,2],"radius":1}', b'{"cmd":"dig","at":[0,0,0],"radius":1e30}', b'{"cmd":"leave","player":"7:7"}',
                         b'{"cmd":"act","player":"x","action":"put"}', b'{"cmd":"load_scene","path":"/nowhere"}', b'{"cmd":"ping","typo":1}',
                         b"\xff\xfe\x00"):
                s.sendall(line + b"\n")
                self.assertFalse(json.loads(answers.readline())["ok"], line)
        # In pieces, and by somebody who has said all they will say.
        with e.connect() as s:
            for piece in (b'{"cmd":', b'"ping"', b"}\n"):
                s.sendall(piece)
                time.sleep(0.03)
            s.shutdown(socket.SHUT_WR)
            self.assertTrue(json.loads(s.makefile("rb").readline())["ok"])
        with e.connect() as s:  # gone before the picture is
            s.sendall(b'{"cmd":"screenshot"}\n')
        with e.connect() as s, self.assertRaises(OSError):  # and somebody who never ends
            for _ in range(200):
                s.sendall(b"x" * 65536)
                time.sleep(0.002)
        self.assertTrue(e("ping")["ok"])

    def test_people_are_told_apart_and_walk(self):
        e = self.engine
        left, right = (e("join", at=[x, 0.2, 0], heading=[0, 0, 1])["player"] for x in (-1, 1))
        e("tick", ticks=60)

        def seen(**how):
            e("set_orbit_camera", target=[0, 1, 0], look_from=[0, 1.5, 4])
            return e.picture(**how)

        def coats(picture):
            half = picture[0] // 2
            return [sum(orange(p) for row in picture[2] for p in part(row)) for part in (lambda r: r[:half], lambda r: r[half:])]
        alike = coats(seen())
        self.assertGreater(min(alike), 100)
        # Whoever one goes with wears the orange one, and others do not.
        e("follow", player=left, distance=5)
        e("tick", ticks=2)
        picture = e.picture()
        aside = [p for row in picture[2] for i, p in enumerate(row) if abs(i - picture[0] / 2) > picture[0] / 8]
        self.assertGreater(count(picture, orange), 50)
        self.assertEqual(sum(map(orange, aside)), 0)
        e("leave", player=right)
        e("tick", ticks=60)

        def trousers(picture):
            """How wide the lowest quarter of the figure is."""
            dark = lambda p: p[2] > 1.4 * p[0] and sum(p) < 200
            return max(sum(dark(p) for p in row) for row in picture[2])
        e("set_orbit_camera", target=[-1, 0.8, 0], look_from=[-4, 4, 0])
        stands = trousers(e.picture())
        e("steer", player=left, keys=["forward", "boost"])
        widest = 0
        for _ in range(12):
            e("tick", ticks=4)
            z = self.player(left)["at"][2]
            e("set_orbit_camera", target=[-1, 0.8, z], look_from=[-4, 4, z])
            widest = max(widest, trousers(e.picture()))
        self.assertGreater(widest, 1.8 * stands, "their legs part")

    def test_lines_show_how_ground_and_water_are_made(self):
        e = self.engine
        e("dig", at=[0, 0, 0], radius=4)
        e("tick", ticks=9)
        e("pour", at=[0, -1, 0], radius=2)
        e("tick", ticks=300)
        e("set_orbit_camera", target=[0, 0, 0], look_from=[0, 14, 12])
        pools = e("inspect")["bodies"]
        self.assertEqual(len(pools), 1)
        self.assertAlmostEqual(pools[0]["volume"], e("get_scene")["water"]["stored"], delta=0.5)
        self.assertLess(math.hypot(pools[0]["at"][0], pools[0]["at"][2]), 2)
        self.assertGreater(pools[0]["awake"], 0)

        def off(a, b):
            return sum(max(abs(x - y) for x, y in zip(p, q)) > 40 for r, s in zip(a[2], b[2]) for p, q in zip(r, s))

        def shown(**what):
            e("inspect", **what)
            e.picture()  # asks for them
            e("tick", ticks=9)
            return e.picture()
        plain = shown()
        same = off(plain, shown())
        for what in "bricks", "octree", "water":
            self.assertGreater(off(plain, shown(**{what: True})), same + 200, what)
        self.assertLess(off(plain, shown()), same + 200)
        e("load_scene", path=str(self.scene))
        self.assertEqual(e("inspect")["bodies"], [])

    def test_wires_are_thin_and_as_many_as_there_are_insulators(self):
        e = self.engine
        a = e("build", kind="power.pylon", at=[-20, 0, 0], heading=[1, 0, 0])["part"]
        b = e("build", kind="power.pylon", at=[20, 0, 0], heading=[1, 0, 0], construct=int(a.split(":")[0]), cell=[0, 0, 160])["part"]
        e("set_orbit_camera", target=[1, 13, -1], look_from=[1, 24, 23])
        # They are thinner than a pixel, and fainter with fewer samples.
        e("set_msaa", samples=8)
        e("tick", ticks=2)
        e.picture()
        bare = e.picture()
        e("tie", part=a, to=b)
        e("tick", ticks=2)
        hung = e.picture()
        x = hung[0] // 2
        rows = [y for y in range(hung[1]) if max(abs(p - q) for p, q in zip(bare[2][y][x], hung[2][y][x])) > 25]
        wires = [y for y in rows if y - 1 not in rows]
        above = [y for y in wires if y < hung[1] * 0.75]
        self.assertGreaterEqual(len(above), 3, rows)
        self.assertLessEqual(len(rows), 3 * len(wires), "and none is a rope")

    def test_time_goes_by_and_one_world_is_opened_at_a_time(self):
        e = self.engine
        e("set_paused", paused=False)
        began = e("get_scene")["tick"]
        time.sleep(1)
        self.assertAlmostEqual(e("get_scene")["tick"] - began, 60, delta=8)
        load = {"cmd": "load_scene", "path": str(self.scene)}
        # The one that is refused is answered first.
        self.assertEqual(sorted(a["ok"] for a in e.lines(load, load)), [False, True])
        self.assertLess(e("get_scene")["tick"], 30)


class WhatAnAgentCan(unittest.TestCase):
    def test_every_command_has_a_tool_that_says_how(self):
        source = (ROOT / "forge/engine/agent.cpp").read_text()
        spec = importlib.util.spec_from_file_location("mcp", ROOT / "tools/lava_forge_mcp.py")
        mcp = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mcp)
        # The desk is the app's own.
        self.assertEqual(set(re.findall(r'cmd == "(\w+)"', source)) - {"desk"}, set(mcp.TOOLS))
        asked = set(re.findall(r"\w+", source[source.index("struct AgentAsk") : source.index("using Point")]))
        for name, tool in mcp.TOOLS.items():
            self.assertLessEqual(set(tool["inputSchema"]["properties"]) - {"output_path"}, asked, name)
            self.assertLessEqual(set(tool["inputSchema"]["required"]), set(tool["inputSchema"]["properties"]), name)

    def test_it_says_where_it_crashed(self):
        engine = Engine()
        engine.process.send_signal(signal.SIGSEGV)
        self.assertEqual(engine.process.wait(10), -signal.SIGSEGV)
        self.assertIn("crashed at", engine.said())
        self.assertRegex(engine.said(), r"LavaForgeEngine\(.*\+0x")

    def test_an_edited_shader_is_used_at_once(self):
        with tempfile.TemporaryDirectory() as folder:
            for file in (ROOT / "Sources/CLavaForgeRender/shaders").iterdir():
                if file.is_file():
                    (pathlib.Path(folder) / file.name).write_bytes(file.read_bytes())
            engine = Engine(env={"LAVA_FORGE_SHADERS": folder})
            try:
                engine("new_scene")
                before = engine.picture()
                tonemap = pathlib.Path(folder) / "tonemap.frag"
                text = tonemap.read_text()
                end = text.rindex("}")
                tonemap.write_text(text[:end] + "  outColor = vec4(1, 0, 0, 1);\n" + text[end:])
                red = lambda p: p[0] > 200 and p[1] < 60 and p[2] < 60
                self.assertLess(count(before, red), 100)
                until = time.time() + 20
                while count(engine.picture(), red) < 100_000:
                    self.assertLess(time.time(), until, "the old one is still drawn")
                    time.sleep(0.2)
            finally:
                self.assertEqual(engine.stop(), 0)

    def test_things_are_changed_by_their_numbers(self):
        with tempfile.TemporaryDirectory() as folder:
            engine = Engine()
            try:
                engine("new_scene")
                engine("set_paused", paused=True)
                cube = engine("arrange", action="add", kind="cube", at=[3, 1, 0], sides=[4, 1, 1], rotation=[0, 90, 0], color=[1, 0, 0], roughness=0.9)["selected"]
                light = engine("arrange", action="add", kind="light", at=[0, 3, 0], shines="spot", intensity=7, inner=10, outer=30)["selected"]
                listed = {n["node"]: (n["kind"], n["thing"] != "") for n in engine("arrange", action="list")["nodes"]}
                self.assertEqual((listed[cube], listed[light]), (("cube", True), ("light", True)))
                with self.assertRaisesRegex(RuntimeError, "three numbers"):
                    engine("arrange", node=cube, sides=[1, 2])
                engine("arrange", node=cube, action="frame")
                self.assertEqual(engine("set_orbit_camera")["target"], [3, 1, 0])

                path = pathlib.Path(folder) / "scene.json"
                engine("save_scene", path=str(path))
                nodes = {n["name"]: n for n in json.loads(path.read_text())["nodes"]}
                self.assertEqual(nodes["Cube"]["scale"], [4, 1, 1])
                self.assertAlmostEqual(abs(nodes["Cube"]["rotation"][1]), 0.7071, places=3)
                self.assertAlmostEqual(nodes["Cube"]["roughness"], 0.9, places=3)
                self.assertEqual((nodes["Light"]["light"]["intensity"], nodes["Light"]["light"]["outerAngleDegrees"]), (7, 30))

                engine("arrange", node=cube, action="delete")
                engine("reset_scene")
                self.assertIn("Cube", [n["name"] for n in engine("arrange", action="list")["nodes"]])
                self.assertFalse(engine("set_water_aging", enabled=False)["water_aging"])
                self.assertFalse(engine("get_settings")["water_aging"])
            finally:
                self.assertEqual(engine.stop(), 0)


class UnderASky(unittest.TestCase):
    """Day and night over a planet. The world is made here, for its size."""

    def test_the_sun_comes_and_goes(self):
        with tempfile.TemporaryDirectory() as folder:
            scene = pathlib.Path(folder) / "scene.json"
            scene.write_text(json.dumps({"version": 1, "nodes": [{
                "id": 1, "parent": -1, "name": "Planet",
                "voxel": {"brickDepth": 11, "extent": 4096, "seed": 9}}]}))
            engine = Engine()
            try:
                engine("load_scene", path=str(scene))
                radius = engine("get_scene")["planet_radius"]
                engine("set_orbit_camera", look_from=[radius * 1.2, 0, 0], target=[radius, 60, 0])
                self.assertNotIn("sky", engine("get_settings"))
                light = {}
                for hour in (12, 0):
                    engine("set_sky", hour=hour, day_minutes=30, speed=2)
                    sky = engine("get_settings")["sky"]
                    self.assertAlmostEqual((sky["hour"] - hour + 12) % 24 - 12, 0, delta=0.1)
                    self.assertEqual((sky["day_minutes"], sky["speed"]), (30, 2))
                    _, _, rows = engine.picture()
                    light[hour] = sum(sum(pixel) for row in rows for pixel in row)
                self.assertGreater(light[12], 3 * light[0])
                before = engine("get_settings")["sky"]["time"]
                time.sleep(1)
                self.assertAlmostEqual(engine("get_settings")["sky"]["time"] - before, 2, delta=0.6)
                # Paused it stands still, and another day keeps the hour.
                engine("set_paused", paused=True)
                hour = engine("get_settings")["sky"]["hour"]
                engine("set_sky", day_minutes=100)
                self.assertAlmostEqual(engine("get_settings")["sky"]["hour"], hour, delta=0.05)
                self.assertFalse(engine.lines({"cmd": "set_sky", "speed": "fast"})[0]["ok"])
                engine("set_sky", enabled=False)
                self.assertNotIn("sky", engine("get_settings"))

                # Its ground coarser, and finer again: as it was.
                def ground(pixels):
                    engine("set_orbit_camera", pixels=pixels)
                    for _ in range(3):
                        engine.picture()
                    return engine.picture()[2]
                usual, coarse, same = ground(32), ground(64), ground(32)
                other = lambda rows: sum(max(abs(a - b) for a, b in zip(p, q)) > 6 for r, s in zip(rows, usual) for p, q in zip(r, s))
                self.assertGreater(other(coarse), 10 * other(same) + 50)
            finally:
                self.assertEqual(engine.stop(), 0)


class OnTwoWorlds(unittest.TestCase):
    """A planet and its moon: the camera goes from one to the other, and what
    is done is done where it is."""

    def test_there_and_back(self):
        with tempfile.TemporaryDirectory() as folder:
            scene = pathlib.Path(folder) / "scene.json"
            scene.write_text(json.dumps({"version": 1, "nodes": [
                {"id": 1, "parent": -1, "name": "Planet", "voxel": {"brickDepth": 11, "extent": 4096, "seed": 9}},
                {"id": 2, "parent": -1, "name": "Luna", "position": [20000, 0, 0],
                 "voxel": {"brickDepth": 9, "extent": 1024, "seed": 10}}]}))
            engine = Engine()
            try:
                engine("load_scene", path=str(scene))
                worlds = engine("get_scene")["worlds"]
                self.assertEqual([w["name"] for w in worlds], ["Planet", "Luna"])
                self.assertEqual([w["airless"] for w in worlds], [False, True])
                engine("set_sky", hour=12, speed=0)
                self.assertEqual([w["body"] for w in engine("get_scene")["worlds"]], ["Home", "Moon"])
                home, luna = (w["planet_radius"] for w in worlds)
                settings = lambda: engine("get_settings")
                body = lambda name: next(b for b in settings()["sky"]["bodies"] if b["name"] == name)

                # Where the moon is, and the two places before and after the
                # one where the camera is carried over.
                eye = engine("set_orbit_camera", look_from=[0, 1.7 * home, 0], target=[0, 0, 0])["eye"]
                self.assertLess(math.dist(eye, [0, 1.7 * home, 0]), 0.1, "straight down it is where it was asked to be")
                moon = body("Moon")
                far = luna / math.sin(math.radians(moon["degrees_wide"] / 2))
                there = [e + d * far for e, d in zip(eye, moon["direction"])]
                apart = math.hypot(*there)
                middle = (apart - luna + 0.8 * home) / 1.8
                pictures = []
                for along, world in ((middle - 1, 0), (middle + 1, 1)):
                    at = [x / apart * along for x in there]
                    engine("set_orbit_camera", world=0, look_from=at, target=there)
                    pictures.append(engine.picture())
                    self.assertEqual(settings()["camera_world"], world)
                off = sum(max(abs(a - b) for a, b in zip(p, q)) > 40 for r, s in zip(pictures[0][2], pictures[1][2]) for p, q in zip(r, s))
                self.assertLess(off, 0.005 * pictures[0][0] * pictures[0][1], "nobody sees that it was carried over")

                # On the ground there, the planet stands in the sky.
                engine("set_orbit_camera", world=1, look_from=[-luna - 90, 1, 0], target=[-luna - 1000, 200, 0])
                engine.picture()
                self.assertEqual((settings()["camera_world"], settings()["world_pictures"]), (1, 1))
                self.assertGreater(body("Home")["degrees_wide"], 8)
                engine("set_orbit_camera", world=1, look_from=[-luna - 90, 1, 30], target=[-luna, 0, 0])
                crate = engine("crate", at=[-luna - 60, 0, 0])["thing"]
                me = engine("join", at=[-luna - 60, 0, 4])["player"]
                time.sleep(1)
                moves = engine("get_scene")
                self.assertAlmostEqual(moves["gravity"], 1.62, places=4)
                self.assertEqual([(p["id"], p["world"]) for p in moves["players"]], [(me, 1)])
                self.assertEqual([t["id"] for t in engine("things")["things"]], [crate])
                self.assertEqual(engine("things", world=0)["count"], 0)
                self.assertFalse(engine.lines({"cmd": "dig", "at": [0, 0, 0], "radius": 1, "world": 7})[0]["ok"])

                saved = pathlib.Path(folder) / "saved"
                engine("save_world", path=str(saved))
                engine("load_world", path=str(saved))
                self.assertEqual(settings()["camera_world"], 1, "with who is there")
                self.assertEqual(engine("get_scene")["players"][0]["world"], 1)
            finally:
                self.assertEqual(engine.stop(), 0)


SERVER = pathlib.Path(ENGINE).with_name("LavaForgeServer")


@unittest.skipUnless(SERVER.exists(), "there is no server")
class AShip(unittest.TestCase):
    """Boarded, flown and put down again, with what is in it."""

    def test_there_and_down_again(self):
        with tempfile.TemporaryDirectory() as folder:
            scene = pathlib.Path(folder) / "scene.json"
            node = lambda i, kind, at, **more: {"id": i, "parent": -1, "name": kind, "position": at, "mesh": {"primitive": {"_0": kind}}, **more}
            scene.write_text(json.dumps({"version": 1, "nodes": [
                node(1, "cube", [0, -0.5, 0], scale=[4000, 1, 4000]), node(2, "ship", [0, 1.65, 0], loose={"density": 250}),
                node(3, "crate", [1, 1.0, 1.5], loose={"density": 250})]}))
            engine = Engine()
            try:
                engine("load_scene", path=str(scene))
                self.assertEqual(engine("get_scene")["skipped"], [])
                ship = engine("things", kind="ship")["things"][0]["id"]
                other = engine("ship", at=[20, 0, 0], heading=[0, 0, 1])["thing"]
                engine("set_paused", paused=True)
                engine("tick", ticks=240)
                how = lambda i: next(t for t in engine("things", kind="ship")["things"] if t["id"] == i)
                self.assertAlmostEqual(how(other)["at"][1], 1.6, delta=0.05)
                engine("set_orbit_camera", look_from=[-9, 4, 12], target=[0, 0, 0])
                before = engine.picture()

                me = engine("join", at=[0, 0.7, -0.6], heading=[0, 0, -1])["player"]
                self.assertEqual(engine.lines({"cmd": "act", "player": me, "action": "helm", "thing": other})[0]["outcome"], "too far")
                engine("act", player=me, action="helm", thing=ship)
                engine("steer", player=me, keys=["up"])
                engine("tick", ticks=120)
                engine("steer", player=me, keys=["forward"], yaw=0.01)
                engine("tick", ticks=60)
                engine("steer", player=me, keys=["forward"])
                engine("tick", ticks=60)
                up = how(ship)
                self.assertTrue(up["engines"])
                self.assertGreater(up["speed"], 10)
                self.assertGreater(up["height"], 8)
                self.assertLess(up["at"][0], -3, "it turned to the left")
                self.assertEqual(engine("things", kind="loose")["things"][0]["aboard"], ship)
                engine("follow", player=me, distance=4)
                after = engine.picture()
                self.assertNotEqual(before[2], after[2])
                blue = sum(b > 200 and b > r + 60 for row in after[2] for r, g, b in row)
                self.assertGreater(blue, 100, "its engines burn")

                engine("steer", player=me, keys=[])
                engine("act", player=me, action="land")
                for _ in range(30):
                    engine("tick", ticks=60)
                    if not how(ship)["engines"]:
                        break
                self.assertFalse(how(ship)["engines"])
                engine("act", player=me, action="leave_helm")
                engine("tick", ticks=60)
                self.assertNotIn("aboard", engine("things", kind="loose")["things"][0])
                self.assertEqual(engine("get_scene")["players"][0]["aboard"], "")
            finally:
                self.assertEqual(engine.stop(), 0)


class ABuilding(unittest.TestCase):
    """Put up through the agent, by the owner and by somebody in it."""

    def test_a_gate_in_a_wall(self):
        with tempfile.TemporaryDirectory() as folder:
            scene = pathlib.Path(folder) / "scene.json"
            scene.write_text(json.dumps({"version": 1, "nodes": [{
                "id": 1, "parent": -1, "name": "Ground", "position": [0, 0, 0], "voxel": {
                    "seed": 9, "extent": 16384, "brickDepth": 13, "procedural": str(ROOT / "Examples/ForgeWater/Flat.procedural")}}]}))
            engine = Engine()
            try:
                engine("load_scene", path=str(scene))
                engine("set_paused", paused=True)
                self.assertIn("struct.gate.sluice", engine("parts")["kinds"])
                gate = engine("build", kind="struct.gate.sluice", at=[0, 0, 0], heading=[0, 0, 1], cell=[0, -4, 0])
                town = int(gate["part"].split(":")[0])
                engine("build", kind="struct.cement.4", construct=town, cell=[12, -4, 0], material=1)
                engine("build", kind="struct.cement.4", construct=town, cell=[-16, -4, 0])
                self.assertEqual(engine.lines({"cmd": "build", "kind": "struct.cement.1", "construct": town, "cell": [0, 0, 0]})[0]["error"],
                                 "something is built there")
                engine("tick", ticks=2)
                engine("set_orbit_camera", look_from=[1.5, 3, 10], target=[1.5, 1.5, 0])
                shut = engine.picture()
                rust = lambda p: p[0] > p[2] + 40 and p[0] > p[1] + 25
                self.assertGreater(count(shut, rust), 1000, "a brick wall and the panel")

                me = engine("join", at=[1.5, 0.1, -2], heading=[0, 0, 1])["player"]
                engine("tick", ticks=30)
                engine("act", player=me, action="set", thing=gate["thing"], open=1)
                engine("tick", ticks=300)
                state = engine("things", kind="gate")["things"][0]
                self.assertEqual((state["open"], state["part"]), (1, gate["part"]))
                opened = engine.picture()
                self.assertNotEqual(shut[2], opened[2])
                made = engine("act", player=me, action="build", kind="power.lamp", construct=town, cell=[5, -1, -12])
                engine("tick", ticks=2)
                self.assertEqual([t["part"] for t in engine("things", kind="lamp")["things"]], [made["part"]])
                pieces = [p["kind"] for t in engine("things", kind="pieces")["things"] for p in t["pieces"]]
                self.assertEqual(sorted(pieces), ["power.lamp", "struct.cement.4", "struct.cement.4", "struct.gate.sluice"])
                # Pointed at the end of the brick wall, another one goes there.
                there = engine("snap", kind="struct.cement.4", look_from=[12, 1.5, 0.5], target=[4, 1.5, 0.5])
                self.assertEqual((there["by"], there["cell"], there["construct"], there["fits"]), ("part", [28, -4, 0], town, True))
                beside = engine("build", kind="struct.cement.4", look_from=[12, 1.5, 0.5], target=[4, 1.5, 0.5])["part"]
                self.assertEqual(engine("snap", kind="struct.cement.4", look_from=[16, 1.5, 0.5], target=[4, 1.5, 0.5])["part"], beside)
                engine("unbuild", part=beside)
                walls = engine("row", kind="struct.cement.2", construct=town, cell=[-24, -4, -40], to_cell=[24, -4, -40], material=2)["pieces"]
                self.assertEqual([w["cell"][0] for w in walls], list(range(-24, 25, 8)))
                pump = engine("build", kind="pipe.pump", construct=town, cell=[-20, 0, -30])["part"]
                laid = engine("pipe", **{"from": [-4.875, 0.125, -6.75]}, target=[2.1, 0.125, -5])["pieces"]
                self.assertEqual({p["kind"] for p in laid} - {"pipe.straight.4", "pipe.straight.2", "pipe.straight.1", "pipe.elbow90"}, set())
                self.assertEqual(laid[0]["cell"], [-20, 0, -27])
                for part in [pump] + [p["part"] for p in walls + laid]:
                    engine("unbuild", part=part)
                engine("tick", ticks=2)
                plc = engine("build", kind="logic.plc", construct=town, cell=[8, 0, -12])["part"]
                self.assertEqual(engine("get_program", part=plc)["state"], "empty")
                engine("program", part=plc, source="PROGRAM Main\n x := 1;\nEND_PROGRAM\n", name="Mine")
                for _ in range(200):
                    engine("tick", ticks=6)
                    program = engine("get_program", part=plc)
                    if program["state"] != "compiling":
                        break
                    time.sleep(0.02)
                self.assertEqual((program["state"], program["name"]), ("broken", "Mine"))
                self.assertTrue(program["why"])
                engine("unbuild", part=plc)
                # The laptop has one that is nowhere and has power.
                desk = lambda action, **k: next(c for c in json.loads(engine("desk", action=action, **k)["source"])["controllers"] if c["id"] == "laptop")
                self.assertEqual(desk("status")["status"], "STOPPED")
                self.assertIn("PROGRAM Main", desk("status")["source"], "something to begin with")
                desk("deploy", part="laptop", source="PROGRAM Main\n PRINT_INT(42);\nEND_PROGRAM\n")
                for _ in range(200):
                    engine("tick", ticks=6)
                    now = desk("status")
                    if now["status"] != "COMPILING":
                        break
                    time.sleep(0.02)
                self.assertEqual((now["status"], now["console"][-1:]), ("RUNNING", ["42"]), now)
                desk("stop", part="laptop")
                self.assertEqual(desk("clear_console", part="laptop")["console"], [])
                engine("tick", ticks=12)
                self.assertEqual((desk("status")["status"], desk("status")["console"]), ("STOPPED", []))
                # A touchscreen, which somebody works with the mouse.
                screen = engine("build", kind="logic.hmi", construct=town, cell=[-12, 1, 30], rot=0)["part"]
                engine("tick", ticks=6)
                engine("set_orbit_camera", look_from=[-2.6, 2.2, 10], target=[-2.6, 0, 9.4])
                engine("set_walking", active=True)
                engine("tick", ticks=30)
                self.assertEqual(engine("mouse", hold=True)["aimed"], 0)
                # It is lower than their eyes.
                for _ in range(40):
                    at = engine("mouse", dy=12)
                    if at["aimed"] == 1:
                        break
                    engine("tick", ticks=1)
                    engine.picture()
                self.assertEqual(at["aimed"], 1, "it is before them")
                on = engine("mouse", button=0)
                self.assertTrue(on["cursor"])
                engine.picture()
                moved = engine("mouse", dx=30, dy=20)
                self.assertEqual(moved["aimed"], 2)
                self.assertGreater(moved["x"], on["x"])
                self.assertGreater(moved["y"], on["y"])
                engine("mouse", button=0)  # it has no power
                engine("mouse", button=1)
                engine.picture()
                self.assertNotEqual(engine("mouse")["aimed"], 2)
                engine("unbuild", part=screen)
                # A gate there goes up by a click.
                sluice = engine("build", kind="struct.gate.sluice", construct=town, cell=[-16, -4, 30])["part"]
                engine("tick", ticks=2)
                engine.picture()
                self.assertEqual(engine("mouse")["aimed"], 1)
                engine("mouse", button=0)
                engine("tick", ticks=60)
                self.assertGreater(next(t["open"] for t in engine("things", kind="gate")["things"] if t["part"] == sluice), 0)
                # With the build tool in hand the same click builds.
                engine("tool", kind="pipe.pump")
                engine.picture()
                self.assertEqual(engine("mouse")["aimed"], 0)
                engine("mouse", button=0)
                engine("tick", ticks=2)
                pumps = [p["part"] for t in engine("things", kind="pieces")["things"] for p in t["pieces"] if p["kind"] == "pipe.pump"]
                self.assertEqual(len(pumps), 1)
                engine("undo")
                engine("tool", active=False)
                engine("mouse", hold=False)
                engine("set_walking", active=False)
                engine("unbuild", part=sluice)
                engine("act", player=me, action="unbuild", part=made["part"])
                engine("tick", ticks=2)
                self.assertEqual(engine("things", kind="lamp")["things"], [])
            finally:
                self.assertEqual(engine.stop(), 0)


class TheBuildTool(unittest.TestCase):
    """As the app has it: a pointer over the picture, and what it is about to build."""

    @staticmethod
    def onto(p):
        """Where a place is in the picture, seen from (0, 7, 10) towards (0, 0.5, 0)."""
        eye, ahead = (0, 7, 10), (0, -6.5 / math.hypot(6.5, 10), -10 / math.hypot(6.5, 10))
        up = (0, -ahead[2], ahead[1])
        off = [p[k] - eye[k] for k in range(3)]
        dot = lambda a, b: sum(x * y for x, y in zip(a, b))
        far, half = dot(off, ahead), math.tan(math.radians(25))
        return {"x": 0.5 + off[0] / far / half / 2 * 720 / 1280, "y": 0.5 - dot(off, up) / far / half / 2}

    def test_all_that_it_does(self):
        with tempfile.TemporaryDirectory() as folder:
            scene = pathlib.Path(folder) / "scene.json"
            scene.write_text(json.dumps({"version": 1, "nodes": [{"id": 1, "parent": -1, "name": "Ground", "voxel": {
                "seed": 9, "extent": 16384, "brickDepth": 13, "procedural": str(ROOT / "Examples/ForgeWater/Flat.procedural")}}]}))
            engine = Engine()
            try:
                engine("load_scene", path=str(scene))
                engine("set_paused", paused=True)
                engine("set_orbit_camera", look_from=[0, 7, 10], target=[0, 0.5, 0])
                point = lambda p, what="hover", **more: engine("pointer", action=what, **self.onto(p), **more)
                built = lambda: collections.Counter(p["kind"] for t in engine("things")["things"] for p in t.get("pieces", []))
                cables = lambda: sum(t["kind"] == "cable" for t in engine("things")["things"])

                # A wall dragged out over the ground, and then up. All of this
                # while the world stands still.
                engine("tool", kind="struct.cement.2")
                empty = engine.picture()
                point([-3, 0, -5], "down")
                self.assertEqual(len(point([3, 0, -5], "move")["pieces"]), 4)
                engine("tool", kind="struct.cement.2", port=1)
                shown = point([3, 3, -5], "move")["pieces"]
                self.assertEqual(len(shown), 8)
                green = lambda p: p[1] > p[0] + 40 and p[1] > p[2] + 30
                self.assertGreater(count(engine.picture(), green), 3 * count(empty, green), "it is seen before it is there")
                self.assertEqual(built(), {})
                point([3, 3, -5], "up")
                self.assertEqual(built(), {"struct.cement.2": 8})
                engine("undo")
                self.assertEqual(built(), {})
                engine("redo")
                self.assertEqual(built(), {"struct.cement.2": 8})
                engine("undo")

                town = int(engine("build", kind="pipe.pump", at=[0, 0, 0], heading=[0, 0, 1], cell=[-8, 0, 0])["part"].split(":")[0])
                for kind, cell in ("pipe.tank.small", [8, 0, 4]), ("struct.gate.sluice", [-6, -4, -20]), ("power.lamp", [-16, 0, 0]), ("power.pole", [14, 0, -8]):
                    engine("build", kind=kind, construct=town, cell=cell)
                engine("tick", ticks=1)
                had = built()
                engine("tool", mode="route")
                point([-1.875, 0.125, 0.75], "click")
                way = point([2, 0.125, 1.375])["pieces"]
                self.assertEqual((way[0]["cell"], sum(p["kind"] == "pipe.elbow90" for p in way)), ([-8, 0, 3], 1))
                point([2, 0.125, 1.375], "click")
                piped = built()
                without = piped - collections.Counter(["struct.gate.sluice"])
                self.assertEqual((piped - had).total(), len(way))

                engine("tool", mode="cable")
                lamp, pole = [-3.9, 0.6, 0.125], [3.6, 0.6, -1.9]
                point(lamp, "click")
                point(pole, "click")
                self.assertEqual(cables(), 1)
                # The same two again, and it goes.
                point(lamp, "click")
                self.assertEqual(cables(), 0, "on from the pole, back to the lamp")
                engine("undo")
                self.assertEqual(cables(), 1)

                engine("tool", mode="operate")
                gate = [0, 1, -4.8]
                self.assertEqual(point(gate)["part"], f"{town}:3")
                point(gate, "down")
                point([0, 1.8, -4.8], "move")
                point([0, 1.8, -4.8], "up")
                engine("tick", ticks=600)
                state = lambda: engine("things", kind="gate")["things"][0]["open"]
                self.assertTrue(0.1 < state() < 0.9, state())
                point(gate, "click")
                engine("tick", ticks=600)
                self.assertEqual(state(), 0, "a click shuts one that is open at all")
                engine("set", thing=engine("things", kind="gate")["things"][0]["id"], open=0.25)
                engine("tick", ticks=600)

                engine("tool", mode="remove")
                point(gate, "click")
                self.assertEqual(built(), without)
                for wanted in (piped, piped, had):  # the gate, the cable, the pipe
                    engine("undo")
                    self.assertEqual(built(), wanted)
                    self.assertEqual(state(), 0.25, "it is set as it was")
                self.assertEqual(cables(), 0)
                for _ in range(3):
                    engine("redo")
                self.assertEqual((built(), cables()), (without, 1))
                engine("tool", active=False)

                # Saved as a scene while it stands still, and reset to that.
                other = pathlib.Path(folder) / "again.json"
                engine("save_scene", path=str(other))
                self.assertEqual(engine("get_scene")["path"], str(other))
                with self.assertRaisesRegex(RuntimeError, "no folder"):
                    engine("save_scene", path=str(pathlib.Path(folder) / "none/scene.json"))
                engine("load_scene", path=str(other))
                self.assertEqual((built(), cables()), (without, 1))
            finally:
                self.assertEqual(engine.stop(), 0)


class TheBrush(unittest.TestCase):
    """What the ground is shaped with, over the picture as the build tool."""

    def test_all_that_it_does(self):
        onto = TheBuildTool.onto
        with tempfile.TemporaryDirectory() as folder:
            scene = pathlib.Path(folder) / "scene.json"
            scene.write_text(json.dumps({"version": 1, "nodes": [{"id": 1, "parent": -1, "name": "Ground", "voxel": {
                "seed": 9, "extent": 16384, "brickDepth": 13, "procedural": str(ROOT / "Examples/ForgeWater/Flat.procedural")}}]}))
            engine = Engine()
            try:
                engine("load_scene", path=str(scene))
                engine("set_paused", paused=True)
                engine("set_orbit_camera", look_from=[0, 7, 10], target=[0, 0.5, 0])
                point = lambda p, what="click": engine("pointer", action=what, **onto(p))

                def height(x, z):
                    # Where a crate comes to lie. It is taken away again.
                    crate = engine("crate", at=[x, 6, z])["thing"]
                    engine("tick", ticks=240)
                    y = next(t["at"][1] for t in engine("things", kind="loose")["things"] if t["id"] == crate)
                    engine("remove", thing=crate)
                    return y - 0.3

                engine("brush", mode="add", kind="box", radius=1.5)
                point([0, 0, 0])
                self.assertAlmostEqual(height(0, 0), 1.5, delta=0.15)
                engine("brush_undo")
                self.assertAlmostEqual(height(0, 0), 0, delta=0.15)

                # Drawn along: strokes that overlap. A carved trench.
                engine("brush", mode="carve", radius=1)
                point([-3, 0, 0], "down")
                for x in range(-2, 4):
                    point([x, 0, 0], "move")
                point([3, 0, 0], "up")
                for x in (-3, 0, 3):
                    self.assertLess(height(x, 0), -0.5)

                engine("brush", kind="stamp", mode="add", radius=1, path=str(ROOT / "Examples/ForgeDemo/Assets/lamp.glb"))
                engine("brush", active=False)  # its outline is no ground
                before = engine.picture()
                engine("brush", kind="stamp", mode="add", radius=1)
                point([0, 0, -6])
                engine("brush", active=False)
                # Shadows come to rest over some pictures, a little at a time.
                other = lambda: sum(max(abs(p - q) for p, q in zip(a, b)) > 6 for x, y in zip(before[2], engine.picture()[2]) for a, b in zip(x, y))
                self.assertGreater(other(), 400)
                engine("brush_undo")
                self.assertLess(other(), 20)
                with self.assertRaisesRegex(RuntimeError, "none.glb"):
                    engine("brush", kind="stamp", path="none.glb")

                engine("brush", mode="spring", flow=5)
                point([4, 0, 4])
                point([4, 0, 4])
                springs = lambda: [t["flow"] for t in engine("things", kind="spring")["things"]]
                self.assertEqual(springs(), [5], "clicked again it is chosen")
                engine("brush", mode="spring", flow=9)
                self.assertEqual(springs(), [9])
                # Each back on its own, and what was dragged in one.
                engine("brush", mode="spring", flow=7)
                for wanted in [5], []:
                    engine("undo")
                    self.assertEqual(springs(), wanted)
                for wanted in [5], [7]:
                    engine("redo")
                    self.assertEqual(springs(), wanted)
                engine("tick", ticks=60)
                self.assertGreater(engine("get_scene")["water"]["stored"], 3)
                engine("brush", mode="water", radius=1.5)
                had = engine("get_scene")["water"]["added"]
                point([-4, 0, 4])
                engine("tick", ticks=6)
                self.assertGreater(engine("get_scene")["water"]["added"], had + 3)
                engine("brush", active=False)
            finally:
                self.assertEqual(engine.stop(), 0)


class Arranging(unittest.TestCase):
    """Things of a scene by their handles, as the app does it."""

    def test_all_that_it_does(self):
        onto = TheBuildTool.onto
        with tempfile.TemporaryDirectory() as folder:
            scene = pathlib.Path(folder) / "scene.json"
            scene.write_text(json.dumps({"version": 1, "nodes": [{"id": 1, "parent": -1, "name": "Ground", "voxel": {
                "seed": 9, "extent": 16384, "brickDepth": 13, "procedural": str(ROOT / "Examples/ForgeWater/Flat.procedural")}}]}))
            engine = Engine()
            try:
                engine("load_scene", path=str(scene))
                engine("set_paused", paused=True)
                engine("set_orbit_camera", look_from=[0, 7, 10], target=[0, 0.5, 0])
                near = lambda a, b: self.assertLess(math.dist(a, b), 0.06, (a, b))
                light = lambda: sum(sum(p) for row in engine.picture()[2] for p in row) / (480 * 270 * 3)
                point = lambda p, what="hover", **more: engine("pointer", action=what, **onto(p), **more)

                def drag(a, b):
                    point(a, "down"), point(b, "move"), point(b, "up")
                    return engine("arrange")

                before = light()
                cube = engine("arrange", action="add", kind="cube")
                self.assertEqual((cube["name"], cube["density"]), ("Cube", 0))
                near(cube["target"], [0, 0.5, -0.77])
                at = [0, 0.5, 0]
                engine("arrange", at=at)
                # An arm is 0.16 of how far off it is.
                arm = 0.16 * math.dist([0, 7, 10], at)
                orange = lambda rgb: rgb[0] > 200 and rgb[1] < 90 and rgb[2] < 90
                self.assertGreater(count(engine.picture(), orange), 30, "a red arm")
                near(drag([arm * 0.8, 0.5, 0], [arm * 0.8 + 2, 0.5, 0])["target"], [2, 0.5, 0])
                near(drag([2, 0.5 + arm * 0.8, 0], [2, 1.5 + arm * 0.8, 0])["target"], [2, 1.5, 0])
                self.assertEqual(engine("arrange")["undoes"], "Move Cube")
                engine("undo")
                near(engine("arrange")["target"], [2, 0.5, 0])
                engine("redo")
                near(engine("arrange")["target"], [2, 1.5, 0])
                engine("undo"), engine("undo")
                near(engine("arrange")["target"], at)

                engine("arrange", mode="scale")
                near(drag([arm * 0.5, 0.5, 0], [arm * 1.5, 0.5, 0])["sides"], [2, 1, 1])
                engine("arrange", mode="turn")
                # Round the upright ring, a quarter.
                ring = arm * 0.86
                drag([ring * math.sin(0.8), 0.5, ring * math.cos(0.8)], [-ring * math.cos(0.8), 0.5, ring * math.sin(0.8)])
                self.assertEqual(engine("arrange")["undoes"], "Turn Cube")

                # Two metres wide, it is along Z now: that is where a crate finds
                # it, and not at its side.
                for x, z, on in (0, 0.8, True), (0.9, 0, False):
                    crate = engine("crate", at=[x, 1.6, z], size=0.2)["thing"]
                    engine("tick", ticks=200)
                    y = next(t["at"][1] for t in engine("things", kind="loose")["things"] if t["id"] == crate)
                    self.assertAlmostEqual(y, 1.1 if on else 0.1, delta=0.05)
                    engine("remove", thing=crate)

                # Taken hold of and let go again, nothing was done.
                self.assertEqual(engine("arrange", at=at, mode="move")["undoes"], "Turn Cube")
                point([0, 0.5 + arm * 0.8, 0], "down"), point([0, 0.5 + arm * 0.8, 0], "up")
                self.assertEqual(engine("arrange")["undoes"], "Turn Cube")

                # Picked by a click, away from it nothing but the ground.
                chosen = engine("arrange")["selected"]
                point([4, 0, -4], "click")
                self.assertEqual(engine("arrange")["selected"], 0)
                engine("arrange", action="add", kind="crate"), engine("arrange", at=[0, 0.3, -1.33], density=0), point([4, 0, 4], "click")
                point([0, 0.95, 0.3], "click")
                self.assertEqual(engine("arrange")["selected"], chosen, "and not what is behind it")
                engine("undo"), engine("undo"), engine("arrange", thing=next(t["id"] for t in engine("things")["things"] if t["kind"] not in ("loose", "ship")))

                other = engine("arrange", action="duplicate")
                self.assertEqual(other["name"], "Cube 2")
                loose = engine("arrange", density=300, name="Crate of tea", at=[-3, 3, 0])
                self.assertEqual(loose["undoes"], "Change Crate of tea")
                engine("tick", ticks=200)
                self.assertLess(engine("arrange")["target"][1], 0.6, "it fell")
                engine("arrange", action="delete")
                self.assertEqual(engine("arrange")["selected"], -1)
                for _ in range(2):
                    engine("undo")
                self.assertEqual((engine("arrange")["name"], engine("arrange")["density"]), ("Cube 2", 0))
                with self.assertRaisesRegex(RuntimeError, "cannot be so"):
                    engine("arrange", size=0)

                # In colour, and lights where there are none.
                engine("arrange", action="add", kind="sphere"), engine("arrange", at=[0, 1.5, 3], size=2, color=[0, 0.6, 0])
                green = lambda rgb: rgb[1] > 60 and rgb[1] > 2 * max(rgb[0], rgb[2])
                self.assertGreater(count(engine.picture(), green), 2000)
                engine("arrange", color=[0, 0.6, 0, 0])
                self.assertLess(count(engine.picture(), green), 700, "it is seen through")
                self.assertEqual(engine("arrange")["undoes"], "Change Sphere")
                engine("undo")
                bright = light()
                engine("studio", on=False)
                dark = light()
                self.assertLess(dark, bright * 0.3)
                self.assertEqual(engine("arrange", action="add", kind="light")["name"], "Light")
                engine("arrange", at=[0, 4, 3])
                self.assertGreater(light(), dark * 1.25)
                engine("undo"), engine("undo"), engine("studio", on=True)

                # A model with its picture, as one step, and picked by its shape.
                engine("set_orbit_camera", look_from=[0, 1.6, -9], target=[0, 0, -11.5])
                lamp = engine("arrange", action="import", path=str(ROOT / "Examples/ForgeDemo/Assets/lava_lamp.glb"))
                self.assertEqual((lamp["name"], lamp["undoes"], lamp["skipped"]), ("lava_lamp", "Import lava_lamp", []))
                marble = lambda: count(engine.picture(), lambda rgb: rgb[1] > 25 and rgb[1] > 1.4 * max(rgb[0], rgb[2]))
                there = marble()
                self.assertGreater(there, 1000)
                # It is one thing: what hangs on it goes where it goes.
                at = lamp["target"]
                engine("arrange", at=[at[0] + 50, at[1], at[2]])
                self.assertLess(marble(), there / 10)
                engine("undo")
                self.assertGreater(marble(), there * 0.9)
                copy = engine("arrange", action="duplicate")
                self.assertEqual(copy["name"], "lava_lamp 2")
                self.assertGreater(copy["target"][0] ** 2 + (copy["target"][2] - at[2]) ** 2, 0.5)
                engine("arrange", action="delete"), engine("undo"), engine("undo")
                engine("undo")
                self.assertLess(marble(), there / 10)
                engine("redo")
                self.assertGreater(marble(), there * 0.9)
                with self.assertRaisesRegex(RuntimeError, "cannot be read"):
                    engine("arrange", action="import", path="/none.glb")
                engine("undo"), engine("set_orbit_camera", look_from=[0, 7, 10], target=[0, 0.5, 0])

                # What a camera of the scene sees, in a picture of its own.
                box = engine("arrange", action="add", kind="cube", at=[0, 4, -30], size=2, color=[1, 0, 0])
                self.assertEqual(box["sides"], [2, 2, 2])
                with self.assertRaisesRegex(RuntimeError, "not a camera"):
                    engine("arrange", action="preview")
                eye = engine("arrange", action="add", kind="camera", at=[0, 4, -20], target=[0, 4, -30])
                with self.assertRaisesRegex(RuntimeError, "No camera"):
                    engine.picture(preview=True)
                # Shadows come to rest over some pictures.
                usual = [engine.picture() for _ in range(4)][-1]
                engine("arrange", action="preview")
                red = lambda p: count(p, lambda rgb: rgb[0] > 60 and rgb[0] > 2 * max(rgb[1], rgb[2]))
                seen = engine.picture(preview=True)
                self.assertEqual(seen[:2], (420, 760))
                # Two metres of 9 m off, in 45 degrees from top to bottom.
                side = 760 * 2 / (2 * 9 * math.tan(math.radians(22.5)))
                self.assertLess(abs(red(seen) - side * side), 0.08 * side * side)
                other = sum(max(abs(a - b) for a, b in zip(p, q)) > 6 for a, b in zip(engine.picture()[2], usual[2]) for p, q in zip(a, b))
                self.assertLess(other, 50)
                engine("arrange", target=[0, 4, -10])
                self.assertEqual(red(engine.picture(preview=True)), 0)
                engine("undo")
                self.assertGreater(red(engine.picture(preview=True)), 0)
                engine("arrange", action="delete")
                with self.assertRaisesRegex(RuntimeError, "camera is gone|No camera"):
                    engine.picture(preview=True)
                self.assertEqual(eye["name"], "Camera")
                for _ in range(4):
                    engine("undo")

                # A group by its handles: moved, turned and larger, with what is on it.
                engine("set_orbit_camera", look_from=[0, 7, 10], target=[0, 0.5, 0])
                engine("arrange", action="add", kind="group", at=[-3, 0.5, 4], name="Set")
                engine("arrange", action="add", kind="cube", at=[-3, 0.5, 2], color=[1, 0, 0], name="Hangs")
                self.assertEqual(engine("undo") and engine("arrange")["name"], "Cube 3")
                engine("redo")

                def pick(p):
                    # The ground first, or a handle may be before it.
                    point([5, 0, -4], "click"), point(p, "click")
                    return engine("arrange")
                group = lambda: [t["id"] for t in engine("things", limit=200)["things"] if t["kind"] == "group"][-1]
                engine("arrange", thing=group(), mode="move")
                arm = 0.16 * math.dist([0, 7, 10], [-3, 0.5, 4])
                near(drag([arm * 0.8 - 3, 0.5, 4], [arm * 0.8 - 4, 0.5, 4])["target"], [-4, 0.5, 4])
                hangs = pick([-4.3, 1, 1.8])
                self.assertEqual(hangs["name"], "Hangs")
                near(hangs["target"], [-4, 0.5, 2])
                engine("undo")
                near(engine("arrange")["target"], [-3, 0.5, 4])
                near(pick([-3.4, 1, 1.8])["target"], [-3, 0.5, 2])
                engine("arrange", thing=group(), size=2)
                larger = pick([-3.8, 1.5, 0])
                near(larger["target"], [-3, 0.5, 0])
                self.assertEqual(larger["sides"], [2, 2, 2])
                for _ in range(5):
                    engine("undo")

                # Scripts of a project move and paint what is seen, and nothing else.
                library = pathlib.Path(folder) / "libScripts.so"
                subprocess.run(["cc", "-shared", "-fPIC", "-Wall", "-Werror", "-I", str(ROOT / "ForgeSDK/Sources/CLavaForgeScriptABI/include"),
                                str(ROOT / "forge/tests/test_scripts.c"), "-o", str(library), "-lm"], check=True)
                with self.assertRaisesRegex(RuntimeError, "no script library"):
                    engine("load_scripts", path=folder + "/none.so")
                broken = pathlib.Path(folder) / "broken.so"
                broken.write_text("nothing")
                with self.assertRaises(RuntimeError):
                    engine("load_scripts", path=str(broken))
                self.assertEqual(engine("load_scripts", path=str(library))["scripts"], ["Slide", "Ring", "Paint", "Chase", "Wrong"])
                engine("set_orbit_camera", look_from=[0, 7, -30], target=[0, 0.5, -40])
                added = lambda kind, at, called, **how: (engine("arrange", action="add", kind=kind, at=at, name=called, **how),
                                                         engine("arrange", action="")["selected"])[1]
                script = lambda node, *to: engine("set_script", node=node, **dict(zip(("name", "parameters"), to)))
                on = lambda ticks: [(engine("tick", ticks=10), engine.picture()) for _ in range(ticks // 10)]
                slides = added("cube", [-3, 0.5, -40], "Goal", color=[1, 0, 0])
                script(slides, "Slide", "speed = 2")
                engine.picture()
                near(script(slides)["seen"], [-3, 0.5, -40])
                on(60)
                near(script(slides)["seen"], [-1, 0.5, -40])
                near(engine("arrange")["target"], [-3, 0.5, -40])
                chases = added("sphere", [5, 3, -40], "Chaser")
                script(chases, "Chase")
                on(30)
                near(script(chases)["seen"], [0, 3, -40])
                # Another speed: it starts over from where it is, and undone it does as before.
                script(slides, "Slide", "speed = 0"), on(30)
                near(script(slides)["seen"], [0, 0.5, -40])
                self.assertEqual(engine("undo") and script(slides)["parameters"], "speed = 2")
                script(slides, "Slide", "bad"), engine.picture()
                self.assertEqual(script(slides)["problems"], ['Goal: Slide refused "bad": bad is no number'])
                script(slides, "None"), engine.picture()
                self.assertEqual(script(slides)["problems"], ["Goal: there is no script None"])
                script(slides, "Wrong"), on(10)
                self.assertEqual(script(slides)["problems"], [])
                green = lambda p: count(p, lambda rgb: rgb[1] > 40 and rgb[1] > 2 * max(rgb[0], rgb[2]))
                usual = green(engine.picture())
                script(slides, "Paint"), on(10)
                self.assertGreater(green(engine.picture()), usual + 300)
                # While no time goes by, no script goes on; and one taken off leaves nothing behind.
                script(slides, "Slide", "speed = 1"), on(10)
                rests = script(slides)["seen"]
                engine.picture(), engine.picture()
                near(script(slides)["seen"], rests)
                script(slides, ""), engine.picture()
                near(script(slides)["seen"], [-3, 0.5, -40])
                self.assertLess(abs(green(engine.picture()) - usual), 30)
                group = added("group", [2, 0, -40], "Round")
                hangs = added("cube", [4, 0.5, -40], "On it")
                script(group, "Ring"), on(10)
                # Up by one, and a quarter round with what it hangs on.
                near(script(hangs)["seen"], [2, 1.5, -42])
                # Another library, and the same scripts go on.
                os.utime(library, (1, 1))
                engine("load_scripts", path=str(library)), on(10)
                near(script(hangs)["seen"], [2, 1.5, -42])
                # Taken off, what it moved is back too, and what others move stays.
                script(slides, "Slide", "speed = 2"), on(30)
                script(group, ""), engine.picture()
                near(script(hangs)["seen"], [4, 0.5, -40])
                near(script(slides)["seen"], [-2, 0.5, -40])
                for node in (slides, chases, group):
                    engine("arrange", node=node, action="delete")

                # By another renderer all goes on: what is there, by its number, and what can be undone.
                engine("set_orbit_camera", look_from=[0, 7, 10], target=[0, 0.5, 0])
                moved = added("cube", [2, 3, 2], "Stays", color=[1, 0, 0])
                engine("arrange", at=[3, 3, 2])
                script(moved, "Paint"), on(10)
                had, green_had, tick = engine("things", limit=200)["things"], green(engine.picture()), engine("get_scene")["tick"]
                # Smoother edges, or none, with the same things in the picture.
                usual = engine("set_msaa")["samples"]
                for samples in (1, 2, 8, 4):
                    self.assertEqual(engine("set_msaa", samples=samples)["samples"], samples)
                    self.assertLess(abs(green(engine.picture()) - green_had), 0.1 * green_had)
                with self.assertRaises(RuntimeError):
                    engine("set_msaa", samples=3)
                self.assertEqual(engine("set_msaa", samples=2)["samples"], 2)
                traced = engine("set_ray_tracing")["ray_tracing"]
                self.assertFalse(engine("set_ray_tracing", enabled=False)["ray_tracing"])
                self.assertEqual([(t["id"], t["kind"]) for t in engine("things", limit=200)["things"]], [(t["id"], t["kind"]) for t in had])
                self.assertLess(engine("get_scene")["tick"], tick + 30)
                on(10)
                self.assertLess(abs(green(engine.picture()) - green_had), 0.1 * green_had)
                self.assertEqual(engine("set_ray_tracing", enabled=True)["ray_tracing"], traced)
                self.assertEqual(engine("set_msaa")["samples"], 2, "another renderer goes on with it")
                engine("set_msaa", samples=usual)
                engine("undo")
                near(engine("arrange")["target"], [3, 3, 2])
                engine("undo"), engine("undo")
                self.assertEqual(len(engine("things", limit=200)["things"]), len(had) - 1)

                # The wax of a lava lamp goes on by itself, and through a change to the lamp.
                engine("arrange", action="add", kind="lava", at=[0, 0, -30])
                engine("set_orbit_camera", look_from=[0, 1.2, -25.5], target=[0, 1.1, -30])
                other = lambda p, q: sum(max(abs(a - b) for a, b in zip(c, d)) > 70 for x, y in zip(p[2], q[2]) for c, d in zip(x, y))
                first = engine.picture()
                self.assertLess(other(engine.picture(), first), 5, "it is paused")
                for _ in range(40):
                    engine("tick", ticks=6), engine.picture()
                then = engine.picture()
                moved = other(then, first)
                self.assertGreater(moved, 200)
                engine("arrange", color=[0.95, 0.55, 0.12])
                self.assertLess(other(engine.picture(), then), moved / 5)
                engine("undo"), engine("undo"), engine("set_orbit_camera", look_from=[0, 7, 10], target=[0, 0.5, 0])

                # Its cabin is lit: that puts no light out.
                engine("arrange", action="add", kind="ship")
                engine("arrange", at=[30, 3, 0])
                engine("arrange", thing=engine("things", kind="ship")["things"][0]["id"], action="duplicate")
                self.assertGreater(light(), before * 0.9)

                # Painted, and so it is in the scene.
                ship = engine("arrange")
                engine("arrange", at=[ship["target"][0], ship["target"][1], ship["target"][2] - 25])
                engine("set_orbit_camera", look_from=[ship["target"][0], 6, ship["target"][2] - 12], target=[ship["target"][0], 1, ship["target"][2] - 25])
                red = lambda: count(engine.picture(), lambda rgb: rgb[0] > 60 and rgb[0] > 2 * max(rgb[1], rgb[2]))
                usual = red()
                engine("arrange", color=[1, 0, 0])
                painted = red()
                self.assertGreater(painted, usual + 2000)
                engine("save_scene", path=str(scene))
                engine("load_scene", path=str(scene))
                engine("set_orbit_camera", look_from=[ship["target"][0], 6, ship["target"][2] - 12], target=[ship["target"][0], 1, ship["target"][2] - 25])
                self.assertGreater(red(), painted * 0.8)
                names = {n["name"] for n in json.loads(scene.read_text())["nodes"]}
                self.assertEqual(names, {"Ground", "Cube", "Cube 2", "Ship", "Ship 2", "Sphere"})
            finally:
                self.assertEqual(engine.stop(), 0)


class TheWorldsOfAScene(unittest.TestCase):
    """Added, changed and taken away, with what is in the others left alone."""

    def test_they_come_and_go(self):
        with tempfile.TemporaryDirectory() as folder:
            shelves = pathlib.Path(folder) / "shelves"
            shelves.mkdir()
            engine = Engine(env={"TMPDIR": str(shelves)})

            def done():
                end = time.monotonic() + 90
                while engine("ping")["opening"]:
                    self.assertLess(time.monotonic(), end)
                    time.sleep(0.05)
                return engine("get_scene")

            def nodes():
                engine("save_scene", path=str(pathlib.Path(folder) / "scene.json"))
                return json.loads((pathlib.Path(folder) / "scene.json").read_text())

            try:
                with self.assertRaisesRegex(RuntimeError, "no world open"):
                    engine("world", action="add", name="Moon")
                engine("new_scene")
                self.assertEqual([w["planet_radius"] for w in done()["worlds"]], [0])
                self.assertGreater(len({p for row in engine.picture()[2][::9] for p in row[::9]}), 5)
                # Something to see round it, which stays with the scene.
                engine("set_orbit_camera", look_from=[0, 1, 6], target=[0, 3, 0])
                corner = lambda: [p for row in engine.picture()[2][:60:6] for p in row[::12]]
                plain = corner()
                with self.assertRaisesRegex(RuntimeError, "side posx"):
                    engine("surround", path=folder)
                engine("surround", path=str(ROOT / "Examples/ForgeDemo/Assets/skybox"))
                stars = corner()
                self.assertGreater(len(set(stars)), 4 * len(set(plain)))
                self.assertTrue(nodes()["environment"].endswith("Assets/skybox"))
                engine("surround")
                self.assertEqual(corner(), plain)
                self.assertNotIn("environment", nodes())

                engine("arrange", action="add", kind="cube")
                engine("world", action="add", name="Home", seed=9, size=4096, depth=11)
                home = done()
                self.assertEqual([w["name"] for w in home["worlds"]], ["Home"])
                radius = home["worlds"][0]["planet_radius"]
                self.assertAlmostEqual(radius, 2500, delta=1)

                # On its ground, something to find again.
                def crate():
                    return next(t["at"] for t in engine("things", kind="loose", world=0)["things"])

                engine("set_orbit_camera", look_from=[60, radius + 80, 60], target=[0, radius, 0])
                engine("arrange", action="add", kind="crate")
                engine("arrange", name="Tea")
                time.sleep(3)
                was = crate()
                engine("dig", at=[was[0] + 20, was[1], was[2]], radius=4)

                # A second one, and with it a way there.
                engine("world", action="add", name="Moon", seed=10, size=2560, depth=10)
                both = done()
                self.assertEqual([(w["name"], round(w["gravity"], 2)) for w in both["worlds"]], [("Home", 9.81), ("Moon", 1.62)])
                self.assertTrue(both["worlds"][1]["body"], "it goes round the first")
                self.assertLess(math.dist(crate(), was), 0.1)
                saved = nodes()
                self.assertEqual({n["name"] for n in saved["nodes"]}, {"Ground", "Cube", "Home", "Tea", "Moon"})
                moon = next(n["id"] for n in saved["nodes"] if n["name"] == "Moon")
                body = next(b for b in saved["sky"]["bodies"] if b.get("node") == moon)

                # Sliders: only the last of them counts.
                for pull in (3, 5, 8):
                    engine("world", world=1, gravity=pull)
                    self.assertFalse(engine("ping")["opening"], "that needs no other ground")
                self.assertEqual(done()["worlds"][1]["gravity"], 8)
                engine("undo")
                self.assertAlmostEqual(done()["worlds"][1]["gravity"], 1.62, places=5)
                engine("redo")
                now = next(b for b in nodes()["sky"]["bodies"] if b.get("node") == moon)
                self.assertAlmostEqual(now["mu"] / body["mu"], 8 / 1.62, delta=0.01)
                engine("world", world=0, sea=-20)
                self.assertEqual(done()["worlds"][0]["sea"], -20)
                self.assertLess(math.dist(crate(), was), 0.1)

                # Back, one after the other.
                engine("undo")
                self.assertIsNone(done()["worlds"][0].get("sea"))
                engine("redo")
                self.assertEqual(done()["worlds"][0]["sea"], -20)

                engine("crate", at=[0, 1700, 0], world=1)
                self.assertEqual(len(engine("things", kind="loose", world=1)["things"]), 1)
                engine("world", action="delete", world=1)
                self.assertEqual([w["name"] for w in done()["worlds"]], ["Home"])
                self.assertFalse(any(b.get("node") == moon for b in nodes()["sky"]["bodies"]))
                self.assertLess(math.dist(crate(), was), 0.1)
                self.assertEqual(len(engine("things", kind="loose", world=0)["things"]), 1, "what was on it is gone")
                engine("undo")
                self.assertEqual(len(done()["worlds"]), 2)
                self.assertEqual(len(engine("things", kind="loose", world=1)["things"]), 1)

                # Another one like it, dug as it is, and with nothing on it.
                engine("world", action="duplicate", world=1)
                three = done()["worlds"]
                self.assertEqual([w["name"] for w in three], ["Home", "Moon", "Moon 2"])
                self.assertEqual(three[2]["gravity"], three[1]["gravity"])
                self.assertTrue(three[2]["body"] and three[2]["body"] != three[1]["body"], three)
                self.assertEqual(len(engine("things", kind="loose", world=2)["things"]), 0)
                engine("world", action="duplicate", world=0)
                four = done()["worlds"]
                self.assertEqual(sorted(w["name"] for w in four), ["Home", "Home 2", "Moon", "Moon 2"])
                self.assertEqual([w["sea"] for w in four if w["name"].startswith("Home")], [-20, -20])
                nodes()
                files = [n["voxel"]["file"] for n in nodes()["nodes"] if n["name"].startswith("Home")]
                self.assertEqual(len(set(files)), 2, "each has a file of its own")
                self.assertLess(math.dist(crate(), was), 0.1)
                engine("undo")
                done()
                engine("undo")
                self.assertEqual([w["name"] for w in done()["worlds"]], ["Home", "Moon"])

                # Half as large: its ground is another.
                engine("world", world=0, size=2048, depth=10)
                small = done()
                self.assertAlmostEqual(small["worlds"][0]["planet_radius"], radius / 2, delta=1)
                engine("load_scene", path=str(pathlib.Path(folder) / "scene.json"))
            finally:
                self.assertEqual(engine.stop(), 0)
            self.assertEqual(list(shelves.iterdir()), [])


class InOneWorld(unittest.TestCase):
    """Two engines and a server, as three machines would have it."""

    @classmethod
    def setUpClass(cls):
        cls.folder = tempfile.TemporaryDirectory()
        here = pathlib.Path(cls.folder.name)
        maker = Engine()
        try:
            scene = here / "scene.json"
            scene.write_text(json.dumps({"version": 1, "nodes": [{
                "id": 1, "parent": -1, "name": "Ground",
                "voxel": {"brickDepth": 13, "extent": 16384, "seed": 9,
                          "procedural": str(ROOT / "Examples/ForgeWater/Flat.procedural")}}]}))
            maker("load_scene", path=str(scene))
            maker("dig", at=[6, 0, 6], radius=2)
            # Beside where they come in, and seen from there.
            maker("crate", at=[0, 1, 3])
            time.sleep(1.5)
            maker("save_world", path=str(here / "world"))
        finally:
            maker.stop()
        with socket.socket(type=socket.SOCK_DGRAM) as s:
            s.bind(("127.0.0.1", 0))
            port = s.getsockname()[1]
        cls.invitation = here / "ours.invite"
        cls.log = tempfile.TemporaryFile("w+")
        cls.command = [SERVER, "--port", str(port), "--keys", here / "keys", "--save", here / "later", "--invitation", cls.invitation]
        cls.serve(here / "world")
        cls.a, cls.b = Engine(), Engine()

    @classmethod
    def serve(cls, world):
        cls.server = subprocess.Popen([*cls.command, "--world", world], stderr=cls.log)
        for _ in range(400):
            if cls.invitation.exists():
                break
            if cls.server.poll() is not None:
                cls.log.seek(0)
                raise RuntimeError("the server did not start:\n" + cls.log.read())
            time.sleep(0.05)

    @classmethod
    def tearDownClass(cls):
        codes = [e.stop() for e in (cls.a, cls.b)]
        if cls.server.poll() is None:
            cls.server.terminate()
        codes.append(cls.server.wait(20))
        cls.folder.cleanup()
        assert codes == [0, 0, 0], codes

    def test_two_of_them(self):
        a, b = self.a, self.b
        # A failed load must return the reason intact and leave the engine
        # able to join the same server with its usual content folders.
        with self.assertRaisesRegex(RuntimeError, r"Flat\.procedural"):
            a("connect", path=str(self.invitation), content=[])
        for engine in (a, b):
            engine("connect", path=str(self.invitation))
        time.sleep(1)
        me, other = a("get_scene"), b("get_scene")
        self.assertNotEqual(me["player"], other["player"])
        self.assertEqual({p["id"] for p in me["players"]}, {me["player"], other["player"]})
        thing = a("things", kind="loose")["things"][0]
        self.assertEqual(b("things", kind="loose")["things"][0]["id"], thing["id"])

        # One of them steps aside and looks at the other, who takes the crate.
        a("steer", player=me["player"], heading=[1, 0, 0], keys=["forward"])
        time.sleep(2)
        a("steer", player=me["player"], heading=[-1, 0, 0.3])
        b("act", player=other["player"], action="lift", thing=thing["id"])
        with self.assertRaisesRegex(RuntimeError, "act"):
            a("act", player=me["player"], action="lift", thing=thing["id"])
        time.sleep(1)
        seen = {p["id"]: p for p in a("get_scene")["players"]}
        self.assertEqual(seen[other["player"]]["holding"], thing["id"])

        # The build tool asks the server, and takes back what it put up.
        kinds = lambda e: [p["kind"] for t in e("things", kind="pieces").get("things", []) for p in t["pieces"]]
        until = lambda e, wanted: any(kinds(e) == wanted or time.sleep(0.05) for _ in range(100))
        a("tool", kind="pipe.tank.small")
        self.assertTrue(a("pointer", x=0.5, y=0.7, action="click")["fits"])
        self.assertTrue(until(b, ["pipe.tank.small"]), kinds(b))
        time.sleep(0.3)  # until the answer is here as well
        a("undo")
        self.assertTrue(until(b, []), (kinds(b), a.said()))
        time.sleep(0.3)
        a("redo")
        self.assertTrue(until(b, ["pipe.tank.small"]), kinds(b))
        a("tool", active=False)
        self.assertGreater(seen[me["player"]]["at"][0], 2)
        for p in b("get_scene")["players"]:
            self.assertLess(math.dist(p["at"], seen[p["id"]]["at"]), 0.02)
        a("set_orbit_camera", look_from=[4, 2.2, -1], target=[0, 1, 0.5])
        picture = a.picture()
        self.assertGreater(count(picture, orange), 100)
        # The world is not theirs.
        for no in ({"cmd": "dig", "at": [0, 0, 0], "radius": 1}, {"cmd": "set_paused", "paused": True}, {"cmd": "crate", "at": [0, 3, 0]}):
            self.assertFalse(a.lines(no)[0]["ok"], no)
        self.assertLess(a("get_scene")["server"]["worst_correction"], 0.3)

        # Who goes is seen to go, and drops what they had.
        b("close")
        time.sleep(1)
        after = a("get_scene")
        self.assertEqual([p["id"] for p in after["players"]], [me["player"]])
        self.assertIsNone(b("ping").get("tick"))

        # Who comes back is where they went from.
        b("connect", path=str(self.invitation))
        a("close")
        time.sleep(0.5)
        a("connect", path=str(self.invitation))
        time.sleep(1)
        again = a("get_scene")
        there = {p["id"]: p["at"] for p in again["players"]}
        self.assertLess(math.dist(there[again["player"]], seen[me["player"]]["at"]), 0.3)
        self.assertEqual(len(there), 2)

        # And the server goes. Another one goes on with the world and knows them.
        self.server.terminate()
        self.assertEqual(self.server.wait(20), 0)
        time.sleep(1)
        self.assertIsNone(a("ping").get("tick"))
        self.serve(pathlib.Path(self.folder.name) / "later")
        a("connect", path=str(self.invitation))
        time.sleep(1)
        again = a("get_scene")
        self.assertLess(math.dist(again["players"][0]["at"], seen[me["player"]]["at"]), 0.3)
        self.server.terminate()
        time.sleep(2)
        with self.assertRaisesRegex(RuntimeError, "invitation"):
            a("connect", path=str(self.invitation))


if __name__ == "__main__":
    unittest.main(verbosity=2)
