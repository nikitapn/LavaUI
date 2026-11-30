"""Collect release-host latency and RSS measurements as reproducible JSON."""

import argparse
import concurrent.futures
import hashlib
import json
import os
import pathlib
import platform
import subprocess
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))
from protocol.supervisor import BUILD, FIXTURES, HOSTS, POLICY, Supervisor


def timed(operation):
    start = time.perf_counter_ns()
    result = operation()
    return result, time.perf_counter_ns() - start


def checked(response, expected="ok"):
    if response["status"] != expected:
        raise RuntimeError(f"Expected {expected}: {response}")
    return response


def sample(operation, expected="ok"):
    response, wall = timed(operation)
    checked(response, expected)
    return dict(wall_ns=wall, host_ns=response["elapsed_ns"])


def load_sample(host, name):
    response, wall = timed(lambda: host.load(name))
    checked(response)
    return dict(wall_ns=wall, host_ns=response["elapsed_ns"], compile_ns=response["compile_ns"],
                instantiate_ns=response["instantiate_ns"], cache_hit=response["cache_hit"])


def memory(pid):
    values = {}
    for line in pathlib.Path(f"/proc/{pid}/status").read_text().splitlines():
        name, _, value = line.partition(":")
        if name in ("VmRSS", "VmSize"):
            values[name + "_KiB"] = int(value.split()[0])
    return values


def workload(size):
    # Pad the request separately from the text so the reply's growing counter
    # still leaves room within the 64 KiB result limit.
    overhead = len(json.dumps({"op": "upper", "text": "", "padding": ""}, separators=(",", ":")))
    return dict(text="a" * (size - overhead), padding="")


def run_config(engine, metered, args, log):
    def supervisor():
        return Supervisor(engine, metered=metered, log=log)

    data = dict(cold=[], warm=[], invoke={}, concurrency={}, recovery=[], interrupt=[],
                memory={"baseline": {}, "idle": {}, "active": {}})
    for _ in range(args.cold):
        start = time.perf_counter_ns()
        with supervisor() as host:
            load = load_sample(host, "a")
            first = sample(lambda: host.invoke("a"))
            data["cold"].append(dict(total_wall_ns=time.perf_counter_ns() - start, load=load, first=first))

    with supervisor() as host:
        checked(host.request("ping"))
        data["memory"]["baseline"] = memory(host.process.pid)
        load_sample(host, "a")
        for _ in range(10):
            checked(host.invoke("a"))
        for _ in range(args.warm):
            data["warm"].append(load_sample(host, "warm"))
            checked(host.unload("warm"))
        workloads = [
            ("trivial", "echo", {}, args.calls),
            ("json_1KiB", "upper", workload(1024), args.workloads),
            ("json_64KiB", "upper", workload(65_536), args.workloads),
        ]
        workloads += [(f"callbacks_{n}", "echo", {"callbacks": n}, args.workloads) for n in (1, 100, 1000)]
        for name, op, kwargs, count in workloads:
            data["invoke"][name] = [sample(lambda: host.invoke("a", op, **kwargs)) for _ in range(count)]
        for workers in (1, 2, 4):
            ids = [f"worker{i}" for i in range(workers)]
            for extension in ids:
                checked(host.load(extension))
                checked(host.invoke(extension))
            start = time.perf_counter_ns()
            with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as pool:
                samples = list(pool.map(
                    lambda i: sample(lambda: host.invoke(ids[i % workers])),
                    range(args.workloads * 5),
                ))
            data["concurrency"][str(workers)] = dict(total_wall_ns=time.perf_counter_ns() - start, samples=samples)
            for extension in ids:
                checked(host.unload(extension))
        for _ in range(args.workloads):
            checked(host.load("recovery", "trap_after_result"))
            start = time.perf_counter_ns()
            trap = sample(lambda: host.invoke("recovery"), "trap")
            healthy = sample(lambda: host.invoke("a"))
            data["recovery"].append(dict(total_wall_ns=time.perf_counter_ns() - start, trap=trap, healthy=healthy))
            checked(host.unload("recovery"))

    with supervisor() as host:
        for count in (1, 10, 50):
            previous = len(host.configured)
            for i in range(previous, count):
                checked(host.load(f"instance{i}"))
            data["memory"]["idle"][str(count)] = memory(host.process.pid)
            for i in range(previous, count):
                checked(host.invoke(f"instance{i}", "upper", **workload(65_536)))
            data["memory"]["active"][str(count)] = memory(host.process.pid)

    with Supervisor(engine, metered=False, log=log) as host:
        for _ in range(args.interrupt):
            checked(host.load("loop", "loop"))
            data["interrupt"].append(sample(lambda: host.invoke("loop"), "timeout"))
            checked(host.unload("loop"))
    return data


def identity(args):
    cpu = next(line.partition(":")[2].strip() for line in pathlib.Path("/proc/cpuinfo").read_text().splitlines()
               if line.startswith("model name"))
    wasmtime = BUILD / "deps/wasmtime-v40.0.4-x86_64-linux-c-api/lib/libwasmtime.so"
    compiler = next(line.partition("=")[2] for line in (BUILD / "wasmtime/CMakeCache.txt").read_text().splitlines()
                    if line.startswith("CMAKE_CXX_COMPILER:"))
    return dict(machine=platform.platform(), cpu=cpu, affinity=sorted(os.sched_getaffinity(0)),
                swift=subprocess.check_output(["swift", "--version"], text=True).strip(),
                cpp=subprocess.check_output([compiler, "--version"], text=True).splitlines()[0],
                python=platform.python_version(),
                settings=dict(wasmkit="0.5.0, lazy translation, software bounds checks",
                              wasmtime="40.0.4, Cranelift defaults, 64 MiB memory reservation, one memory and one table per store",
                              host_build="release", guest_build="Swift 6.4.3 WASI p1 reactor, -O, strip-all",
                              execution_workers=1, fuel_mode="both configurations retain epoch deadlines"),
                policy=POLICY, sample_counts={k: v for k, v in vars(args).items() if isinstance(v, int)},
                artifacts={name: dict(bytes=path.stat().st_size,
                                      sha256=hashlib.sha256(path.read_bytes()).hexdigest())
                           for name, path in (("Demo.wasm", FIXTURES / "Demo.wasm"),
                                              ("trap_after_result.wasm", FIXTURES / "trap_after_result.wasm"),
                                              ("loop.wasm", FIXTURES / "loop.wasm"),
                                              ("wasmkit", HOSTS["wasmkit"]),
                                              ("wasmtime", HOSTS["wasmtime"]),
                                              ("libwasmtime.so", wasmtime))})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--engine", action="append", choices=("wasmkit", "wasmtime"))
    parser.add_argument("--output", type=pathlib.Path, default=BUILD / "benchmarks.json")
    parser.add_argument("--cold", type=int, default=30)
    parser.add_argument("--warm", type=int, default=100)
    parser.add_argument("--calls", type=int, default=10_000)
    parser.add_argument("--workloads", type=int, default=30)
    parser.add_argument("--interrupt", type=int, default=3)
    args = parser.parse_args()
    results = {"metadata": identity(args), "samples": {}}
    for engine in args.engine or ("wasmkit", "wasmtime"):
        for metered in (True, False):
            label = f"{engine}-{'fuel' if metered else 'epoch-only'}"
            print(label, flush=True)
            with (BUILD / f"{label}-benchmark.log").open("w") as log:
                results["samples"][label] = run_config(engine, metered, args, log)
            args.output.write_text(json.dumps(results, separators=(",", ":")) + "\n")


if __name__ == "__main__":
    main()
