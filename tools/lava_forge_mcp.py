#!/usr/bin/env python3
"""Minimal MCP stdio server forwarding 3D scene/render tools to LavaForgeEngine.

Requires LavaForgeEngine running (listens on LAVA_FORGE_AGENT_PORT, default 9877).
"""

from __future__ import annotations

import base64
import json
import os
import socket
import sys
from typing import Any


HOST = os.environ.get("LAVA_FORGE_AGENT_HOST", "127.0.0.1")
PORT = int(os.environ.get("LAVA_FORGE_AGENT_PORT", "9877"))

NODE_KINDS: dict[str, int] = {
    "group": 0,
    "cube": 1,
    "sphere": 2,
    "plane": 3,
    "volume": 4,
    "fluid_volume": 4,
    "camera": 5,
    "light": 6,
    "crate": 8,
    "moon": 9,
}


def engine_call(cmd: str, params: dict[str, Any] | None = None, timeout: float = 60.0) -> dict:
    payload: dict[str, Any] = {"cmd": cmd}
    if params:
        payload.update(params)
    line = json.dumps(payload, separators=(",", ":")) + "\n"
    with socket.create_connection((HOST, PORT), timeout=timeout) as sock:
        sock.sendall(line.encode("utf-8"))
        buf = b""
        while b"\n" not in buf:
            chunk = sock.recv(1 << 20)
            if not chunk:
                break
            buf += chunk
    if not buf:
        raise RuntimeError("empty response from LavaForgeEngine")
    return json.loads(buf.decode("utf-8"))


def tool_result(text: str, is_error: bool = False) -> dict:
    return {"content": [{"type": "text", "text": text}], "isError": is_error}


def image_result(meta: dict, b64: str) -> dict:
    return {
        "content": [
            {"type": "text", "text": json.dumps(meta, indent=2)},
            {"type": "image", "data": b64, "mimeType": "image/png"},
        ]
    }


def _resolve_kind(value: Any) -> int:
    if isinstance(value, int):
        return value
    if isinstance(value, str):
        key = value.strip().lower()
        if key in NODE_KINDS:
            return NODE_KINDS[key]
        return int(key)
    return 1


PLACE = {"type": "array", "items": {"type": "number"}, "minItems": 3, "maxItems": 3}
WORLD = {"type": "integer", "description": "Which of the scene's worlds the place is in, by get_scene: the camera's unless said"}
PLAYER = {"type": "string", "description": "A player's id, from join or get_scene"}


def world_tool(description: str, required: list[str] | None = None, **properties: Any) -> dict:
    return {
        "description": "C++ engine only (build/forge/LavaForgeEngine). " + description,
        "inputSchema": {"type": "object", "properties": properties, "required": required or []},
    }


# What only the C++ engine has: its commands take these arguments as they are.
PROGRAM = {"type": "string", "description": "Structured Text; without it the one there goes on"}
OPEN = {"type": "number", "minimum": 0, "maximum": 1}
BUILDING = {
    "kind": {"type": "string", "description": "As parts lists them, e.g. struct.cement.4"},
    "construct": {"type": "integer", "description": "Whose grid; without one a new construct begins at `at`"},
    "at": PLACE,
    "heading": PLACE,
    "cell": {"type": "array", "items": {"type": "integer"}, "minItems": 3, "maxItems": 3},
    "rot": {"type": "integer", "minimum": 0, "maximum": 23},
    "look_from": PLACE,
    "target": PLACE,
    "step": {"type": "integer", "description": "On the ground, every so many cells"},
    "material": {"type": "integer", "description": "Of blocks: 0 concrete, 1 brick, 2 dark stone, 3 steel"},
    "part": {"type": "string", "description": "construct:part, e.g. 1:4"},
}
TYING = {
    "to": {"type": "string", "description": "The part at the other end"},
    "side": {"type": "integer", "description": "0, or 1 for the high side of a transformer"},
    "to_side": {"type": "integer"},
}
WORLD_TOOLS: dict[str, dict] = {
    "tick": world_tool(
        "Pause the world with set_paused, then make this many ticks (60 a second) at once and wait for them.",
        ticks={"type": "integer", "default": 1, "maximum": 3600},
    ),
    "things": world_tool(
        "What is in the world, the nearest first: id, kind, place and state.",
        kind={"type": "string", "description": "Only these, e.g. loose, ship, turbine, lamp, pole, cable, spring"},
        near=PLACE, world=WORLD,
        player=PLAYER,
    ),
    "join": world_tool("Put a player on the ground at a place, or where the camera looks.", at=PLACE, world=WORLD, heading=PLACE),
    "leave": world_tool("Take a player out of the world.", ["player"], player=PLAYER),
    "steer": world_tool(
        "What a player holds down from now on, and where they look: until the next steer.",
        ["player"],
        player=PLAYER,
        keys={
            "type": "array",
            "items": {"enum": ["forward", "backward", "left", "right", "up", "down", "boost", "roll_left", "roll_right"]},
        },
        yaw={"type": "number", "description": "At a ship's helm: how far it turns to the left each tick, radians"},
        nod={"type": "number", "description": "The same, up"},
        target=PLACE,
        heading=PLACE,
        pitch={"type": "number"},
    ),
    "act": world_tool(
        "Have a player do something, and learn how it went: done, taken, too far...",
        ["player", "action"],
        player=PLAYER,
        action={"enum": ["lift", "put", "throw", "switch", "helm", "leave_helm", "land", "set", "build", "unbuild", "tie", "pipe", "row", "program", "press", "design"]},
        thing={"type": "string", "description": "What to lift or switch, or the ship whose helm to take, standing in it, or the gate or valve to set"},
        on={"type": "boolean"},
        **BUILDING, **TYING, open=OPEN, source=PROGRAM, widget={"type": "string"}, x={"type": "number"}, y={"type": "number"}, to_cell=BUILDING["cell"], **{"from": PLACE},
    ),
    "crate": world_tool(
        "Put a loose crate somewhere.",
        ["at"],
        at=PLACE, world=WORLD,
        size={"type": "number", "default": 0.6},
        density={"type": "number", "default": 250},
    ),
    "ship": world_tool(
        "Put a ship on its feet somewhere, open at its back. Who has its helm takes off with up, and flies with the keys "
        "and steer's yaw and nod; act land puts it down.",
        ["at"],
        at=PLACE, world=WORLD, heading=PLACE,
    ),
    "parts": world_tool("The kinds of parts that can be built."),
    "build": world_tool(
        "Put a part on the 0.25 m grid of a construct, or begin one at a place; says which part it is, as construct:part. "
        "What stands there already is in things of kind pieces.",
        ["kind"], world=WORLD, **{k: v for k, v in BUILDING.items() if k != "part"},
    ),
    "snap": world_tool(
        "Where a part would go that is pointed at from look_from to target: to an open port, against a part, or on the ground. "
        "build and act build take the same two instead of a cell.",
        ["kind", "look_from", "target"], world=WORLD, **{k: BUILDING[k] for k in ("kind", "rot", "material", "look_from", "target", "step")},
        port={"type": "integer", "description": "Which of its ports to join by"},
    ),
    "tool": world_tool(
        "Take up the build tool as the app does, or put it down (active false). In route mode two clicks lay a pipe, in cable mode two tie a cable; "
        "walls are dragged out in rows, and another port during a drag turns the plane.",
        [], active={"type": "boolean", "default": True}, mode={"enum": ["place", "route", "remove", "operate", "cable"]},
        **{k: BUILDING[k] for k in ("kind", "rot", "material", "step", "port") if k in BUILDING},
    ),
    "pointer": world_tool(
        "The pointer over the picture, 0 to 1 from the top left, with the build tool. Says what would be built, and whether it may.", ["x", "y"],
        x={"type": "number"}, y={"type": "number"}, action={"enum": ["hover", "down", "move", "up", "click"]}, moved={"type": "number"},
    ),
    "brush": world_tool(
        "Take the sculpt brush in hand, for `pointer`: mode carve, add, paint, water or spring; kind ball, box or stamp. `path` is the .glb "
        "to stamp with, `height_over` how far over the ground, `distance` puts it so far from the camera instead, `flow` is of springs, m3/s.",
        [],
        active={"type": "boolean"}, mode={"type": "string"}, kind={"type": "string"}, radius={"type": "number"}, material={"type": "integer"},
        yaw={"type": "number"}, pitch={"type": "number"}, roll={"type": "number"}, distance={"type": "number"}, height_over={"type": "number"},
        flow={"type": "number"}, path={"type": "string"},
    ),
    "arrange": world_tool(
        "Arrange things of a scene as the editor does, with undo. Without arguments it says what is chosen. action add (with kind cube, crate, "
        "sphere, plane, light, camera, lava, group or ship; on the group that is chosen), duplicate, delete, import (a .glb by path), or preview what a camera sees; target turns it to there; mode move, turn or scale picks the handles that `pointer` drags; density 0 fixes a box.",
        [],
        action={"type": "string"}, path={"type": "string"}, kind={"type": "string"}, mode={"type": "string"}, thing={"type": "string"}, at={"type": "array"},
        size={"type": "number"}, density={"type": "number"}, name={"type": "string"}, color={"type": "array"},
    ),
    "world": world_tool(
        "Add a planet or moon to the scene, take one away or change it (action add, delete or change; world: its number). seed 9 is a planet, "
        "10 a moon; size is half the side of its cube, m; depth 1 to 14. Other ground loses what was dug. `ping` says when it is open again; undo works.",
        [],
        action={"type": "string"}, world={"type": "integer"}, name={"type": "string"}, seed={"type": "integer"}, size={"type": "number"},
        depth={"type": "integer"}, gravity={"type": "number"}, sea={"type": "number"},
    ),
    "surround": world_tool("The picture round everything where there is no sky: an .hdr, or a folder of six; none without a path.", [], path={"type": "string"}),
    "new_scene": world_tool("Close what is open and begin with an empty floor.", []),
    "studio": world_tool("The light there is to see by over flat ground, on or off.", [], on={"type": "boolean"}),
    "brush_undo": world_tool("Take back the last stroke of the brush."),
    "remove": world_tool("Take a thing away for good.", ["thing"], thing={"type": "string"}),
    "undo": world_tool("Take back the last thing built or taken away with the tool.", []),
    "redo": world_tool("Do again what undo took back.", []),
    "mouse": world_tool(
        "The mouse of who walks here, while the app would hold the pointer: moves by dx, dy points, then presses button 0 or 1. Says what the "
        "middle is on (0 nothing, 1 something to use, 2 a touchscreen being worked, 3 carrying, 4 to pick up, 5 a helm) and where on a screen.",
        [], hold={"type": "boolean"}, dx={"type": "number"}, dy={"type": "number"}, button={"enum": [0, 1]},
    ),
    "press": world_tool(
        "Press a button of a touchscreen, by its id or at a point of its 512 x 384. It needs power.", [], part=BUILDING["part"], widget={"type": "string"}, x={"type": "number"}, y={"type": "number"},
    ),
    "design": world_tool(
        "Give a touchscreen a layout (an HMILayout as JSON in source, see get_screen), or without one what it shows by itself.",
        ["part"], part=BUILDING["part"], source={"type": "string"},
    ),
    "get_screen": world_tool("What a touchscreen shows: its layout as JSON, and what it reads.", ["part"], part=BUILDING["part"]),
    "pipe": world_tool(
        "Lay a pipe from one place to another, round what is built: from the open port that is there (its face, within 0.3 m) or from the open.",
        ["from", "target"], world=WORLD, target=PLACE, **{"from": PLACE},
    ),
    "row": world_tool(
        "Put up as many of a part side by side as reach from cell to to_cell, but where something is.", ["kind", "to_cell"], world=WORLD,
        to_cell=BUILDING["cell"], **{k: BUILDING[k] for k in ("kind", "construct", "at", "heading", "cell", "rot", "material")},
    ),
    "unbuild": world_tool("Take a part away, with its cables.", ["part"], part=BUILDING["part"]),
    "tie": world_tool("Tie a cable between two parts, or take it away with on false.", ["part", "to"],
                      part=BUILDING["part"], on={"type": "boolean", "default": True}, **TYING),
    "program": world_tool("Have a controller (logic.plc) run a program, or stop with on false. get_program says how it went.", ["part"],
                          part=BUILDING["part"], source=PROGRAM, on={"type": "boolean", "default": True},
                          name={"type": "string", "description": "What others know it by, in REMOTE('name.ch1')"}),
    "get_program": world_tool("A controller's program: state, source, what is wrong with it, what it printed.", ["part"], part=BUILDING["part"]),
    "set": world_tool("Open a gate or a valve so far.", ["thing", "open"], thing={"type": "string"}, open=OPEN),
    "dig": world_tool("Dig a ball out of the ground.", ["at", "radius"], at=PLACE, world=WORLD, radius={"type": "number"}),
    "fill": world_tool("Fill a ball with ground.", ["at", "radius"], at=PLACE, world=WORLD, radius={"type": "number"}),
    "pour": world_tool("Pour a ball of water.", ["at", "radius"], at=PLACE, world=WORLD, radius={"type": "number"}),
    "follow": world_tool("Keep the camera behind a player.", ["player"], player=PLAYER, distance={"type": "number"}),
    "save_world": world_tool("Save the running world into a folder.", ["path"], path={"type": "string"}),
    "load_world": world_tool("Go on with a world that save_world wrote.", ["path"], path={"type": "string"}),
    "connect": world_tool(
        "Play in the world of a LavaForgeServer, by the invitation file it wrote. get_scene then tells which player "
        "is this one, and how the connection does.",
        ["path"],
        path={"type": "string"},
        name={"type": "string"},
        content={
            "type": "array",
            "items": {"type": "string"},
            "description": "Folders with the files of that world, if they are not in Examples",
        },
    ),
    "close": world_tool("Leave the world, or the server."),
}


def handle_tool(name: str, arguments: dict[str, Any]) -> dict:
    try:
        if name == "ping":
            r = engine_call("ping")
        elif name == "get_scene":
            r = engine_call("get_scene")
        elif name in ("load_scene", "save_scene", "import_model"):
            r = engine_call(name, {"path": str(arguments["path"])})
        elif name == "set_environment":
            r = engine_call("set_environment", {"path": str(arguments.get("path", ""))})
        elif name == "add_node":
            p: dict[str, Any] = {
                "kind": _resolve_kind(arguments.get("kind", "cube")),
                "parent": int(arguments.get("parent", -1)),
            }
            if "name" in arguments:
                p["name"] = str(arguments["name"])
            r = engine_call("add_node", p)
        elif name == "delete_node":
            r = engine_call("delete_node", {"node": int(arguments["node"])})
        elif name == "rename_node":
            r = engine_call(
                "rename_node",
                {"node": int(arguments["node"]), "name": str(arguments["name"])},
            )
        elif name == "select":
            r = engine_call("select", {"node": int(arguments.get("node", -1))})
        elif name == "set_transform":
            p = {"node": int(arguments["node"])}
            for k in ("position", "rotation_deg", "rotation_quat", "scale"):
                if k in arguments:
                    p[k] = [float(v) for v in arguments[k]]
            r = engine_call("set_transform", p)
        elif name == "set_material":
            p = {"node": int(arguments["node"])}
            if "color" in arguments:
                p["color"] = [float(v) for v in arguments["color"]]
            for k in ("emissive", "metallic", "roughness"):
                if k in arguments:
                    p[k] = float(arguments[k])
            r = engine_call("set_material", p)
        elif name == "set_light":
            p = {"node": int(arguments["node"])}
            if "kind" in arguments:
                p["kind"] = str(arguments["kind"])
            if "color" in arguments:
                p["color"] = [float(v) for v in arguments["color"]]
            for k in ("intensity", "range", "radius", "inner_deg", "outer_deg"):
                if k in arguments:
                    p[k] = float(arguments[k])
            r = engine_call("set_light", p)
        elif name == "set_orbit_camera":
            p = {}
            if "target" in arguments:
                p["target"] = [float(v) for v in arguments["target"]]
            for k in ("yaw", "pitch", "roll", "distance"):
                if k in arguments:
                    p[k] = float(arguments[k])
            for k in ("look_from", "world"):
                if k in arguments:
                    p[k] = arguments[k]
            r = engine_call("set_orbit_camera", p)
        elif name == "set_shading_mode":
            p = {}
            if "studio" in arguments:
                p["studio"] = bool(arguments["studio"])
            if "debug" in arguments:
                p["debug"] = int(arguments["debug"])
            r = engine_call("set_shading_mode", p)
        elif name == "set_paused":
            r = engine_call("set_paused", {"paused": bool(arguments["paused"])})
        elif name in ("get_settings", "reset_scene", "undo", "redo", "frame_selected", "sculpt_status"):
            r = engine_call(name)
        elif name == "set_water_aging":
            r = engine_call(name, {"enabled": arguments["enabled"]})
        elif name in ("set_loose", "set_gravity"):
            r = engine_call(name, dict(arguments))
        elif name == "set_sky":
            r = engine_call(name, dict(arguments))
        elif name == "set_ray_tracing":
            r = engine_call("set_ray_tracing", {"enabled": bool(arguments["enabled"])}, timeout=120.0)
        elif name == "set_script":
            r = engine_call(
                "set_script",
                {
                    "node": int(arguments["node"]),
                    "name": str(arguments.get("name", "")),
                    "parameters": str(arguments.get("parameters", "")),
                },
            )
        elif name == "set_preview_camera":
            r = engine_call("set_preview_camera", {"node": int(arguments.get("node", -1))})
        elif name == "set_sculpt_brush":
            p = {}
            if "active" in arguments:
                p["active"] = bool(arguments["active"])
            for k in ("op", "shape", "material", "placement"):
                if k in arguments:
                    p[k] = int(arguments[k])
            for k in ("radius", "yaw", "pitch", "roll", "distance", "verticalOffset", "flow"):
                if k in arguments:
                    p[k] = float(arguments[k])
            r = engine_call("set_sculpt_brush", p)
        elif name == "remove_spring":
            r = engine_call("remove_spring", {"index": int(arguments["index"])})
        elif name == "load_sculpt_stamp":
            r = engine_call(
                "load_sculpt_stamp",
                {"path": str(arguments["path"]), "resolution": int(arguments.get("resolution", 128))},
            )
        elif name == "sculpt_at":
            r = engine_call("sculpt_at", {"x": float(arguments["x"]), "y": float(arguments["y"])})
        elif name == "list_part_catalog":
            p = {}
            if "query" in arguments:
                p["query"] = str(arguments["query"])
            r = engine_call("list_part_catalog", p)
        elif name in ("list_constructs", "list_cables", "power_status"):
            r = engine_call(name)
        elif name == "get_construct":
            p = {}
            if "construct" in arguments:
                p["construct"] = int(arguments["construct"])
            r = engine_call("get_construct", p)
        elif name == "place_part":
            p = {"partId": str(arguments["partId"])}
            for k in ("construct", "hostNodeId", "x", "y", "z", "rot"):
                if k in arguments:
                    p[k] = int(arguments[k])
            for k in ("yaw_deg", "pitch_deg"):
                if k in arguments:
                    p[k] = float(arguments[k])
            if "world" in arguments:
                p["world"] = [float(v) for v in arguments["world"]]
            if "sinkFooting" in arguments:
                p["sinkFooting"] = bool(arguments["sinkFooting"])
            if "material" in arguments:
                p["material"] = arguments["material"]
            r = engine_call("place_part", p)
        elif name == "remove_part":
            r = engine_call(
                "remove_part",
                {"construct": int(arguments["construct"]), "partInstanceId": int(arguments["partInstanceId"])},
            )
        elif name == "route_pipe":
            p = {
                "construct": int(arguments["construct"]),
                "startX": int(arguments["startX"]),
                "startY": int(arguments["startY"]),
                "startZ": int(arguments["startZ"]),
                "goalX": int(arguments["goalX"]),
                "goalY": int(arguments["goalY"]),
                "goalZ": int(arguments["goalZ"]),
            }
            if "startDir" in arguments:
                p["startDir"] = arguments["startDir"]
            if "goalDir" in arguments:
                p["goalDir"] = arguments["goalDir"]
            r = engine_call("route_pipe", p)
        elif name == "set_gate":
            r = engine_call(
                "set_gate",
                {
                    "construct": int(arguments["construct"]),
                    "partInstanceId": int(arguments["partInstanceId"]),
                    "open": float(arguments["open"]),
                },
            )
        elif name == "connect_cable":
            p = {
                "constructA": int(arguments["constructA"]),
                "partA": int(arguments["partA"]),
                "constructB": int(arguments["constructB"]),
                "partB": int(arguments["partB"]),
            }
            if "sideA" in arguments:
                p["sideA"] = int(arguments["sideA"])
            if "sideB" in arguments:
                p["sideB"] = int(arguments["sideB"])
            r = engine_call("connect_cable", p)
        elif name == "plc_status":
            r = engine_call(
                "plc_action",
                {
                    "action": "status",
                    "controllerId": str(arguments.get("controllerId", "laptop")),
                },
            )
        elif name == "plc_deploy":
            r = engine_call(
                "plc_action",
                {
                    "action": "deploy",
                    "controllerId": str(arguments.get("controllerId", "laptop")),
                    "source": str(arguments["source"]),
                },
            )
        elif name == "plc_stop":
            r = engine_call(
                "plc_action",
                {
                    "action": "stop",
                    "controllerId": str(arguments.get("controllerId", "laptop")),
                },
            )
        elif name == "screenshot":
            target = int(arguments.get("target", 0))
            r = engine_call("screenshot", {"target": target} if target else None)
            if r.get("ok") and r.get("png_base64"):
                b64 = r["png_base64"]
                meta = {k: v for k, v in r.items() if k not in ("ok", "png_base64")}
                out_path = arguments.get("output_path")
                if out_path:
                    with open(str(out_path), "wb") as f:
                        f.write(base64.b64decode(b64))
                    meta["output_path"] = str(out_path)
                return image_result(meta, b64)
        elif name in WORLD_TOOLS:
            # A world may take a while to open, and is paused while many ticks are made.
            r = engine_call(name, arguments, timeout=180.0)
        else:
            return tool_result(f"unknown tool: {name}", is_error=True)

        if not r.get("ok"):
            return tool_result(json.dumps(r), is_error=True)
        body = {k: v for k, v in r.items() if k != "ok"}
        return tool_result(json.dumps(body, indent=2))
    except Exception as ex:  # noqa: BLE001
        return tool_result(f"{type(ex).__name__}: {ex}", is_error=True)


TOOLS = [
    {
        "name": "ping",
        "description": "Health check: returns GPU device name, node count, and paused state.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "get_scene",
        "description": "Return the full authored scene graph (nodes, transforms, materials, lights, cameras, environment, orbit camera).",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "load_scene",
        "description": "Load a .json Forge scene file from disk.",
        "inputSchema": {
            "type": "object",
            "properties": {"path": {"type": "string"}},
            "required": ["path"],
        },
    },
    {
        "name": "save_scene",
        "description": "Save the current authored scene to a .json file.",
        "inputSchema": {
            "type": "object",
            "properties": {"path": {"type": "string"}},
            "required": ["path"],
        },
    },
    {
        "name": "import_model",
        "description": "Import a .glb / .gltf model into the scene as a subtree (meshes, PBR textures, lights, cameras).",
        "inputSchema": {
            "type": "object",
            "properties": {"path": {"type": "string"}},
            "required": ["path"],
        },
    },
    {
        "name": "set_environment",
        "description": "Set an equirectangular Radiance .hdr environment map (empty string clears it).",
        "inputSchema": {
            "type": "object",
            "properties": {"path": {"type": "string", "default": ""}},
        },
    },
    {
        "name": "add_node",
        "description": "Add a node to the scene. kind: group|cube|sphere|plane|volume|camera|light|crate|moon (or 0..6, 8, 9). A crate is loose and drops where the camera looks. A moon is a small world to land on, seen in the sky from the other planets: frame it, then walk.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "kind": {
                    "oneOf": [{"type": "string"}, {"type": "integer"}],
                    "default": "cube",
                },
                "parent": {"type": "integer", "default": -1},
                "name": {"type": "string"},
            },
        },
    },
    {
        "name": "delete_node",
        "description": "Delete a node and its descendants by node id.",
        "inputSchema": {
            "type": "object",
            "properties": {"node": {"type": "integer"}},
            "required": ["node"],
        },
    },
    {
        "name": "rename_node",
        "description": "Rename a node by id.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "node": {"type": "integer"},
                "name": {"type": "string"},
            },
            "required": ["node", "name"],
        },
    },
    {
        "name": "select",
        "description": "Select a node by id (-1 to clear selection).",
        "inputSchema": {
            "type": "object",
            "properties": {"node": {"type": "integer", "default": -1}},
        },
    },
    {
        "name": "set_transform",
        "description": "Update a node's local position, rotation_deg (XYZ degrees) or rotation_quat (xyzw), and/or scale.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "node": {"type": "integer"},
                "position": {"type": "array", "items": {"type": "number"}, "minItems": 3, "maxItems": 3},
                "rotation_deg": {"type": "array", "items": {"type": "number"}, "minItems": 3, "maxItems": 3},
                "rotation_quat": {"type": "array", "items": {"type": "number"}, "minItems": 4, "maxItems": 4},
                "scale": {"type": "array", "items": {"type": "number"}, "minItems": 3, "maxItems": 3},
            },
            "required": ["node"],
        },
    },
    {
        "name": "set_material",
        "description": "Update a node's material color [r,g,b,a], emissive, metallic, and/or roughness.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "node": {"type": "integer"},
                "color": {"type": "array", "items": {"type": "number"}, "minItems": 4, "maxItems": 4},
                "emissive": {"type": "number"},
                "metallic": {"type": "number"},
                "roughness": {"type": "number"},
            },
            "required": ["node"],
        },
    },
    {
        "name": "set_light",
        "description": "Update a light node's kind (point|directional|spot), color [r,g,b], intensity, range, radius, inner_deg, outer_deg.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "node": {"type": "integer"},
                "kind": {"type": "string", "enum": ["point", "directional", "spot"]},
                "color": {"type": "array", "items": {"type": "number"}, "minItems": 3, "maxItems": 3},
                "intensity": {"type": "number"},
                "range": {"type": "number"},
                "radius": {"type": "number"},
                "inner_deg": {"type": "number"},
                "outer_deg": {"type": "number"},
            },
            "required": ["node"],
        },
    },
    {
        "name": "set_orbit_camera",
        "description": (
            "Position the viewport orbit camera: target [x,y,z], yaw, pitch and roll in radians, "
            "distance. Positive pitch puts the camera above the target looking down; negative looks up "
            "from below (often from under the ground)."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "target": {"type": "array", "items": {"type": "number"}, "minItems": 3, "maxItems": 3},
                "yaw": {"type": "number"},
                "pitch": {"type": "number"},
                "roll": {"type": "number"},
                "distance": {"type": "number"},
                "look_from": {**PLACE, "description": "C++ engine only: look at target from this place"},
                "world": {**WORLD, "description": "C++ engine only: which of the worlds that is in"},
            },
        },
    },
    {
        "name": "set_shading_mode",
        "description": "Toggle studio lighting (bool) and/or debug view (0=lit, 1=normals, 2=wireframe).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "studio": {"type": "boolean"},
                "debug": {"type": "integer"},
            },
        },
    },
    {
        "name": "set_paused",
        "description": "Pause or resume simulation playback.",
        "inputSchema": {
            "type": "object",
            "properties": {"paused": {"type": "boolean"}},
            "required": ["paused"],
        },
    },
    {
        "name": "screenshot",
        "description": "Render and read back the clean 3D viewport PNG directly from Vulkan (target: 0=main viewport, 1=camera preview).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "target": {"type": "integer", "default": 0},
                "output_path": {"type": "string", "description": "Optional file path to also save the PNG"},
            },
        },
    },
    {
        "name": "get_settings",
        "description": (
            "Engine settings and state: device, ray_tracing, water_aging, paused, studio_light, debug_view, "
            "preview_camera, environment, play time, loaded script names and binding problems, each "
            "script's @Param fields (script_fields: name, kind, default, range, logarithmic, options), "
            "undo/redo labels."
        ),
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "set_gravity",
        "description": (
            "How hard a planet pulls at its surface, m/s2 (0.5 to 30, Earth's is 9.81): walkers, loose things, "
            "water, turbines, waves and its moons' orbits follow. Without a node, the scene's first planet; "
            "without gravity it only tells."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {"node": {"type": "integer"}, "gravity": {"type": "number"}},
        },
    },
    {
        "name": "set_loose",
        "description": (
            "Make a mesh node fall, be pushed about and float: density in kg/m3 (under 1000 floats), 0 fixes it "
            "where it lies. Lists every loose node, where its middle is and whether it is awake; "
            "with no arguments it only lists."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {"node": {"type": "integer"}, "density": {"type": "number"}},
        },
    },
    {
        "name": "set_sky",
        "description": (
            "Day and night over the scene's planet: sun, moons, planets and stars on fixed orbits. "
            "`enabled` false removes it. `hour` (0-24) goes to that hour by the sun where the camera is. "
            "Omitted values keep the current ones. Shown when studio light is off (adding a sky turns it off)."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "enabled": {"type": "boolean"},
                "day_minutes": {"type": "number"},
                "tilt_degrees": {"type": "number"},
                "speed": {"type": "number"},
                "hour": {"type": "number"},
            },
        },
    },
    {
        "name": "set_water_aging",
        "description": "Toggle aging of exposed water films for the current engine session.",
        "inputSchema": {
            "type": "object",
            "properties": {"enabled": {"type": "boolean"}},
            "required": ["enabled"],
        },
    },
    {
        "name": "set_ray_tracing",
        "description": (
            "Turn hardware ray tracing on or off (the editor's Engine > Ray Tracing). Rebuilds the "
            "renderer keeping the scene; the editor saves it as its setting. Returns the settings."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {"enabled": {"type": "boolean"}},
            "required": ["enabled"],
        },
    },
    {
        "name": "set_script",
        "description": (
            "Bind a node to a script from the project's library (name, parameters as "
            "'key = value; key = 1 2 3'), or unbind it with an empty name. One undo step; only that "
            "node's script restarts. Returns the library's script names and, if the script refused "
            "the parameters, the reason."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "node": {"type": "integer"},
                "name": {"type": "string"},
                "parameters": {"type": "string"},
            },
            "required": ["node"],
        },
    },
    {
        "name": "reset_scene",
        "description": "Put every node back where it was authored, play time to zero, scripts made anew.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "undo",
        "description": "Take back the last edit to the authored scene. Returns its label.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "redo",
        "description": "Do again the last edit undone. Returns its label.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "frame_selected",
        "description": "Move the orbit camera to frame the selected node.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "set_preview_camera",
        "description": "Render screenshot target 1 from a camera node (node id), or stop with -1.",
        "inputSchema": {
            "type": "object",
            "properties": {"node": {"type": "integer"}},
            "required": ["node"],
        },
    },
    {
        "name": "set_sculpt_brush",
        "description": (
            "Configure the CSG sculpt brush for the selected Voxel node; omitted values keep the current "
            "ones. op: 0 carve, 1 add, 2 paint, 3 pour water, 4 place a spring giving `flow` m³/s (also sets the "
            "selected spring's flow). shape: 0 sphere, 1 box, 2 stamp. material: 0 auto, "
            "1 rock, 2 dirt, 3 snow, 4 ice. placement: 0 surface, 1 free. Angles in degrees."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "active": {"type": "boolean"},
                "op": {"type": "integer"},
                "shape": {"type": "integer"},
                "radius": {"type": "number"},
                "material": {"type": "integer"},
                "yaw": {"type": "number"},
                "pitch": {"type": "number"},
                "roll": {"type": "number"},
                "placement": {"type": "integer"},
                "distance": {"type": "number"},
                "verticalOffset": {"type": "number"},
                "flow": {"type": "number"},
            },
        },
    },
    {
        "name": "remove_spring",
        "description": "Remove a spring of the selected Voxel node by its index in sculpt_status's `springs`.",
        "inputSchema": {
            "type": "object",
            "properties": {"index": {"type": "integer"}},
            "required": ["index"],
        },
    },
    {
        "name": "load_sculpt_stamp",
        "description": "Bake a glTF model into the stamp brush (shape 2). Returns at once; poll sculpt_status.",
        "inputSchema": {
            "type": "object",
            "properties": {"path": {"type": "string"}, "resolution": {"type": "integer", "default": 128}},
            "required": ["path"],
        },
    },
    {
        "name": "sculpt_status",
        "description": "The sculpt brush settings and the loaded stamp, if any.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "sculpt_at",
        "description": (
            "One click of the brush at a viewport point (x, y in 0..1 from the top left) on the selected "
            "Voxel node. Returns where it landed in the node's space."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {"x": {"type": "number"}, "y": {"type": "number"}},
            "required": ["x", "y"],
        },
    },
    {
        "name": "list_part_catalog",
        "description": (
            "List build-system parts with their IDs, hierarchy paths, descriptions, dimensions (m), "
            "ports, power terminals, and specs. Pass optional `query` to filter."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {"query": {"type": "string", "default": ""}},
        },
    },
    {
        "name": "list_constructs",
        "description": "List all build-system constructs in the scene with part, connection, and open-port counts.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "get_construct",
        "description": (
            "Inspect a construct's placed parts (instance IDs, partIds, cells, rotations, state), "
            "open ports (with neighbor cells and directions), and attached cables."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {"construct": {"type": "integer"}},
        },
    },
    {
        "name": "list_cables",
        "description": "List all power cables connecting parts in the scene.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "place_part",
        "description": (
            "Place a build-system part on a construct's 0.25 m grid. Specify either integer cell "
            "coordinates (x, y, z) or `world: [wx, wy, wz]` in meters (with optional `sinkFooting`, "
            "default true). Orient with `yaw_deg` / `pitch_deg` (90-deg steps) or raw `rot` (0..23). "
            "Returns construct ID, partInstanceId, resolved cell, rot, and openPorts."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "partId": {"type": "string"},
                "construct": {"type": "integer"},
                "hostNodeId": {"type": "integer"},
                "x": {"type": "integer"},
                "y": {"type": "integer"},
                "z": {"type": "integer"},
                "world": {"type": "array", "items": {"type": "number"}, "minItems": 3, "maxItems": 3},
                "sinkFooting": {"type": "boolean", "default": True},
                "yaw_deg": {"type": "number"},
                "pitch_deg": {"type": "number"},
                "rot": {"type": "integer"},
                "material": {"oneOf": [{"type": "string"}, {"type": "integer"}]},
            },
            "required": ["partId"],
        },
    },
    {
        "name": "remove_part",
        "description": "Remove a placed part from a construct and prune any cables attached to it.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "construct": {"type": "integer"},
                "partInstanceId": {"type": "integer"},
            },
            "required": ["construct", "partInstanceId"],
        },
    },
    {
        "name": "route_pipe",
        "description": (
            "Auto-route a pipe between two construct grid cells. `startDir` and optional `goalDir` "
            "accept '+x', '-x', '+y', '-y', '+z', '-z' (or 0..5)."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "construct": {"type": "integer"},
                "startX": {"type": "integer"},
                "startY": {"type": "integer"},
                "startZ": {"type": "integer"},
                "startDir": {"oneOf": [{"type": "string"}, {"type": "integer"}], "default": "+z"},
                "goalX": {"type": "integer"},
                "goalY": {"type": "integer"},
                "goalZ": {"type": "integer"},
                "goalDir": {"oneOf": [{"type": "string"}, {"type": "integer"}]},
            },
            "required": ["construct", "startX", "startY", "startZ", "goalX", "goalY", "goalZ"],
        },
    },
    {
        "name": "set_gate",
        "description": "Open or close a sluice gate part (`open` in 0.0..1.0).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "construct": {"type": "integer"},
                "partInstanceId": {"type": "integer"},
                "open": {"type": "number"},
            },
            "required": ["construct", "partInstanceId", "open"],
        },
    },
    {
        "name": "connect_cable",
        "description": (
            "Toggle a power cable between two parts' terminals. `sideA`/`sideB` default to 0 "
            "(use 1 for a transformer's high-voltage side)."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "constructA": {"type": "integer"},
                "partA": {"type": "integer"},
                "sideA": {"type": "integer", "default": 0},
                "constructB": {"type": "integer"},
                "partB": {"type": "integer"},
                "sideB": {"type": "integer", "default": 0},
            },
            "required": ["constructA", "partA", "constructB", "partB"],
        },
    },
    {
        "name": "power_status",
        "description": "Return current power grid generation/load (watts), turbine flow/head, and part power levels.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "plc_status",
        "description": "Return status, console output, diagnostics, and connected gates/turbines for in-game PLC controllers.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "controllerId": {"type": "string", "default": "laptop"},
            },
        },
    },
    {
        "name": "plc_deploy",
        "description": "Compile IEC 61131-3 Structured Text via stc -O2 and run it at 10 Hz on a PLC controller ('laptop' or '<constructId>:<partId>').",
        "inputSchema": {
            "type": "object",
            "properties": {
                "controllerId": {"type": "string", "default": "laptop"},
                "source": {"type": "string"},
            },
            "required": ["source"],
        },
    },
    {
        "name": "plc_stop",
        "description": "Stop a running in-game PLC controller.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "controllerId": {"type": "string", "default": "laptop"},
            },
        },
    },
    *({"name": name, **tool} for name, tool in WORLD_TOOLS.items()),
]


def send(msg: dict) -> None:
    line = json.dumps(msg, separators=(",", ":")) + "\n"
    sys.stdout.buffer.write(line.encode("utf-8"))
    sys.stdout.buffer.flush()


def read_message() -> dict | None:
    line = sys.stdin.buffer.readline()
    if not line:
        return None
    return json.loads(line.decode("utf-8"))


def main() -> None:
    while True:
        try:
            msg = read_message()
        except json.JSONDecodeError:
            continue
        if msg is None:
            break

        mid = msg.get("id")
        method = msg.get("method")
        params = msg.get("params") or {}

        if method == "initialize":
            send(
                {
                    "jsonrpc": "2.0",
                    "id": mid,
                    "result": {
                        "protocolVersion": "2024-11-05",
                        "capabilities": {"tools": {}},
                        "serverInfo": {"name": "lava-forge-mcp", "version": "0.1.0"},
                    },
                }
            )
        elif method == "notifications/initialized":
            pass
        elif method == "tools/list":
            send({"jsonrpc": "2.0", "id": mid, "result": {"tools": TOOLS}})
        elif method == "tools/call":
            name = params.get("name", "")
            args = params.get("arguments") or {}
            result = handle_tool(name, args)
            send({"jsonrpc": "2.0", "id": mid, "result": result})
        elif method == "ping":
            send({"jsonrpc": "2.0", "id": mid, "result": {}})
        else:
            if mid is not None:
                send(
                    {
                        "jsonrpc": "2.0",
                        "id": mid,
                        "error": {
                            "code": -32601,
                            "message": f"Method not found: {method}",
                        },
                    }
                )


if __name__ == "__main__":
    main()
