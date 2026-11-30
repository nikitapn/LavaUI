"""Summarize benchmark JSON from run.py. Values in latency tables are milliseconds."""

import argparse
import gzip
import json
import math
import pathlib
import statistics


def ms(samples, percentile=50):
    if percentile == 50:
        value = statistics.median(samples)
    else:
        value = sorted(samples)[math.ceil(len(samples) * percentile / 100) - 1]
    return f"{value / 1_000_000:.3f}"


def table(headers, values):
    print("| " + " | ".join(headers) + " |")
    print("| " + " | ".join("---" for _ in headers) + " |")
    for row in values:
        print("| " + " | ".join(row) + " |")
    print()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("file", type=pathlib.Path)
    args = parser.parse_args()
    read = gzip.open if args.file.suffix == ".gz" else open
    with read(args.file, "rt") as stream:
        result = json.load(stream)
    samples = result["samples"]
    print("### Startup and recovery (ms)\n")
    table(("Engine", "Cold p50", "Cold p95", "Module p50", "First instantiate p50",
           "First call p50", "Warm instantiate p50", "Trap to healthy p50", "Epoch p95"),
          ([name, ms([x["total_wall_ns"] for x in d["cold"]]),
            ms([x["total_wall_ns"] for x in d["cold"]], 95),
            ms([x["load"]["compile_ns"] for x in d["cold"]]),
            ms([x["load"]["instantiate_ns"] for x in d["cold"]]),
            ms([x["first"]["wall_ns"] for x in d["cold"]]),
            ms([x["instantiate_ns"] for x in d["warm"]]),
            ms([x["total_wall_ns"] for x in d["recovery"]]),
            ms([x["wall_ns"] for x in d["interrupt"]], 95)] for name, d in samples.items()))
    print("### Invocation and host callbacks (wall-clock ms)\n")
    table(("Engine", "Workload", "p50", "p95", "p99"),
          ([name, workload, *(ms([x["wall_ns"] for x in rows], p) for p in (50, 95, 99))]
           for name, data in samples.items() for workload, rows in data["invoke"].items()))
    print("### Concurrent callers (one execution worker)\n")
    table(("Engine", "Clients", "Calls/s", "p95 (ms)"),
          ([name, clients, f'{len(d["samples"]) * 1e9 / d["total_wall_ns"]:.0f}',
            ms([x["wall_ns"] for x in d["samples"]], 95)]
           for name, data in samples.items() for clients, d in data["concurrency"].items()))

    print("### Process memory (MiB)\n")
    def memory(d, key):
        return f"{d[key] / 1024:.1f}"

    table(("Engine", "State", "RSS", "Virtual"),
          ([name, state, memory(d, "VmRSS_KiB"), memory(d, "VmSize_KiB")]
           for name, data in samples.items()
           for state, d in (("baseline", data["memory"]["baseline"]),
                            *((f"{state} {n}", d) for state in ("idle", "active")
                              for n, d in data["memory"][state].items()))))


if __name__ == "__main__":
    main()
