"""Run three languages and the failure controls in one shared Wasmtime worker."""

import argparse
import pathlib
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[2]))
from protocol.supervisor import BUILD, POLICY, Supervisor, manifest

ARTIFACTS = BUILD / "component"


def expect(reply, status="ok", **fields):
    assert reply["status"] == status, reply
    for key, value in fields.items():
        assert reply.get(key) == value, reply
    return reply


def load(host, extension, fixture):
    config = manifest(extension)
    config["entrypoint"] = str(ARTIFACTS / f"{fixture}.wasm")
    return host.request("load", extension=extension, manifest=config)


def invoke(host, extension, text, revision=9301):
    return host.request("invoke", extension=extension, request={"revision": revision, "text": text})


def verify(executable, log):
    # Keep the epoch watchdog active and turn off fuel to exercise the actual deadline.
    with Supervisor(executable, metered=False, test_controls=True, log=log) as host:
        expect(host.request("ping"), host_generation=1)
        expect(load(host, "c", "trim-c"), cache_hit=False, host_generation=1)
        expect(load(host, "rust", "trim-rust"), cache_hit=False, host_generation=1)
        swift = expect(load(host, "swift", "trim-swift"), cache_hit=False, host_generation=1)
        expect(load(host, "c-second", "trim-c"), cache_hit=True, host_generation=1)
        expect(load(host, "faults", "faults"), host_generation=1)
        expect(load(host, "too-large", "oversized"), "resource_limit")
        expect(load(host, "denied", "denied"), "denied")
        expect(load(host, "core", "trim-c.core"), "validation_error")

        original = "é 🟠  \t"
        expected = {"revision": 9301, "edits": [{"start-byte": 7, "end-byte": 10, "replacement": ""}]}
        for extension in ("c", "rust", "swift", "c-second"):
            response = expect(invoke(host, extension, original), value=expected,
                              logs=["trim trailing whitespace"], host_generation=1)
            edit = response["value"]["edits"][0]
            text = original.encode()
            edited = text[:edit["start-byte"]] + edit["replacement"].encode() + text[edit["end-byte"]:]
            assert edited.decode() == "é 🟠"
            expect(invoke(host, extension, ""), "guest_error", guest_error="empty-document")
            expect(invoke(host, extension, "no edit"), value={"revision": 9301, "edits": []})
        expect(invoke(host, "c", "no edit", revision=-1), "validation_error")
        expect(invoke(host, "c", "x" * POLICY["maxPayload"]), "resource_limit")
        for _ in range(64):
            for extension in ("c", "rust", "swift"):
                expect(invoke(host, extension, original), value=expected)

        expect(invoke(host, "faults", "grow"), host_generation=1)
        expect(invoke(host, "faults", "stale"), "guest_error", diagnostic="Edit plan revision does not match snapshot")
        expect(invoke(host, "faults", "é  "), "guest_error", diagnostic="Invalid or overlapping UTF-8 edit range")
        trap = expect(invoke(host, "faults", "trap"), "trap", host_generation=1)
        recovered = expect(invoke(host, "faults", "new  "), host_generation=1)
        assert recovered["generation"] > trap["generation"], recovered
        start = time.monotonic()
        expect(invoke(host, "faults", "loop"), "timeout", host_generation=1)
        deadline = time.monotonic() - start
        assert 0.85 <= deadline <= 1.25, deadline
        expect(invoke(host, "swift", original), value=expected, generation=swift["generation"], host_generation=1)

        expect(host.request("test_abort"), "worker_died", host_generation=1)
        expect(invoke(host, "swift", original), value=expected, host_generation=2)
        expect(invoke(host, "rust", original), value=expected, host_generation=2)
        expect(invoke(host, "c", original), value=expected, host_generation=2)

    with Supervisor(executable, log=log) as host:
        expect(load(host, "faults", "faults"))
        expect(invoke(host, "faults", "loop"), "resource_limit", host_generation=1)
        expect(invoke(host, "faults", "ok"), host_generation=1)

    print(f"C, Rust, and Swift returned the same WIT edit plan: {expected}")
    print(f"Component checks passed (epoch interruption at {deadline:.3f} s)")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitized", action="store_true")
    args = parser.parse_args()
    host_dir = "wasmtime-asan" if args.sanitized else "wasmtime"
    with (ARTIFACTS / f"{host_dir}-tests.log").open("w") as log:
        verify(BUILD / host_dir / "wasmtime-component-host", log)


if __name__ == "__main__":
    main()
