"""Run identical Wasm binaries and assertions against either native host."""

import argparse
import concurrent.futures
import json
import pathlib
import subprocess
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))
from protocol.supervisor import BUILD, HOSTS, POLICY, Supervisor, manifest


def expect(response, status="ok", **fields):
    assert response["status"] == status, response
    for key, value in fields.items():
        assert response.get(key) == value, response
    return response


def verify(engine, repetitions, deadlines, cycles, log):
    with Supervisor(engine, log=log) as host:
        expect(host.request("ping"))
        expect(host.load("a"), cache_hit=False)
        expect(host.load("b"), cache_hit=True)
        expect(host.invoke("a", text="hello 🟠", callbacks=1), value={"count": 1, "text": "hello 🟠"}, logs=["demo"])
        expect(host.invoke("a"), value={"count": 2, "text": ""})
        expect(host.invoke("b"), value={"count": 1, "text": ""})
        expect(host.invoke("a", "throw"), "guest_error", guest_status=1, logs=["deliberate"])
        expect(host.invoke("a"), value={"count": 3, "text": ""})
        expect(host.request("invoke", extension="a", request={"op": "document"}, document="secret"), "denied")
        expect(host.load("declared", permissions=["document.read"]))
        expect(host.request("invoke", extension="declared", request={"op": "document"}, document="secret"), "denied")
        expect(host.load("granted", permissions=["document.read"], grants=["document.read"]))
        expect(host.request("invoke", extension="granted", request={"op": "document"}, document="hello \u03b1"),
               value={"text": "hello \u03b1", "count": 1})
        expect(host.invoke("b", callbacks=1000), logs=["demo"] * POLICY["maxLogs"])
        expect(host.invoke("b", text="x" * POLICY["maxPayload"]), "resource_limit")
        expect(host.request("load", extension="bad-abi", manifest={**manifest("bad-abi"), "abi": 99}),
               "validation_error")

        rejected = {
            "malformed": "validation_error",
            "missing_import": "denied",
            "wasi_socket": "denied",
            "blocked_callback": "denied",
            "wrong_import": "validation_error",
            "wrong_export": "validation_error",
            "extra_export": "validation_error",
            "oversized": "resource_limit",
            "oversized_table": "resource_limit",
            "multiple_tables": "resource_limit",
            "multiple_memories": "validation_error",
        }
        for fixture, status in rejected.items():
            expect(host.load(fixture, fixture), status)
        for fixture in ("growth", "wasi_denied"):
            expect(host.load(fixture, fixture))
            expect(host.invoke(fixture), value={"ok": True})
            expect(host.unload(fixture))
        for fixture in ("forged_ptr", "overflow_length", "double_result", "bad_json", "deep_json", "non_utf8"):
            expect(host.load(fixture, fixture))
            for _ in range(repetitions):
                expect(host.invoke(fixture), "guest_error")
            expect(host.unload(fixture))

        trap_fixtures = ("unreachable", "oob", "recursive", "bad_alloc", "trap_after_result")
        b_count = 2
        for fixture in (*trap_fixtures, "Demo"):
            op = "fatal" if fixture == "Demo" else "echo"
            previous = host.request("list")["value"]
            b_generation = next(row["generation"] for row in previous if row["extension"] == "b")
            for _ in range(repetitions):
                expect(host.load(fixture, fixture))
                failed = expect(host.invoke(fixture, op), "trap")
                assert "value" not in failed, failed
                b_count += 1
                expect(host.invoke("b"), generation=b_generation, value={"count": b_count, "text": ""})
                expect(host.unload(fixture))
        expect(host.load("limit", "loop"))
        for i in range(3):
            response = host.invoke("limit")
            assert response["status"] in ("timeout", "resource_limit"), response
            assert response["host_generation"] == 1, response
            assert "cutoff" not in response["diagnostic"], response
        expect(host.invoke("limit"), "resource_limit", diagnostic="Extension restart cutoff")
        expect(host.load("restart"))
        expect(host.invoke("restart"), value={"count": 1, "text": ""})
        failed = expect(host.invoke("restart", "fatal"), "trap")
        recovered = expect(host.invoke("restart"), value={"count": 1, "text": ""})
        assert recovered["generation"] > failed["generation"], recovered

        for i in range(cycles):
            expect(host.load("soak", "healthy"))
            expect(host.invoke("soak"), value={"ok": True})
            expect(host.unload("soak"))
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            counts = list(pool.map(lambda _: expect(host.invoke("b"))["value"]["count"], range(100)))
        assert sorted(counts) == list(range(b_count + 1, b_count + 101)), counts
        expect(host.request("ping"), host_generation=1)
        assert host.process.poll() is None

    # Disable fuel only here so this checks epoch interruption itself. Each
    # deadline case is still subject to the supervisor's hard external timeout.
    loop_times = {"loop": [], "start_loop": []}
    with Supervisor(engine, metered=False, log=log) as host:
        expect(host.load("b", "healthy"))
        for _ in range(deadlines):
            expect(host.load("loop", "loop"))
            begin = time.monotonic()
            expect(host.invoke("loop"), "timeout", host_generation=1)
            loop_times["loop"].append(time.monotonic() - begin)
            expect(host.unload("loop"))
            begin = time.monotonic()
            expect(host.load("start_loop", "start_loop"), "timeout", host_generation=1)
            loop_times["start_loop"].append(time.monotonic() - begin)
            expect(host.invoke("b"), value={"ok": True}, host_generation=1)
        assert all(0.85 <= duration <= 1.25 for samples in loop_times.values() for duration in samples), loop_times

    with Supervisor(engine, test_controls=True, log=log) as host:
        expect(host.load("b"))
        expect(host.load("blocked_callback", "blocked_callback"))
        expect(host.invoke("b"), value={"count": 1, "text": ""})
        dead = expect(host.invoke("blocked_callback"), "worker_died", host_generation=1)
        assert "within" in dead["diagnostic"], dead
        expect(host.request("ping"), host_generation=2)
        expect(host.invoke("b"), value={"count": 1, "text": ""}, host_generation=2)
        expect(host.request("test_abort"), "worker_died", host_generation=2)
        expect(host.request("ping"), host_generation=3)
        expect(host.invoke("b"), value={"count": 1, "text": ""}, host_generation=3)

    # A worker must close an over-limit stream before reading or parsing a body.
    process = subprocess.run([HOSTS[engine], BUILD.parent / "abi/policy.json"],
                             input=(POLICY["maxFrame"] + 1).to_bytes(4, "big"),
                             capture_output=True, timeout=5)
    assert process.returncode != 0 and not process.stdout, process
    for invalid in (b"{broken}", '{"jsonrpc":"2.0","method":"ping","id":"1","params":{}}'.encode("utf-16le")):
        reply = subprocess.run([HOSTS[engine], BUILD.parent / "abi/policy.json"],
                               input=len(invalid).to_bytes(4, "big") + invalid,
                               capture_output=True, timeout=5, check=True).stdout
        assert len(reply) - 4 == int.from_bytes(reply[:4], "big"), reply
        expect(json.loads(reply[4:])["result"], "validation_error")
    print(f"{engine}: passed ({repetitions} repetitions per trap, {deadlines} per epoch case, {cycles} reloads, "
          f"epoch range {min(map(min, loop_times.values())):.3f}–{max(map(max, loop_times.values())):.3f}s)",
          flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("engines", nargs="*", choices=tuple(HOSTS))
    parser.add_argument("--repetitions", type=int, default=3)
    parser.add_argument("--deadline-repetitions", type=int)
    parser.add_argument("--cycles", type=int, default=30)
    args = parser.parse_args()
    deadlines = args.repetitions if args.deadline_repetitions is None else args.deadline_repetitions
    if min(args.repetitions, deadlines) < 1 or args.cycles < 0:
        parser.error("Repetition counts must be positive and cycles must be nonnegative")
    for engine in args.engines or ("wasmkit", "wasmtime"):
        with (BUILD / f"{engine}-tests.log").open("w") as log:
            verify(engine, args.repetitions, deadlines, args.cycles, log)


if __name__ == "__main__":
    main()
