# Forge water review — allocation churn, cache locality and lake accounting

This review covers the held-water changes staged on top of `8e83af51`,
and, in [Splash solver on a 10 km planet](#splash-solver-on-a-10-km-planet),
the waterfall work in `5564e67b` and `f4c8a749` and the terrain cache and
tile download follow-up after it. [Substeps of the 2.5D
solver](#substeps-of-the-25d-solver) covers the flood solver itself.
The measurements describe that revision. Both correctness findings are
fixed, and so are the low-effort optimizations. The **Status** column and
the notes under each heading record what was done; the rest stays a
proposal until a profile shows the cost. See
[water basins](forge-water.md#w1-implementation) and
[hybrid water](forge-water-v2.md) for the two solvers involved.

A flood can fill a pit from a lake. The flood owns that water, but the
portion between the lake bed and surface still contributes to the lake's
level. The solver calls that overlap **held water**. The engine estimates
**drift**, the largest change in any pool's level since the last solve,
to decide when to rebuild the water map.

**Start by fixing two accounting errors.** Then skip drift work when the
result cannot affect the engine. For active floods, keep the values needed
for drift together in a small per-pool table. That lets the engine check
levels without repeatedly reading entire basins or allocating a temporary map.

## Implementation order

| Priority | Change | Expected benefit | Effort | Status |
|---|---|---|---|---|
| P0 | Remove held credit per pool and pass the current measurement to the solve | Preserve water ownership and consistent levels | Medium | Done |
| P1 | Check cancellation and the cooldown earlier | Avoid unnecessary basin scans on quiet frames | Low | Done |
| P1 | Maintain a per-pool ledger | Eliminate repeated lookups and steady-state drift allocations | Medium | Deferred |
| P1 | Batch compatible withdrawals by pool | Reduce repeated scans along active shorelines | Medium | Deferred |
| P2 | Store reservoir overlaps separately from tiles | Reduce memory use and skip unrelated columns | Medium | Reduced to a bitmask |
| P2 | Gather or reduce held water on the GPU | Reduce readback bytes and CPU writes | Higher | Deferred |
| P3 | Reuse scratch storage and simplify buffer ownership | Reduce remaining allocation churn | Low to medium | Pool markers only |
| P0 | Sample splash terrain only where particles are | A waterfall's 1.5 s step down to 10 ms | Medium | Done |
| P1 | Heavier particles for heavy spouts | About 5× fewer particles in a big fall | Low | Done |
| P1 | Sample only the neighbour bricks particles can reach, and never evict bricks in use | About 4× fewer terrain samples in a heavy fall | Low | Done |
| P1 | Fetch the tiles landing water touches in one download | About 8 GPU round trips a tick down to 1 | Low | Done |
| P1 | Grow the 2.5D solver's buffers by an eighth, not a half | 601 to 451 MiB for a million columns | Low | Done |
| P1 | 2,048 splash grid bricks instead of 1,024 | Falls of 40 to 70 m stay on the grid; about 20 MiB more VRAM | Low | Done |
| P1 | [Fewer, longer steps for calm water](#substeps-of-the-25d-solver) | 11.8 to 3.3 ms for a deep tank draining onto a calm sheet | Medium | Done |
| P3 | Store extra water layers only where a column has them | Perhaps half the solver's VRAM (estimate) | High | Open |
| P3 | Merge the splash solver's submissions | Fewer GPU waits a tick; gain not measured | Medium | Proposed |
| P2 | Splash terrain normals from the sampled grid, or sampling on the GPU | Fewer density samples per new brick | Medium to higher | Proposed |

The deferred items speed up calls that cost microseconds once the early
checks are in, or a readback that runs about once a simulated second on
tiles with flood water under a lake. Revisit them if the Tracy zones
`Engine: trade with lakes` or `CMS hybrid held` show up in frame times.

## Correctness before optimization

### Disconnected pools exchange water across a dry ridge

In [`settleWater`](../Sources/CLavaForgeCMS/voxel/cms/water_basins.cpp),
the solver records each credit's column and volume. After `fillPartial`
assigns pool IDs, the removal pass uses only the IDs. It combines the
volumes of all credited pools and scales them by one factor. Two isolated
pools with different credit fractions then gain or lose water on every solve.

The following case reproduced the problem using the
[`section` fixture](../Sources/CLavaForgeCMS/tests/test_water_map.cpp).

1. Build `section({-1, 10, 2, 9, 2})` at sea level 0. The saddle is 9 m high.
2. Give each 2 m column 10,000 m³ and the saddle zero. Set the basin
   volume and `state.initial` to 20,000 m³.
3. Pass `HeldWater{{8 * 16 + 2, 1000}, {8 * 16 + 5, 5000}}` to each solve.
   Feed the returned state into the next solve without edits or trades.

| Solve | Left pool's own water (m³) | Right pool's own water (m³) | Global error (m³) |
|---|---:|---:|---:|
| Initial | 10,000 | 10,000 | 0 |
| First | 8,462 | 11,538 | ≈0 |
| Second | 7,278 | 12,722 | ≈0 |
| Fourth | 5,668 | 14,332 | ≈0 |

On the first solve the combined factor is 20,000 / 26,000. Applying it
to the left pool's 11,000 m³ leaves just 8,462 m³. The other pool gains
the difference despite both surfaces remaining below the saddle.

**Fix and test.** Group credits by the resulting pool after filling. Remove
each pool's own credit from its columns. Account for any excess through
the actual spill path and avoid charging a disconnected neighbour. Keep
the global balance assertion and add per-pool checks for 10,000 m³ each
and stable levels across repeated solves. Also cover a submerged saddle
where the pools really do join.

**Fixed.** `settleWater` now removes each pool's credit from that pool's
own columns. Only credit the solve carried over a saddle, which leaves the
credited pool with less than its credit, comes back from the rest of the
basin. `CmsWaterBasins.HeldWaterKeepsPoolsApartBelowADrySaddle` is the
case above: each pool keeps exactly 10,000 m³ over four solves, and over a
submerged saddle the joined pool keeps its water and a steady level. With
the old single factor put back, the test fails.

### The rebuild can use an older measurement than the drift check

[`stepFloods`](../Sources/LavaForgeEngine/Engine.swift) reads a
`Flood` value from the dictionary and updates its local arrays after a
successful poll. [`tradeWithLakes`](../Sources/LavaForgeEngine/Engine.swift)
can trigger a rebuild before that value is written back. The drift check
sees the new arrays, while [`requestWaterMap`](../Sources/LavaForgeEngine/Engine.swift)
reads the previous arrays from `floods[id]`. This finding follows from the
call order and still needs an engine-level regression test.

Pass the current measurement explicitly into the rebuild request or publish
it before scheduling the job. Capture the immutable arrays for the lifetime
of the asynchronous solve. Test a poll that changes the measurement and
crosses the 2 cm drift threshold in the same tick. Check both a nonempty
measurement and a transition to zero. The [C API](../Sources/CLavaForgeCMS/include/lava_forge_cms.h)
uses `-1` to retain the last measurement and `0` to clear it.

**Fixed.** `tradeWithLakes` passes the measurement it checked drift with
to `requestWaterMap`, whose job captures the arrays by value. Other
callers still read `floods[id]`, which is current when they run. The
engine has no harness to drive `stepFloods`, so the same-tick regression
test is still open; the change was checked by reading the call order.

## Measured cost of scanning a basin after cancellation

[`lf_cms_water_drift`](../Sources/CLavaForgeCMS/lava_forge_cms.cpp)
computed the wet area before testing whether the net change is smaller
than 1 cm³. Move the existing check to the top of the loop. **Done.**

```cpp
for (const auto& [key, change] : net) {
  if (std::abs(change) < 1e-6) continue;
  const auto& basin = water->state.basins[u32(key >> 32)];
  // Compute the area only for a pool with a measurable change.
}
```

A temporary C++ microbenchmark compared the staged function with a copy
that moved only this check. Each call used one pool and one held cell.
A withdrawal of 1 m³ was exactly offset by 1 m³ held. Both versions
returned zero drift.

| Basin | Staged time per call | Early check | Speedup |
|---|---:|---:|---:|
| 1,024 synthetic columns | 834 ns | 67 ns | 12× |
| 1,891 columns, largest basin in ForgeTerrain's `Synthetic.planet` | 1.48 µs | 67 ns | 22× |
| 65,536 synthetic columns | 50.3 µs | 67 ns | 750× |

For the largest case, three runs of 20,000 calls gave these averages.
The cache counters are totals per run. Allocation counts are per call.

| Metric | Staged | Early check |
|---|---:|---:|
| L1 data-cache load misses | 657,343,340 | 577,640 |
| Generic `cache-misses` event | 14,149,126 | 170,209 |
| Calls to `operator new` | 2 | 2 |
| Requested bytes | 368 | 368 |

The test used an AMD Ryzen 7 5800H, GCC 16.2.1 and the Meson CMS test
flags (`-O2`). It warmed the column index before timing, counted C++
allocations in the loop and sampled user-space events with `perf stat`
pinned to CPU 4. The temporary harness is outside the repository.

This isolates the cancellation case. A nonzero change still requires the
area scan. A larger allocation count or a larger pool can change the cost
substantially. Full editor frame times and GPU readback latency remain
unmeasured.

## Reduce work on the engine thread

### Check the cooldown before calculating drift

[`tradeWithLakes`](../Sources/LavaForgeEngine/Engine.swift) runs even
for sleeping floods. It checks the two-second cooldown after calculating
drift. Keep applying queued trades as soon as the water snapshot is safe
to mutate, then check whether a solve is eligible before calculating drift.

**Done** for the cooldown: trades are still applied every frame, and the
drift is only computed once a solve could be asked for. Caching the
result, below, is not done.

Track changes to trades, held measurements and accepted snapshots. Reuse
the last drift result while those inputs are unchanged. Retain a pending
check through the cooldown so a quiet flood can still trigger its rebuild
when the deadline passes. Preserve the volume-based fallback for surface
flow, which reports `-1` for drift.

### Maintain a compact per-pool ledger

Each drift call copies `traded`, merges `heldAtSolve`, looks up four
corners per held cell and scans the enclosing basin for each affected pool.
The existing [`cms::HashMap`](../Sources/CLavaForgeCMS/voxel/cms/types.hpp)
uses `ankerl::unordered_dense`. Reducing how often the engine probes and
copies it is the first optimization to try.

Assign compact pool indices for the lifetime of one accepted solve.
Keep a unique list of affected pools, including pools whose held water
has just disappeared. A possible layout and drift loop follow.

```cpp
struct PoolLedger {
  double wetArea;
  double traded;
  double heldAtSolve;
  double heldNow;
};

std::vector<PoolLedger> pools;
std::vector<u32> activePools;

float most = 0;
for (u32 id : activePools) {
  const auto& p = pools[id];
  const double change = p.traded + p.heldAtSolve - p.heldNow;
  if (std::abs(change) < 1e-6) continue;
  if (!(p.wetArea > 0)) return INFINITY;
  most = std::max(most, float(std::abs(change) / p.wetArea));
}
```

Compute the effective area during the solve and update it when a column
wets or dries. Include pools whose entire visible depth belongs to the
flood. Refresh held totals on a new measurement or a change in cell
ownership. The wettest corner can change after a trade. Rebuild indices
when the map changes because pool IDs are local to a solve.

The target is zero allocations for steady-state drift and one contiguous
pass over affected pools. Compare the result against the original area
scan for partial pools, dry pools, held-only pits and cells on pool edges.

### Batch compatible withdrawals

[`lf_cms_water_exchange`](../Sources/CLavaForgeCMS/lava_forge_cms.cpp)
scans the basin once to total the selected pool and again to scale its
columns. A hundred withdrawals from one pool in a 50,000-column basin can
visit 10 million columns.

Group compatible withdrawals by pool and apply one scale factor per group.
Keep deposits on their receiving columns. Preserve ordering when a deposit,
a depletion or a change of corner ownership affects the next withdrawal.
Compare with sequential execution for overdrafts, mixed trades and edits
that split a lake.

If scans still dominate, evaluate a lazy multiplier per pool. Materialize
column volumes before remapping, checkpointing or any consumer that reads
individual volumes. This adds bookkeeping to every such reader and needs
separate validation.

## Improve tile locality and reduce GPU readback

### Store overlap data only where needed

The [new tile fields](../Sources/CLavaForgeCMS/voxel/cms/layered_flow.hpp)
add four 256-element arrays. The mask costs 256 bytes and the key, level
and bed cost 1,024 bytes each. That is **3,328 bytes per tile**, or
31.7 MiB across 10,000 tiles, excluding the flag and padding. Dry tiles
pay the same cost.

**Done, more simply.** Each tile now keeps only a `std::bitset` of the
columns with solver water under a reservoir: 32 bytes. When measuring,
`heldByReservoirs` asks the reservoir function for those columns again.
It is the same function until the next `setReservoir3D`, which refreshes
the mask. The sparse layout below stays an option if the boundary pass or
the measurement shows up in profiles.

Measure the fraction of tiles and columns that overlap a reservoir.
For sparse coverage, keep records in tile and column order.

```cpp
struct LakeOverlap {
  u32 column;
  u32 key;
  float level;
  float bed;
};

struct LakeTile {
  u32 tileId;
  u32 firstOverlap;
  u32 overlapCount;
};

std::vector<LakeTile> lakeTiles;
std::vector<LakeOverlap> overlaps;
```

Iterate over these records during measurement. Update affected ranges
when terrain or reservoir boundaries change. For dense coverage, compare
with a fixed-size block allocated only for participating tiles.

Two smaller changes can be tested independently.

- Compute `under` inside the existing [boundary pass](../Sources/CLavaForgeCMS/voxel/cms/layered_flow.cpp)
  once the layer's final boundary status is known. Include the early
  `continue` for live lake layers.
- In [`heldByReservoirs`](../Sources/CLavaForgeCMS/voxel/cms/layered_flow.cpp),
  stop at the first invalid slot. Valid layers occupy a contiguous prefix,
  as the GPU download path already assumes. **Done**, in the boundary
  pass's mask loop too.

### Gather only the quantities used by the measurement

[`GpuLayeredFlow::download`](../Sources/CLavaForgeCMS/voxel/cms/gpu_layered_flow.cpp)
copies 16 KiB of layer state and 8 KiB of portal flux per selected tile.
That is **23.4 MiB per 1,000 tiles**, plus CPU writes into tile structures.
The overlap calculation needs only `waterQ` from the dynamic state.

First try gathering those quantities into a compact staging buffer.
A dedicated measurement must leave the tile marked GPU-resident if its
other CPU fields are still stale. For larger workloads, upload the overlap
list, compute the intersecting volume on the GPU and reduce by reservoir
key. Read back compact totals or partial sums. Check numerical agreement
with the CPU and retain exact accounting for exchanged water.

The [pit test](../Sources/CLavaForgeCMS/tests/test_layered_flow.cpp)
calls `syncToCpu()` before measuring. Add a measurement immediately after
`advance()`, before any helper that synchronizes tiles. Compare it with
the fully synchronized result and the expected 96 m³. Include a dry
transition to catch stale CPU state.

**Done.** The test now measures straight after `advance()`. It then
lowers the lake to 1 m. The pit drains back to it, and the measurement
must fall to 16 m³, though the tiles were last read back at 6 m. With the
measurement's own download removed, the GPU run fails.

## Splash solver on a 10 km planet

A pump pouring a lake into a cave on the editor's 10 km planet made the
hybrid water step take **1.5–1.7 s** against its 50 ms budget, with the
engine at about 1,200% CPU. Two scale problems hid behind it; the
[hybrid water](forge-water-v2.md) tests used planets of 300 m.

### Particles froze off the splash grid

The MLS-MPM grid addresses bricks with 10 bits an axis around
`Settings::gridOrigin`: ±512 bricks of 4 m, about ±2 km at dx 0.5. Nothing
moved the origin from the planet's centre, 10 km from any surface. Every
particle missed every brick, got zero velocity in G2P, and could not be
absorbed, since on a planet that needs its terrain SDF brick. The
engine log (`LAVA_FORGE_WATER_LOG=1`) showed 126,433 particles at speed 0,
reaching the 131,072 cap; after that each fall bypassed the solver and was
deposited 2 m under its lip, so nothing fell or was drawn.

**Fixed.** `HybridWater::centreSplashOn` moves the origin to where a
splash starts when it is more than half the reach away, and re-samples the
terrain for live splashes. G2P hands a particle that is still off the
grid back to the 2.5D water. `CmsHybridWater.SplashesFallOnABigPlanet`
fails with the move disabled.

### The terrain cache thrashed every tick

With particles moving, `perf` on the release engine put **98%** of the
step in `GpuMpmSplash::setDensity`: `BrickField::sample` through edit
pages, the brick tree and the procedural planet, with 15% in a kernel
spinlock from the sampling threads. `emitDropsToMpm` asked for a box
around every spout (the lip, 16 m below it, 6 m of padding, merged up to
48 m a side, about 3,000 bricks) from a cache of 1,024. Each request kept
the nearest 1,024 and evicted the rest, so each tick re-sampled terrain
that had not changed.

**Fixed.** The advance reads back its active brick list with its counters
(at most `maxBricks` × 16 bytes), and `ensureSdfWhereParticles` samples
only those bricks and the ring around them that are not cached. A
particle's own brick goes before its ring, and a cached brick still wanted
is never evicted. Spouts sample only a small box around themselves. The
cap is 4,096 bricks (32 MiB).

| Big-planet test, steady fall | Before | After |
|---|---:|---:|
| Terrain samples per tick | ~694,000 | ~30,000 |
| Terrain bricks cached | 1,024 (full) | ~1,250 |

`SplashesFallOnABigPlanet` checks the steady rate stays under 150,000.

### Heavy spouts made tens of thousands of particles

The cave's fall carried about 90 m³/s. At 0.016 m³ a particle that is
about 63,000 in flight. A spout now spawns at most two particles a tick,
each up to 8× the usual water. Mass and volume both come from a
particle's water, so the stream keeps its density. On the big-planet test
the particles in flight fell from about 36,500 to 7,400. In the editor
the water step went from 1.5 s to about 10 ms.

### Falls sank through pools

On planets the splash solver had no surface map, so a fall sank through a
pool to its floor before it was absorbed, and the splash surface meshed
the sunken particles as dark blocks inside the water. The map is now
built on planets: a 256 m window in the optical map's projection, filled
on the GPU. A particle a metre under a pool's surface is absorbed at once.
`CmsHybridWater.SplashesLandOnAPoolOnABigPlanet` counts particles a metre
or more under the surface after 100 ticks: about 4,200 before, about 100
after.

### The full ring still filled the cache

In a steady 90 m³/s fall into a pool, about 600 bricks held particles and
the ring of 26 around each made that 3,200. The cache sat full at 4,096.
Each spout's own request did not know which bricks were in use and evicted
some, so about 80 bricks were sampled again every tick, and on some ticks
up to 20 bricks with particles had no terrain: walls they could not feel.
A larger cache only hid part of it.

**Fixed.** G2P marks, per active brick, which of its 27 neighbours its
particles can touch in the coming tick (`markReach` in `mpm_splash.comp`):
the distance at their speed in any direction, and one cell to spare. The
masks come back with the brick list, and only those bricks are sampled.
Bricks in use are protected from every request, spouts' included. Evicting
the least recently used brick instead of the oldest made no difference.

### Landing water fetched tiles one at a time

Each absorbed particle is deposited into its column on the CPU, and the
first to touch a tile downloaded it: about 8 submissions with a wait each,
0.8 ms a tick. **Fixed.** `LayeredFlow::syncTilesUnder` fetches every tile
the tick's landings touch in one download.

| Steady 90 m³/s fall, RTX 3060 | Before | After |
|---|---:|---:|
| Water step | ~7.3 ms | ~4.2 ms |
| Terrain samples per tick | ~46,000 | ~10,000–12,000 |
| Most bricks with particles and no terrain | 20 | 0 |

The test terrain is a formula, much cheaper per sample than an edited
planet, so the editor's step times differ; they were not measured again.
`CmsHybridWater.HeavyFallKeepsItsTerrainCached` checks the sample count,
the missing terrain and the exact volume. It fails with the full ring
unprotected, and with no neighbours at all.

### Still open

- The splash step still submits and waits about four times a tick (map,
  advance, compaction, new terrain). Some could share a submission.

- A new brick costs 512 density samples, and six more for each node near
  the surface for its normal: close to 1,400 for a brick on a wall.
  Normals from the brick's own grid (sampling one node of border) would
  cost about 1,000. Sampling on the GPU, as the renderer's bricks are
  built, would take it off the CPU entirely.
- `BrickField::sample` contends on a lock across sampling threads. A
  per-thread page cache, or sampling in fewer and larger jobs, should
  scale better when a splash spreads over new ground.
- The splash map covers 256 m around a splash. Splashes further from it
  fall back to absorbing on rock.
- The streaks are drawn per particle each tick. Their count follows the
  particle count, which the heavier particles keep down.

## Substeps of the 2.5D solver

Allocation is not what costs time here. A tick makes about 190 small
allocations, but all the CPU work around them takes 0.4 to 0.6 ms. The rest
is submitting to the GPU and waiting for it (RTX 3060 Laptop, 1 m columns,
before local steps, no lakes in the scenes):

| Flood | Active tiles | Tick | GPU submit and wait | CPU |
|---|---:|---:|---:|---:|
| Flat sheet, 512 m | 1,378 | 7.6 ms | 6.9 ms | 0.6 ms |
| Flat dam break | 180 | 2.6 ms | 2.0 ms | 0.6 ms |
| Sheet on a planet | 392 | 2.6 ms | 2.1 ms | 0.4 ms |
| Spreading on a planet | 77 | 1.5 ms | 1.1 ms | 0.4 ms |

The fastest wave anywhere used to set the substeps of the whole flood, so
one deep pit made a calm sheet elsewhere pay too. With
`LayeredFlow::Settings::localSteps`, each tile runs every 1st, 2nd, 4th or
8th substep, with a step as many times longer:

- A tile's stride comes from last tick's fastest wave there and in its
  neighbours, with a quarter to spare. Tiles the CPU changed since run
  every substep.
- Active tiles are listed fastest first, so each substep dispatches a
  prefix of the list.
- A face between two tiles moves water only when both run, over the slower
  one's step. Both sides book the same whole quanta, so volume stays exact.

| Scene | Same steps everywhere | Local steps |
|---|---:|---:|
| 40 m deep tank draining onto a calm 512 m sheet | 11.8 ms | 3.3 ms |
| A million columns, half wet | 18.1 ms | 13.3 ms |
| 10 km river | 1.8 to 2.0 ms | 1.5 ms |
| 90 m³/s waterfall | 4.3 ms | 4.3 ms |

A flood that is calm or fast everywhere gains nothing. In the tank scene the
surface differs by 0.4 mm on average and 0.36 m at most from the run without
local steps; one tick more of that run changes it by 0.3 mm and 0.25 m.
`CmsLayeredFlow.LocalStepsKeepVolumeAndSurface` checks the volume every tick.

The engine turns local steps on. The solver's own default is off, so tests
that compare it with the CPU solver, which has no local steps, run the same
scheme. `LAVA_FORGE_WATER_LOCAL_STEPS=0` turns them off to compare. If calm
water beside fast water ever moves in visible jerks, lower `kStrides`.

A shader change that stops at the first empty layer or portal gained nothing
measurable and was dropped.

## Remaining allocation work

| Source | Suggested change |
|---|---|
| [Basin credits](../Sources/CLavaForgeCMS/voxel/cms/water_basins.cpp) | Skip credit storage when there is no eligible input. Replace nested vectors with a flat list grouped by basin, then by resulting pool. |
| [Pool markers](../Sources/CLavaForgeCMS/voxel/cms/water_basins.cpp) | Retain scratch capacity across basins. If clearing dominates, use generation counters with a reset on wraparound. **Done:** per-pool credit and totals reuse one pair of vectors across basins. |
| [Held input](../Sources/CLavaForgeCMS/lava_forge_cms.cpp) | Reserve `held_count` before copying. A pair of read-only spans can remove the copy if the caller retains both arrays throughout the call. |
| [Column lookup](../Sources/CLavaForgeCMS/lava_forge_cms.cpp) | Reserve the total column count before indexing. Compare lazy construction with building the index on the solve worker while ownership is available. |
| [Measurement scratch](../Sources/CLavaForgeCMS/voxel/cms/layered_flow.cpp) | Reuse tile IDs, download IDs, aggregation storage and output capacity within the owning worker. |
| [Queued trades](../Sources/LavaForgeEngine/Engine.swift) | Test `removeAll(keepingCapacity: true)`. Profile Swift copy-on-write because the dictionary also retains the original `Flood` value. |
| [Held snapshots](../Sources/LavaForgeEngine/Engine.swift) | If copying is significant, share an immutable reference-counted snapshot across Swift and C++. The borrowed C pointers expire at the next step. |

## Verification plan

The review run passed 40 focused tests with the following commands. After
the fixes, the water suites (`CmsLayeredFlow`, `CmsHybridWater`,
`CmsMpmSplash`, `CmsWater*`, `CmsFlood`, `CmsVolume*` and the pipe network)
pass 136 tests, with the waterfall work and local steps. The GPU benchmarks among them
miss their limits while an editor shares the GPU; run them with it closed.

```sh
ninja -C build Sources/CLavaForgeCMS/cms_tests
build/Sources/CLavaForgeCMS/cms_tests \
  --gtest_filter='CmsWater*:CmsLayeredFlow.*Pit*:*CmsWaterExchange*'
```

The disconnected-pool and resident GPU cases are added. The same-tick
snapshot case needs an engine harness. For each optimization, compare the same inputs before and after
in an optimized build. Record the work counts alongside timings.

| Workload | What to record |
|---|---|
| Sleeping flood and cancelling shoreline trades | Drift calls, allocations, columns visited, L1 load misses and rebuild count |
| Sustained withdrawals from one lake | Exchanges, unique pools, full basin scans and engine-thread time |
| Large dry region and dense lake coverage | Host bytes per tile, overlap density, boundary rebuild time and scratch capacity |
| Resident pit and many overlapping tiles | Readback bytes, GPU waits, CPU copy time and held volume per cell |
| Terrain edit during an asynchronous solve | Measurement used by drift and solve, per-pool volumes, accepted map and global error |
| A waterfall on the 10 km planet | Water step time, particles in flight, terrain samples per tick (`perf` on the release engine), `LAVA_FORGE_WATER_LOG=1` lines |

Use the existing Tracy zones `Engine: trade with lakes` and `CMS hybrid held`
to connect the isolated measurements to editor behaviour. Check frame
time percentiles as well as average cost because held measurements occur
about once per simulated second and immediately after lake changes.
