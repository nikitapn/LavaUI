"""Length-framed client and process supervisor for the extension host POC."""

import itertools
import json
import os
import pathlib
import selectors
import struct
import subprocess
import threading
import time

ROOT = pathlib.Path(__file__).resolve().parents[1]
BUILD = ROOT / ".build"
FIXTURES = BUILD / "fixtures"
POLICY_PATH = ROOT / "abi/policy.json"
POLICY = json.loads(POLICY_PATH.read_text())
HOSTS = {
    "wasmkit": BUILD / "wasmkit/release/wasmkit-extension-host",
    "wasmtime": BUILD / "wasmtime/wasmtime-extension-host",
    "wasmtime-asan": BUILD / "wasmtime-asan/wasmtime-extension-host",
}


def manifest(extension, fixture="Demo", permissions=()):
    return dict(id=extension, abi=POLICY["abi"], entrypoint=str(FIXTURES / f"{fixture}.wasm"),
                permissions=list(permissions))



class Supervisor:
    def __init__(self, engine, *, metered=True, test_controls=False, log=None,
                 invoke_timeout=1.25, load_timeout=45):
        executable = HOSTS[engine] if isinstance(engine, str) else engine
        self.argv = [str(executable), str(POLICY_PATH)]
        if not metered:
            self.argv.append("--unmetered")
        if test_controls:
            self.argv.append("--test-controls")
            self.argv[0:0] = ["prlimit", "--core=0:0", "--"]
        self.invoke_timeout = invoke_timeout
        self.load_timeout = load_timeout
        self.process = None
        self.log = log
        self.lock = threading.Lock()
        self.next_id = itertools.count(1)
        self.configured = {}
        self.host_generation = 0

    def __enter__(self):
        return self

    def __exit__(self, *_):
        with self.lock:
            if self.process and self.process.poll() is None:
                try:
                    self._exchange("shutdown", {}, 1)
                    self.process.wait(timeout=1)
                except (OSError, ValueError, EOFError, TimeoutError, subprocess.TimeoutExpired):
                    pass
            self._stop()

    def _stop(self):
        if self.process is not None:
            if self.process.poll() is None:
                self.process.kill()
            self.process.wait()
            self.process.stdin.close()
            self.process.stdout.close()
            self.process = None

    def _start(self):
        self._stop()
        self.process = subprocess.Popen(self.argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        stderr=self.log)
        for stream in (self.process.stdin, self.process.stdout):
            os.set_blocking(stream.fileno(), False)
        self.host_generation += 1
        for params in self.configured.values():
            response = self._exchange("load", params, self.load_timeout)
            if response["status"] != "ok":
                raise ValueError(f"Cannot restore {params['extension']}: {response}")

    def _exchange(self, method, params, timeout):
        request_id = str(next(self.next_id))
        data = json.dumps(dict(jsonrpc="2.0", id=request_id, method=method, params=params),
                          ensure_ascii=False, separators=(",", ":")).encode()
        if not 0 < len(data) <= POLICY["maxFrame"]:
            return dict(status="resource_limit", diagnostic="IPC request exceeds frame limit")
        deadline = time.monotonic() + timeout

        def ready(stream, event):
            with selectors.DefaultSelector() as selector:
                selector.register(stream, event)
                if not selector.select(max(0, deadline - time.monotonic())):
                    raise TimeoutError(f"No response to {method} within {timeout}s")

        pending = memoryview(struct.pack(">I", len(data)) + data)
        while pending:
            ready(self.process.stdin, selectors.EVENT_WRITE)
            try:
                pending = pending[os.write(self.process.stdin.fileno(), pending):]
            except BlockingIOError:
                continue

        def read_exact(size):
            data = bytearray()
            while len(data) < size:
                ready(self.process.stdout, selectors.EVENT_READ)
                try:
                    chunk = os.read(self.process.stdout.fileno(), size - len(data))
                except BlockingIOError:
                    continue
                if not chunk:
                    raise EOFError(f"Host closed its stdout during {method}")
                data.extend(chunk)
            return data

        length = struct.unpack(">I", read_exact(4))[0]
        if not 0 < length <= POLICY["maxFrame"]:
            raise ValueError("Host returned an invalid frame length")
        response = json.loads(read_exact(length))
        if response["id"] != request_id or response["jsonrpc"] != "2.0":
            raise ValueError("Host replied with the wrong JSON-RPC ID or version")
        return response["result"]

    def request(self, method, **params):
        with self.lock:
            try:
                if self.process is None:
                    self._start()
                timeout = self.invoke_timeout if method == "invoke" else self.load_timeout
                response = self._exchange(method, params, timeout)
            except (OSError, ValueError, EOFError, TimeoutError, KeyError) as error:
                self._stop()
                return dict(status="worker_died", diagnostic=str(error), host_generation=self.host_generation)
            if response["status"] == "ok":
                if method == "load":
                    self.configured[params["extension"]] = params
                if method == "unload":
                    self.configured.pop(params["extension"], None)
            response["host_generation"] = self.host_generation
            return response

    def load(self, extension, fixture="Demo", *, permissions=(), grants=()):
        return self.request("load", extension=extension, manifest=manifest(extension, fixture, permissions),
                            grants=list(grants))

    def invoke(self, extension, op="echo", **kwargs):
        return self.request("invoke", extension=extension, request=dict(op=op, **kwargs))

    def unload(self, extension):
        return self.request("unload", extension=extension)
