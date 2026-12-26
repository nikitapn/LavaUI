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


PLACE = {"type": "array", "items": {"type": "number"}, "minItems": 3, "maxItems": 3}
WORLD = {"type": "integer", "description": "Which of the scene's worlds the place is in, by get_scene: the camera's unless said"}
PLAYER = {"type": "string", "description": "A player's id, from join or get_scene"}


def tool(description: str, required: list[str] | None = None, **properties: Any) -> dict:
    return {
        "description": description,
        "inputSchema": {"type": "object", "properties": properties, "required": required or []},
    }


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
NODE = {"type": "integer", "description": "As action list of arrange has them"}
TRIPLE = {"type": "array", "items": {"type": "number"}, "minItems": 3, "maxItems": 3}
# The engine's commands (forge/engine/agent.cpp), which take these arguments as
# they are.
TOOLS: dict[str, dict] = {
    "ping": tool("Whether the engine is there: its GPU, and whether a scene is still being opened."),
    "get_scene": tool("What is open: its path, worlds, water, players and what was left out of it. `things` and arrange's list say what is in it."),
    "load_scene": tool("Open a scene's .json. `ping` says when it is there.", ["path"], path={"type": "string"}),
    "save_scene": tool("Save what is open as a scene's .json.", ["path"], path={"type": "string"}),
    "reset_scene": tool("Open the scene again as it was last saved."),
    "set_orbit_camera": tool(
        "Put the camera round target: yaw, pitch and roll in radians, and the distance; or have it look at target from look_from. "
        "Pitch above 0 is from above.",
        target=PLACE, look_from=PLACE, world=WORLD, yaw={"type": "number"}, pitch={"type": "number"}, roll={"type": "number"},
        distance={"type": "number"}, pixels={"type": "number", "description": "How coarse the ground may be, in pixels"},
    ),
    "screenshot": tool(
        "A PNG of what is seen, once the ground has come.",
        preview={"type": "boolean", "description": "By the camera that arrange's preview has chosen"},
        patience={"type": "number", "description": "Seconds to wait for the ground, 20 unless said"},
        output_path={"type": "string", "description": "Where to save it as well"},
    ),
    "resize": tool("How large the picture is.", ["width", "height"], width={"type": "integer"}, height={"type": "integer"}),
    "get_settings": tool("The GPU, the sky and its hour, how long ticks and pictures take, and what the last picture was made of."),
    "inspect": tool(
        "Draw how ground and water are made (bricks, octree, tiles of water), and list the bodies of water.",
        world=WORLD, bricks={"type": "boolean"}, octree={"type": "boolean"}, water={"type": "boolean"},
    ),
    "set_paused": tool("Have the world stand still or go on.", ["paused"], paused={"type": "boolean"}),
    "set_sky": tool(
        "Day and night over the scene's planet. enabled false takes them away; hour (0 to 24) is by the sun where the camera is. "
        "What is left out stays as it is.",
        enabled={"type": "boolean"}, day_minutes={"type": "number"}, tilt_degrees={"type": "number"}, speed={"type": "number"}, hour={"type": "number"},
    ),
    "set_msaa": tool("Samples for each pixel, as Engine > Anti-Aliasing: 1 (off), 2, 4 or 8. Without `samples`, only says how many there are.", samples={"type": "integer"}),
    "set_ray_tracing": tool("Ray tracing on or off, as Engine > Ray Tracing.", ["enabled"], enabled={"type": "boolean"}),
    "radio": tool("The radio beacons, and how each is heard at a place, or at the camera: from which side of it that is, in degrees with 0 for north, and how well, 0 to 1.", near=PLACE, world={"type": "integer"}),
    "prospect": tool("Where oil is, the nearest first: the middle of each trap, m; how wide it is; how deep the oil, m, or 0 for none; how hard it presses, bar; and how much there is, m3. And the veins of ore: the middle of each, which way it goes and which way it is thin, how long, high and thick it is, and whether anybody found it. And the pits that somebody dug: their deepest places, what groundwater comes in, m3/s, how high that stands, m over the datum, and how much lower it is for what it gave. With a seed the rock is another one first, everywhere: only before anybody drills. Nobody who plays is to be told.", near={"type": "array", "items": {"type": "number"}}, seed={"type": "integer"}, world={"type": "integer"}),
    "set_water_aging": tool("Whether thin water that nothing feeds dries up. Without enabled it only says.", enabled={"type": "boolean"}),
    "load_scripts": tool("Load a project's built scripts.", ["path"], path={"type": "string"}),
    "set_script": tool(
        "Which script a thing has, or none with an empty name; without one it says. parameters are 'key = value; key = 1 2 3'.",
        node=NODE, thing={"type": "string"}, name={"type": "string"}, parameters={"type": "string"},
    ),
    "set_walking": tool("Walk there as the app does, or stop.", ["active"], active={"type": "boolean"}),
    "tick": tool(
        "Pause the world with set_paused, then make this many ticks (60 a second) at once and wait for them.",
        ticks={"type": "integer", "default": 1, "maximum": 3600},
    ),
    "things": tool(
        "What is in the world, the nearest first: id, kind, place and state.",
        kind={"type": "string", "description": "Only these, e.g. loose, ship, turbine, lamp, pole, cable, spring"},
        near=PLACE, world=WORLD,
        player=PLAYER,
    ),
    "join": tool("Put a player on the ground at a place, or where the camera looks.", at=PLACE, world=WORLD, heading=PLACE),
    "leave": tool("Take a player out of the world.", ["player"], player=PLAYER),
    "steer": tool(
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
    "act": tool(
        "Have a player do something, and learn how it went: done, taken, too far...",
        ["player", "action"],
        player=PLAYER,
        action={"enum": ["lift", "put", "throw", "switch", "helm", "leave_helm", "land", "set", "build", "unbuild", "tie", "pipe", "row", "program", "press", "design", "draw", "take_out"]},
        thing={"type": "string", "description": "What to lift or switch, or the ship whose helm to take, standing in it, or the gate or valve to set"},
        on={"type": "boolean"},
        **BUILDING, **TYING, open=OPEN, source=PROGRAM, widget={"type": "string"}, x={"type": "number"}, y={"type": "number"}, to_cell=BUILDING["cell"], **{"from": PLACE},
    ),
    "crate": tool(
        "Put a loose crate somewhere.",
        ["at"],
        at=PLACE, world=WORLD,
        size={"type": "number", "default": 0.6},
        density={"type": "number", "default": 250},
    ),
    "ship": tool(
        "Put a ship on its feet somewhere, open at its back. Who has its helm takes off with up, and flies with the keys "
        "and steer's yaw and nod; act land puts it down.",
        ["at"],
        at=PLACE, world=WORLD, heading=PLACE,
    ),
    "parts": tool("The kinds of parts that can be built."),
    "build": tool(
        "Put a part on the 0.25 m grid of a construct, or begin one at a place; says which part it is, as construct:part. "
        "What stands there already is in things of kind pieces.",
        ["kind"], world=WORLD, **{k: v for k, v in BUILDING.items() if k != "part"},
    ),
    "snap": tool(
        "Where a part would go that is pointed at from look_from to target: to an open port, against a part, or on the ground. "
        "build and act build take the same two instead of a cell.",
        ["kind", "look_from", "target"], world=WORLD, **{k: BUILDING[k] for k in ("kind", "rot", "material", "look_from", "target", "step")},
        port={"type": "integer", "description": "Which of its ports to join by"},
    ),
    "tool": tool(
        "Take up the build tool as the app does, or put it down (active false). In route mode two clicks lay a pipe, in cable mode two tie a cable; "
        "walls are dragged out in rows, and another port during a drag turns the plane.",
        [], active={"type": "boolean", "default": True}, mode={"enum": ["place", "route", "remove", "operate", "cable"]},
        **{k: BUILDING[k] for k in ("kind", "rot", "material", "step", "port") if k in BUILDING},
    ),
    "pointer": tool(
        "The pointer over the picture, 0 to 1 from the top left, with the build tool. Says what would be built, and whether it may.", ["x", "y"],
        x={"type": "number"}, y={"type": "number"}, action={"enum": ["hover", "down", "move", "up", "click"]}, moved={"type": "number"},
    ),
    "brush": tool(
        "Take the sculpt brush in hand, for `pointer`: mode carve, add, paint, water or spring; kind ball, box or stamp. `path` is the .glb "
        "to stamp with, `height_over` how far over the ground, `distance` puts it so far from the camera instead, `flow` is of springs, m3/s.",
        [],
        active={"type": "boolean"}, mode={"type": "string"}, kind={"type": "string"}, radius={"type": "number"}, material={"type": "integer"},
        yaw={"type": "number"}, pitch={"type": "number"}, roll={"type": "number"}, distance={"type": "number"}, height_over={"type": "number"},
        flow={"type": "number"}, path={"type": "string"},
    ),
    "arrange": tool(
        "Arrange things of a scene as the editor does, with undo. Without arguments it says what is chosen. action list names every node; add (with kind cube, crate, "
        "sphere, plane, light, camera, lava, group or ship; on the group that is chosen), duplicate, delete, import (a .glb by path), frame (look at it), or preview what a camera sees; target turns it to there; mode move, turn or scale picks the handles that `pointer` drags; density 0 fixes a box.",
        [],
        action={"type": "string"}, path={"type": "string"}, kind={"type": "string"}, mode={"type": "string"}, thing={"type": "string"}, node=NODE, at=PLACE,
        target=PLACE, rotation={**TRIPLE, "description": "Degrees about x, y and z"}, sides={**TRIPLE, "description": "m"},
        size={"type": "number"}, density={"type": "number", "description": "kg/m3"}, name={"type": "string"},
        color={"type": "array", "items": {"type": "number"}, "description": "Red, green, blue and how solid it is"},
        emissive={"type": "number"}, metallic={"type": "number"}, roughness={"type": "number"},
        bends={"type": "number", "description": "Glass: its index of refraction, 0 for none"},
        shines={"enum": ["directional", "point", "spot"]}, intensity={"type": "number"}, range={"type": "number"}, radius={"type": "number"},
        inner={"type": "number", "description": "Of a spot's cone, degrees"}, outer={"type": "number"},
    ),
    "world": tool(
        "Add a planet or moon to the scene, take one away or change it (action add, delete or change; world: its number). seed 9 is a planet, "
        "10 a moon; size is half the side of its cube, m; depth 1 to 14. Other ground loses what was dug. `ping` says when it is open again; undo works.",
        [],
        action={"type": "string"}, world={"type": "integer"}, name={"type": "string"}, seed={"type": "integer"}, size={"type": "number"},
        depth={"type": "integer"}, gravity={"type": "number"}, sea={"type": "number"},
    ),
    "surround": tool("The picture round everything where there is no sky: an .hdr, or a folder of six; none without a path.", [], path={"type": "string"}),
    "new_scene": tool("Close what is open and begin with an empty floor.", []),
    "studio": tool(
        "The light there is to see by over flat ground, on or off; debug 1 shows normals, 2 wires, 0 the picture again.",
        [], on={"type": "boolean"}, debug={"type": "integer"},
    ),
    "brush_undo": tool("Take back the last stroke of the brush."),
    "remove": tool("Take a thing away for good.", ["thing"], thing={"type": "string"}),
    "undo": tool("Take back the last thing built or taken away with the tool.", []),
    "redo": tool("Do again what undo took back.", []),
    "mouse": tool(
        "The mouse of who walks here, while the app would hold the pointer: moves by dx, dy points, then presses button 0 or 1. Says what the "
        "middle is on (0 nothing, 1 something to use, 2 a touchscreen being worked, 3 carrying, 4 to pick up, 5 a helm) and where on a screen.",
        [], hold={"type": "boolean"}, dx={"type": "number"}, dy={"type": "number"}, button={"enum": [0, 1]},
        on={"type": "boolean", "description": "Only down, or only up again. Without it, a click"},
        step={"type": "integer", "description": "Notches of the wheel"},
        source={"type": "string", "description": "Typed on the map one draws on"},
    ),
    "press": tool(
        "Press a button of a touchscreen, by its id or at a point of its 512 x 384. It needs power.", [], part=BUILDING["part"], widget={"type": "string"}, x={"type": "number"}, y={"type": "number"},
    ),
    "design": tool(
        "Give a touchscreen a layout (an HMILayout as JSON in source, see get_screen), or without one what it shows by itself.",
        ["part"], part=BUILDING["part"], source={"type": "string"},
    ),
    "hold": tool(
        "What whoever walks here has in their hands: the compass with its radio receiver, the map, or nothing. Step goes to the next beacon. "
        "Says which beacons are heard. With the map, mouse button 0 holds it up to be drawn on and 1 lowers it.", [],
        kind={"enum": ["receiver", "map", "none"]}, step={"type": "integer"},
    ),
    "draw": tool(
        "Draw on the map of a survey board (prop.map_board). A pin of a kind with a name, a line along a bearing from a pin or a place, a pencil line, "
        "or erase what has a number. Without a part it is the map in the hands of whoever walks here, asked with act and a player. Places are metres to the east (x) and north (y) of the middle of the sheet.", ["kind"], part=BUILDING["part"],
        kind={"enum": ["base", "vor", "core", "oil", "ore", "mark", "bearing", "line", "erase"]}, name={"type": "string", "maxLength": 24},
        x={"type": "number"}, y={"type": "number"}, mark={"type": "integer", "description": "The number of a pin to begin at, or of what is to go"},
        bearing={"type": "number", "description": "Degrees, 0 north, 90 east"}, material={"type": "integer", "description": "The pencil, 0 to 3"},
        points={"type": "array", "items": {"type": "array", "items": {"type": "integer"}}},
    ),
    "map": tool("What is drawn on a survey board, or without a part on the map in the hands of whoever walks here: pins, bearings and pencil lines, each with its number.", [], part=BUILDING["part"]),
    "get_screen": tool("What a touchscreen shows: its layout as JSON, and what it reads.", ["part"], part=BUILDING["part"]),
    "pipe": tool(
        "Lay a pipe from one place to another, round what is built: from the open port that is there (its face, within 0.3 m) or from the open.",
        ["from", "target"], world=WORLD, target=PLACE, **{"from": PLACE},
    ),
    "row": tool(
        "Put up as many of a part side by side as reach from cell to to_cell, but where something is.", ["kind", "to_cell"], world=WORLD,
        to_cell=BUILDING["cell"], **{k: BUILDING[k] for k in ("kind", "construct", "at", "heading", "cell", "rot", "material")},
    ),
    "unbuild": tool("Take a part away, with its cables.", ["part"], part=BUILDING["part"]),
    "tie": tool("Tie a cable between two parts, or take it away with on false.", ["part", "to"],
                      part=BUILDING["part"], on={"type": "boolean", "default": True}, **TYING),
    "program": tool("Have a controller (logic.plc) run a program, or stop with on false. get_program says how it went.", ["part"],
                          part=BUILDING["part"], source=PROGRAM, on={"type": "boolean", "default": True},
                          name={"type": "string", "description": "What others know it by, in REMOTE('name.ch1')"}),
    "get_program": tool("A controller's program: state, source, what is wrong with it, what it printed.", ["part"], part=BUILDING["part"]),
    "set": tool("Open a gate or a valve so far.", ["thing", "open"], thing={"type": "string"}, open=OPEN),
    "dig": tool("Dig a ball out of the ground.", ["at", "radius"], at=PLACE, world=WORLD, radius={"type": "number"}),
    "fill": tool("Fill a ball with ground.", ["at", "radius"], at=PLACE, world=WORLD, radius={"type": "number"}),
    "pour": tool("Pour a ball of water.", ["at", "radius"], at=PLACE, world=WORLD, radius={"type": "number"}),
    "follow": tool("Keep the camera behind a player.", ["player"], player=PLAYER, distance={"type": "number"}),
    "save_world": tool("Save the running world into a folder.", ["path"], path={"type": "string"}),
    "load_world": tool("Go on with a world that save_world wrote.", ["path"], path={"type": "string"}),
    "connect": tool(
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
    "close": tool("Leave the world, or the server."),
}


def handle_tool(name: str, arguments: dict[str, Any]) -> dict:
    if name not in TOOLS:
        return tool_result(f"unknown tool: {name}", is_error=True)
    try:
        output = arguments.pop("output_path", None) if name == "screenshot" else None
        # A world may take a while to open, and stands still while many ticks are made.
        reply = engine_call(name, arguments, timeout=180.0)
        if not reply.pop("ok", False):
            return tool_result(json.dumps(reply), is_error=True)
        picture = reply.pop("png_base64", None)
        if not picture:
            return tool_result(json.dumps(reply, indent=2))
        if output:
            with open(str(output), "wb") as file:
                file.write(base64.b64decode(picture))
            reply["output_path"] = str(output)
        return image_result(reply, picture)
    except Exception as ex:  # noqa: BLE001
        return tool_result(f"{type(ex).__name__}: {ex}", is_error=True)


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
                        "serverInfo": {"name": "lava-forge-mcp", "version": "0.2.0"},
                    },
                }
            )
        elif method == "notifications/initialized":
            pass
        elif method == "tools/list":
            send({"jsonrpc": "2.0", "id": mid, "result": {"tools": [{"name": name, **is_} for name, is_ in TOOLS.items()]}})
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
