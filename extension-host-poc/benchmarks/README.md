# Shared extension host benchmark

Release builds ran on Linux x86-64 (Arch, kernel 7.3.5, glibc 2.44) on a
Ryzen 7 5800H. Both worker processes inherited CPUs 0–11. The Swift guest
used SDK 6.4.3 and linked as a stripped WASI Preview 1 reactor.
The C++ host used GCC 16.2.1 and Wasmtime 40.0.4. The Swift host used Swift
6.4.3 and WasmKit 0.5.0.

Each engine/configuration ran 30 fresh worker launches, 100 warm loads,
10,000 trivial calls, 30 calls per transform and callback count, 150 calls
for each of 1/2/4 concurrent clients, 30 trap recovery checks, and three
epoch interruptions. Both configurations retain epoch deadlines. The
fuel configuration adds each engine's own 200-million-fuel budget. Fuel
units from one engine cannot be compared directly to the other.

The supervisor times full framed IPC. The worker additionally measures
module construction, instantiation and request handling. WasmKit lazily
translates functions during instantiation and first invocation. Its
module column is parse and ABI validation. Wasmtime compiles the module
ahead of instantiation. A fresh worker in this experiment starts with an
empty in-process module cache. Persistent compiled caching is disabled.
The raw data preserves both wall and worker times. Concurrent callers share one serialized execution worker.

The 1 KiB and 64 KiB workloads send fixed-size JSON requests to parse and
uppercase ASCII text. Payload padding leaves room for the response's
counter inside the same 64 KiB ceiling. Callback workloads call across
the ABI 1, 100, and 1,000 times. The logger accepts at most 16 entries and
rejects subsequent calls without copying their bytes. The memory samples
are whole-process RSS and virtual size from Linux `/proc` after loading or
exercising each store group. They are snapshots and include runtime/code
memory, native allocations and shared objects.

The checked-in [compressed JSON](results-linux-x86-64.json.gz) records raw
samples, versions, options, policy, and artifact hashes. The first command
reproduces the run. The other two summarize the resulting files.

```sh
python3 benchmarks/run.py
python3 benchmarks/summarize.py .build/benchmarks.json
python3 benchmarks/summarize.py benchmarks/results-linux-x86-64.json.gz
```

## Results

Latency in milliseconds. The main comparison uses fuel and epoch checks.

| Measurement | WasmKit | Wasmtime |
| --- | ---: | ---: |
| Fresh worker, uncached Swift guest, through first response p50 / p95 | 104.624 / 117.013 | 4006.964 / 4465.102 |
| Module preparation (parse or JIT) p50 | 28.597 | 3995.411 |
| Warm instantiation p50 | 22.298 | 0.246 |
| Warm load through IPC p50 | 32.516 | 6.656 |
| Trivial invocation p50 / p95 / p99 | 0.253 / 0.328 / 0.384 | 0.097 / 0.152 / 0.181 |
| 64 KiB transform p50 / p95 / p99 | 9.721 / 10.676 / 13.906 | 2.394 / 2.717 / 2.728 |
| 1,000 callbacks p50 / p95 | 1.044 / 1.137 | 0.406 / 0.434 |
| Trap to next healthy reply p50 | 0.412 | 0.243 |
| Loop interruption p95 (epoch only) | 1009.095 | 1016.669 |

Process RSS in MiB with metering enabled.

| State | WasmKit | Wasmtime |
| --- | ---: | ---: |
| Baseline worker | 25.5 | 7.3 |
| Idle 1 | 75.0 | 798.0 |
| Idle 10 | 194.3 | 826.4 |
| Idle 50 | 730.7 | 888.7 |
| Active 1 | 82.6 | 799.2 |
| Active 10 | 227.4 | 836.9 |
| Active 50 | 849.6 | 935.5 |

The regular Swift guest is 12.2 MiB. The WasmKit worker is 15.3 MiB
and links the native Swift runtime. The Wasmtime worker is 0.34 MiB
and links a 22.0 MiB Wasmtime library. These are built artifacts before
packaging. The raw data also reports virtual reservations, which are
separate from resident memory.

WasmKit loads a cold Swift extension much faster and uses less RSS at
small store counts in this experiment. Wasmtime is faster at warm
instantiation, callback-heavy calls, and the text transforms. The high
RSS at 50 stores in both engines motivates an aggregate memory budget.

## Cold-start audit

I reran the measurement with five fresh processes per engine and fixture,
alternating the engines on the same CPU set. An explicit ping separates
worker startup from module load. All runs verified the first response,
the cold module cache miss, and a same-process warm cache hit.

| Fixture and metric, median ms | WasmKit | Wasmtime |
| --- | ---: | ---: |
| Swift guest, process start through first response with ping | 99.417 | 3,688.553 |
| Swift guest, process start through ping | 6.931 | 2.432 |
| Swift guest, module preparation | 26.860 | 3,677.601 |
| Swift guest, instantiation | 25.078 | 1.019 |
| Swift guest, time inside the worker on first invocation | 30.748 | 0.423 |
| 207-byte WAT control, process start through first response with ping | 8.738 | 4.569 |

The Swift guest has 54,655 defined functions. Wasmtime eagerly compiles the
module to native code with Cranelift. WasmKit translates the functions the
guest reaches to interpreter instructions as it runs. The gap in the Swift
row measures the cost of those choices on first use. The WAT control
reverses the order and isolates the cost of starting the hosts.
[Wasmtime module documentation](https://docs.wasmtime.dev/api/wasmtime/struct.Module.html)

A separate Wasmtime build enabled the built-in persistent cache through
`wasmtime_config_cache_config_load`. It used the same guest, fuel setting,
and CPU set. Filling an empty cache took 3,914 ms through first response
and used 34 MiB on disk. Five subsequent fresh workers with a populated
cache reached first response in **146.3 ms median**. Module preparation
accounted for 135.6 ms. This run omitted the extra ping and used an
isolated cache directory. The release benchmark above uses the default
POC build with persistent caching disabled.
[Wasmtime cache configuration](https://docs.wasmtime.dev/cli-cache.html)

## Verification

Both release workers passed 100 repetitions per trap and epoch case and a
1,000-cycle load/dispose soak. The tests included keeping a healthy store
alive across traps, the supervisor killing a blocked native callback, and
worker recovery after an intentional abort. WasmKit observed guest epoch
deadlines in 1.006–1.012 seconds. Wasmtime observed 1.016–1.038 seconds.
An additional ASan/UBSan and leak-check run passed for the C++ bridge.
