"""Assemble the WAT control fixtures once for both engines."""

import pathlib
import subprocess

ROOT = pathlib.Path(__file__).resolve().parents[1]
EMIT = "i32.const 32 i32.const 11 call $emit"
LOOP = "(loop $forever br $forever)"
VARIANTS = {
    "healthy": {},
    "unreachable": {"RUN": "unreachable"},
    "oob": {"RUN": "i32.const -3 i32.load"},
    "recursive": {
        "HELPERS": "(func $recurse call $recurse)",
        "RUN": "call $recurse " + EMIT,
    },
    "loop": {"RUN": LOOP + " " + EMIT},
    "start_loop": {"HELPERS": f"(func $start {LOOP}) (start $start)"},
    "oversized": {"PAGES": "1025"},
    "growth": {
        "RUN": f"""
        i32.const 1023 memory.grow i32.const 1 i32.ne
        if unreachable end
        i32.const 1 memory.grow i32.const -1 i32.ne
        if unreachable end
        {EMIT}
        """
    },
    "multiple_memories": {"HELPERS": "(memory 0)"},
    "oversized_table": {"HELPERS": "(table 65537 funcref)"},
    "multiple_tables": {"HELPERS": "(table 1 funcref) (table 1 funcref)"},
    "missing_import": {"IMPORTS": '(import "env" "missing" (func))'},
    "wasi_socket": {"IMPORTS": '(import "wasi_snapshot_preview1" "sock_accept" (func))'},
    "wasi_denied": {
        "IMPORTS": '(import "wasi_snapshot_preview1" "poll_oneoff" (func $poll (param i32 i32 i32 i32) (result i32)))',
        "RUN": f"""
        i32.const 0 i32.const 0 i32.const 0 i32.const 0 call $poll
        i32.const 76 i32.ne if unreachable end
        {EMIT}
        """,
    },
    "wrong_import": {"IMPORTS": '(import "host_v1" "read_document" (func (param i64)))'},
    "wrong_export": {"PARAMS": "(param i64)"},
    "extra_export": {"HELPERS": '(func (export "extra"))'},
    "forged_ptr": {"RUN": "i32.const -1 i32.const 9 call $emit"},
    "overflow_length": {"RUN": "i32.const 32 i32.const -1 call $emit"},
    "bad_alloc": {"ALLOC": "i32.const -1"},
    "double_result": {"RUN": f"{EMIT} drop {EMIT}"},
    "bad_json": {"RUN": "i32.const 32 i32.const 1 call $emit"},
    "deep_json": {
        "HELPERS": '(data (i32.const 64) "' + "[" * 65 + "0" + "]" * 65 + '")',
        "RUN": "i32.const 64 i32.const 131 call $emit",
    },
    "non_utf8": {
        "HELPERS": r'(data (i32.const 64) "[\00\31\00]\00")',
        "RUN": "i32.const 64 i32.const 6 call $emit",
    },
    "trap_after_result": {"RUN": f"{EMIT} drop unreachable"},
    "blocked_callback": {
        "IMPORTS": '(import "host_test" "block" (func $block))',
        "RUN": f"call $block {EMIT}",
    },
}


def main():
    template = (ROOT / "guests/wat/fixture.wat.in").read_text()
    build = ROOT / ".build"
    output = build / "fixtures"
    output.mkdir(parents=True, exist_ok=True)
    compiler = build / "wasmkit/release/wasmkit-extension-host"
    for name, variant in VARIANTS.items():
        values = dict(IMPORTS="", PAGES="1", HELPERS="", ALLOC="i32.const 1024",
                      PARAMS="(param i32 i32)", RUN=EMIT)
        values.update(variant)
        wat = template
        for key, value in values.items():
            wat = wat.replace(f"@{key}@", value)
        source = output / f"{name}.wat"
        source.write_text(wat)
        subprocess.run([compiler, "--compile-wat", source, output / f"{name}.wasm"], check=True)
    (output / "malformed.wasm").write_bytes(b"not a WebAssembly module")


if __name__ == "__main__":
    main()
