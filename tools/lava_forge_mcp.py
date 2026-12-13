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
        elif name == "screenshot":
            target = int(arguments.get("target", 0))
            r = engine_call("screenshot", {"target": target})
            if r.get("ok") and r.get("png_base64"):
                b64 = r["png_base64"]
                meta = {k: v for k, v in r.items() if k not in ("ok", "png_base64")}
                out_path = arguments.get("output_path")
                if out_path:
                    with open(str(out_path), "wb") as f:
                        f.write(base64.b64decode(b64))
                    meta["output_path"] = str(out_path)
                return image_result(meta, b64)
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
        "description": "Add a node to the scene. kind: group|cube|sphere|plane|volume|camera|light (or 0..6).",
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
        "description": "Position the viewport orbit camera (target [x,y,z], yaw, pitch and roll in radians, distance).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "target": {"type": "array", "items": {"type": "number"}, "minItems": 3, "maxItems": 3},
                "yaw": {"type": "number"},
                "pitch": {"type": "number"},
                "roll": {"type": "number"},
                "distance": {"type": "number"},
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
