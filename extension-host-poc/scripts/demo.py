"""Run two independent Swift guests in one shared host."""

import argparse
import json
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))
from protocol.supervisor import Supervisor


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("engine", choices=("wasmkit", "wasmtime"))
    args = parser.parse_args()
    with Supervisor(args.engine) as host:
        for extension in ("a", "b"):
            loaded = host.load(extension)
            if loaded["status"] != "ok":
                raise SystemExit(json.dumps(loaded))
        print(f"{args.engine} PID {host.process.pid}, extensions a and b")
        for extension, operation in (("a", "upper"), ("b", "echo"), ("a", "fatal"), ("b", "echo"), ("a", "echo")):
            reply = host.invoke(extension, operation, text="Hello, Lava", callbacks=1)
            print(f"{extension} {operation}  {json.dumps(reply, ensure_ascii=False)}")
            if reply["status"] != ("trap" if operation == "fatal" else "ok"):
                return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
