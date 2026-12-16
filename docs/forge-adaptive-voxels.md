# Forge voxels: adaptive storage depth

Phases 1–6 are implemented. Section 9 covers precision and section 10 covers
the frame budget. [Phase 7](forge-voxel-paging.md) covers disk paging.
The [planet asset design](forge-planet-assets.md) describes the planned
split between baked terrain, procedural features and user edits.

## Try the planet

Open [ForgePlanet](../Examples/ForgePlanet/scene.json) in Forge, or add a
Voxel object and choose **Planet** in the **Seed** menu. Press **G** with
the planet selected to return to orbit. Hold the right mouse button to fly.
Move the mouse to look around, use **WASD** to move, **Z/X** to descend
or climb and **Q/E** to roll left or right. All six axes follow the camera.
Scroll or press **+/−** to change speed and hold **Shift** to boost.
Slow down near the surface.

Left-drag orbits around the target, including over either pole. Middle-drag
pans in the view plane. Both preserve the camera’s bank. Saving the scene
stores the full orientation. Existing scenes open with zero roll.

The preset uses metres. A half-extent of 16,384 m and maximum brick depth
13 give 65,536 cells per side and a finest spacing of 0.5 m. The mean
radius is 10,000 m. Changing the extent scales the whole body, including
its caves. As with other seeds, changing the generator configuration
replaces the field. Save sculpting before doing so.

Planet always uses view LOD in Forge. The inspector offers depths 10–14
and a pixel error of 16–64, defaulting to 32. Near the surface the editor
caps focal length divided by pixel error at 28 to limit the working set on
large viewports. Beyond one half-extent from the centre, the editor
gradually increases that ratio up to threefold to sharpen the silhouette
from orbit. These are editor choices. The CMS API uses the supplied view
directly.

`BrickCut` now stores a sparse tree and visits leaves in the original z/y/x
order. Each GPU job has 27 neighbour entries. Baked blocks can refer to
shared sparse descendants for fine crossings. Generated blocks read their
own level and one finer level for stitching. Edge keys use level, axis and
signed 64-bit coordinates. Vulkan meshing requires `shaderInt64`. Forge
enables it when available and falls back to CPU meshing otherwise.

Use `BrickField::generate` with a scene or a custom `Generator`. Set a view
or uniform level before the first rebuild. Without either, both meshers
request full detail. The C API takes the first view in `lf_cms_generate`
and accepts camera changes via `lf_cms_refresh_view`. In generated space,
`pixelError` sets the target projected cell width. The cache retains samples
across camera moves within a configurable byte budget. Edits invalidate
affected entries.

Forge uses generation when creating a volume with view LOD active and no
fixed level. Other new volumes use the existing eager bake. Changing the
view setting on an existing baked volume keeps its data. Generated snapshots
reopen with view LOD unless a fixed level was selected.

## Why

A baked `BrickField` stores one uniform finest lattice. `brickDepth` fixes it for the
whole volume: `8 << brickDepth` cells per side, every brick hangs at
`brickDepth`, and a coarse LOD level reads that finest data at a stride. The
octree only buys sparsity, because homogeneous air and rock cost a byte, and a
free LOD hierarchy.

That breaks down in two ways:

- **Local detail costs global memory.** Brick count follows the surface's area
  at the finest level, so each extra level costs about 4×. Seed 7 at extent 488
  measured 7.7k bricks, 155 MB and a 2.6 s bake at depth 5, and 29.9k bricks,
  320 MB and a 9.9 s bake at depth 6. A 1024-extent terrain at depth 5 has
  8-unit cells everywhere, which is too coarse to sculpt.
- **A planet cannot be stored at all.** Take a 10 km radius with 0.5 m cells.
  That is 40k cells per side, a cell depth of about 16 and a brick depth of 13.
  The surface is about 1.3·10⁹ m², about 8·10⁷ bricks, and at 6.7 KB a brick
  roughly 530 GB. A plain bake also walks all of it.

The goal is **memory and work that scale with what you edited plus what the
camera needs, not with surface area at the finest level**.

## Meshing cost and backend choice

Keep CMS through the storage migration. The generator, edit overlay and
residency budget would also be needed by dual contouring (DC). CMS contours
faces, links segments into loops and triangulates fans. A basic DC extractor
solves for one vertex per active cell and emits two triangles around each
interior sign-changing edge. Both can preserve sharp features. A single
vertex can join disconnected sheets in one cell. See the
[original DC paper](https://people.eecs.berkeley.edu/~jrs/meshpapers/JuLosassoSchaeferWarren.pdf)
and [Manifold Dual Contouring](https://www.cse.wustl.edu/~taoju/research/dualsimp_tvcg.pdf).

A one-off uniform-grid CPU experiment at 128³ cells used the same Hermite
samples and QEF solver. The prototype clamped one solution per cell, averaged
normals and expanded quads into triangle lists. It omitted adaptive stitching,
crease-aware shading, incremental invalidation and topology safeguards.
These numbers estimate the opportunity on this workload. They do not establish
the cost or visual quality of a production adaptive DC backend.

| Scene (extent) | CMS triangles | DC triangles | CMS ms | DC ms |
|---|---:|---:|---:|---:|
| Sphere (3) | 137,304 | 68,652 | 40.2 | 26.3 |
| Combo (3) | 338,920 | 167,780 | 103.2 | 65.9 |
| Terrain (256) | 146,581 | 51,638 | 55.1 | 35.4 |

Five-run medians after warmup on a Ryzen 7 5800H, 15 Taskflow workers,
`-O2`. Times include extraction, flat assembly, materials and chunk preparation.
They exclude field generation, GPU uploads and rendering. The prototype saved
35–36% of that CPU time. Terrain extraction alone took 33.95 vs 27.83 ms,
while chunk preparation took 21.0 vs 7.64 ms. At three 32-byte vertices and
three 32-bit indices per triangle, one terrain mesh took 15.1 vs 5.3 MiB
before cached copies or acceleration structures.

A separate CPU camera sweep through generated terrain (extent 256, depth 8,
480 px focal length, 12 px target) revisited positions along X from
(-180, 20, -150). Median refresh through chunk sync was 74 ms for one-unit
steps (15 actual updates) and 210 ms for eight-unit steps (30 updates).
A separate warm run of cut selection and generation alone took 5.9 ms at
eight-unit steps. No GPU uploads were included.

Prioritise reducing duplicated vertices while preserving normal and material
seams, adding hysteresis to cut selection and budgeting asynchronous remesh
work while the old geometry stays visible. Compare backends on the same
moving cut and strokes, including thin features, creases, topology, upload
bytes and frame latency, before committing to a switch.

## Original scaling limits

| Where | Assumption | Breaks at |
|---|---|---|
| `BrickField::bake` / `buildNode` | evaluates the whole tree down to `brickDepth` | every planet size |
| `FieldNode` / bricks | bricks only at `brickDepth`; coarse levels read fine data at a stride | adaptive depth |
| `BrickCut` | `level_`, `want_`, `reason_`: dense `grid³` over finest bricks | depth ≳ 8 (16 M entries), planet |
| `GpuBrickMesher` page table and `levels_` | dense `grid³` | same |
| Lattice indices | `int` cell indices, `cellsPerSide()` | ~2³¹ cells |
| `packKey` / `packEdge` | 18 bits per axis | cell depth 18 |
| Positions | `float` world-space corners, crossings and vertices | ~1 mm steps at 10 km, ~0.5 m at 6000 km |
| `lava_forge_cms.cpp` chunks | fixed 4×4×4 = 64 chunks over the domain | large or deep volumes |
| `field_io.cpp` | one tree plus every brick | generator-backed fields |
| Edit journal | copies whole 6.7 KB bricks | large strokes at fine depth |

## Model

### 1. The field is a generator plus a sparse edit overlay

A voxel object has a **generator** that supplies a deterministic signed
field and materials. [Planet](../Sources/CLavaForgeCMS/voxel/planet.hpp)
uses a sphere with six octaves of smooth Cartesian value noise and two
winding galleries subtracted from the crust. Cartesian sampling avoids
seams at the poles. Each term is scaled by a bound on its gradient so
uniform-region rejection and ray marching remain conservative. Unpainted
surfaces use radial slope, elevation and latitude for rock, dirt and snow.
The built-in preset needs no terrain file. The planned generator can also
sample an immutable `.planet` asset and apply a `.procedural` recipe before
the edit overlay. Both paths produce bricks on demand. Section 8 describes
the cache budget.

**Edited** bricks are authoritative. A stroke replaces the generator inside
its region from then on. They are what gets saved and journalled.

`generate()` attaches the generator. `bake()` retains the eager path for
existing workflows and reference tests.

### 2. Every node may own a brick at its own level

A brick at depth `d` holds `8³` cells at that node's stride. Each lattice
point has one stored value per level that holds a brick there.

- **Generated bricks** at any level read the generator directly: corner
  values, then crossings by root-finding the coarse edge, normals from the
  gradient.
- **Edited regions** store the brush's depth (section 5). Ancestor bricks over
  them are **derived** by exact subsampling, never authored:
  - a coarse corner is the fine corner at the same lattice point;
  - a coarse edge's crossing is the first fine crossing on its span, exactly
    what `crossingAtStride` computes today;
  - the "extra crossings / hidden detail" count is stored per coarse edge, so
    the cut can still see detail a level drops.

  Invalidation walks the affected subtrees and the shared boundary.
  Ancestors are derived on demand when the cut needs them. A point query
  can also read the overlay directly without allocating an ancestor.

This keeps the property the mesher relies on: **every level agrees with
every other level about the sign at a shared lattice point.** For generated
data, every level evaluates the same `f(p)`. For edited data, every level
subsamples the same fine corner. Corner quantisation is per brick
(`Brick::scale`), so magnitudes differ between levels but signs never do, and
topology only reads signs.

Crossing **positions** may differ between levels: a coarse generated edge is
root-found over its own span. That is harmless because of the next rule.

### 3. A shared edge or face is always read from one level

Today's stitching rules carry over unchanged in meaning:

- A face shared by two cut blocks is contoured at the finer side's stride
  (`faceStride`).
- An edge is read at the finest stride of the cells around it (`edgeStride`,
  since cd86f96).

What changes is *where* "read at stride `s`" goes: to the brick at the level
whose cell size is `s`, not to the finest data. Every consumer of one edge asks
for the same stride, so every consumer gets the same crossing, keyed the same
way. Keys become (level, axis, lattice index at that level). Generated and derived edges share this key. The baked path retains its
fine sub-edge keys.

### 4. Where the data runs out

A region's **stored depth** is where its data actually ends:

- the generator's configured maximum (say 0.25 m cells) for unedited space;
- the edit depth for edited space, unless finer edits exist inside it.

The cut may never place a block below the stored depth of the region it
covers. In edited space that is a hard limit. In generated space it is
practically unbounded, and the view decides.

A region stored coarser than its neighbour then meshes exactly like a LOD
transition, which the mesher already handles. The 2:1 balance across faces and
edges still applies, so a fine edit inside coarse ground forces a ring of
intermediate generated blocks around it. They are cheap and come from the
generator.

### 5. Edits

- By default the cell width is about one quarter of the brush radius.
  Boxes and stamps use the largest half-extent of the world-aligned bounds.
  C++ callers can override this with `Stroke::targetDepth`. The C API and
  editor use automatic depth. Both choices clamp to the field maximum.
- Visit the brush bounds plus one target cell. Materialise new leaves from
  the generator. Splitting an earlier edit preserves all child regions,
  interpolating the stored corners before applying CSG. Existing finer
  leaves receive the stroke at their own depth.
- An edited node is a storage leaf even if it has cached descendants.
  Finer neighbours can request interpolated boundary samples. The cut
  checks required face and edge neighbour splits before accepting a
  refinement, so 2:1 balance respects the storage limit.
- Undo records previous authored bricks and the identities of new leaves.
  Derived ancestors and transition samples are disposable. CPU and GPU
  remesh the affected bounds plus cut changes. Content versions let the
  GPU detect changes after edits and undo.
- Ray marching stops at storage boundaries so the generator's distance
  estimate cannot step over an addition in the next subtree.

### 6. The cut becomes sparse

`BrickCut` keeps its logic: view error, the shape test, 2:1 balance, and
`staleAround`. It changes representation from dense `grid³` arrays to **a set
of octree nodes** (the cut's leaves):

- Balance is the standard restricted-octree pass: refine a cut leaf while any
  face or edge neighbour is more than one level finer. Neighbours are found by
  walking the tree, not by array indexing.
- `staleAround(before)` becomes "cut leaves added or removed, plus their
  face and edge neighbours".
- **View error without fine data.** `geometricError` reads the finer data a
  node hides, which a generated region doesn't have until it is generated. For
  generated space, use the projected cell size (refine while a cell covers
  more than `k` px), optionally scaled by a roughness value the generator
  reports per brick (for example the maximum normal turn inside it).
  The current generated cut uses projected width throughout, including
  over edits. Baked fields retain geometric error.

Rough working set for a flat view: each LOD level covers a distance shell of
about `3π d²` surface in `(8h)²` blocks, about `3π F² / (64 k²)` blocks per
level. At focal 800 px and `k = 8`, that is about 1.5k blocks per level, about
20k for 13 levels. A uniform lattice can't come close to that.

### 7. Meshing and the GPU

Each block meshes 8³ cells at its own stride. Faces use the finer side's
stride. Edges use the finest stride around them. CPU workers look up
crossings directly in compact bricks. The Vulkan mesher builds a 27-entry
neighbour table per job and expands changed bricks into the existing dense
shader layout during upload.

For generated fields the device pool maps content versions to slots in the
current working set. A CPU eviction can move a brick without changing its
version. Reusing unchanged GPU slots avoids uploading the entire host cache.
Device buffers retain capacity across cuts. Generation still runs on the CPU.

### 8. Memory

Baked, generated and edited bricks, including undo copies, store one bit
per possible edge and one four-byte Hermite record per live crossing.
A prefix count per 64-bit word plus a popcount locates the record. Material
storage is allocated on the first non-default value. See section 11 for
the snapshot formats.

The default generated CPU brick budget is **64 MiB per volume**. Set it
in bytes with `BrickField::setCacheBudget` or `lf_cms_set_cache_budget`.
The setting survives generation and load. Use `cacheStats()` or
`lf_cms_cache_stats` to inspect residency, pins, authored bytes and eviction
count.

- A cut pins its bricks and the resident one-brick ring at each selected
  depth. Missing owners of shared boundary samples are generated. Other
  neighbours are retained only if already present.
- Once generation finishes, least-recently-used bricks are evicted until
  the cache fits. Requests in one cut share a timestamp. Empty child groups
  below the cut are recycled while preserving active nodes and edit paths.
- Resident bytes include the compact bricks and allocated edge, material
  and extra-crossing capacity. Pinned bytes are included in that total.
  A cut larger than the budget keeps all its pins. Zero evicts every unpinned
  cache entry. New samples can temporarily overlap old ones during a refresh.
- [Edited bricks](forge-voxel-paging.md#7b-bounded-edit-residency) have a
  separate 128 MiB budget. Both budgets exclude octree metadata, allocator
  overhead, undo history, meshes and GPU buffers.

**Flight check.** `CmsBrickCache.ScriptedTerrainFlightStaysWithinBudget`
uses depth-eight terrain at extent 256, focal length 480 px and a 12 px
target. The eye moves from (-180, 20, -150) through eleven 32-unit steps
along X and returns to the start. With a 12 MiB budget, the largest pinned
set was 10.73 MiB. Every completed cut fit and 39,942 bricks were evicted.
The octree reached 45,329 node slots, about 2.42 MiB of node data.

With the default budget the same flight retained 44,895 bricks in 39.48 MiB,
averaging 922 bytes per brick. The old dense layout alone would require
285.66 MiB for those bricks, excluding the separate material arrays. That
is a 7.2× reduction in brick storage.

On the shorter eight-unit camera sweep described above, a before/after
CPU run with the default budget produced identical triangle, remesh and
dirty-chunk counts. Median warm cut time increased from 4.9 to 8.1 ms and
refresh through chunk sync from 197.7 to 211.7 ms. These are 30 revisits
per build on the same machine. Pinning and cache maintenance add work even
when no bricks are evicted.

### 9. Precision and rendering

Each nonempty mesh block joins the highest ancestor with at most 64
nonempty blocks below it. The resulting octree nodes form a disjoint set
of render chunks. Sparse branches can have fewer than 16 blocks. The
number of chunks follows the cut. A chunk ID is a node slot, which the
tree can recycle after eviction.

The per-brick cache holds volume-local vertices, including material weights.
A chunk keeps its buffers across a refresh if its origin, vertex count and
order-independent triangle hash match. The origin is the point in the
chunk box closest to zero. Subtracting it before upload gives chunk-local
float positions. Forge applies the translation in the instance transform
and restores the offset for procedural shading, so the triplanar pattern
continues across chunks. The flat mesh API still returns volume coordinates.

The planet evaluates radius, noise and cave distances in double precision.
Normal probes span multiple float steps at kilometre distances. Above
1,024 units of half-extent both meshers intersect tangents in face-local
coordinates. They recover the integer components of the stored octahedral
normals for the crease test. A slope comparison in fixed point keeps CPU
and Vulkan rounding from choosing different sides of the 10° threshold.

The editor keeps its orbit target and eye in double precision. In a scene
with a planet, it subtracts the eye from the node translation and adds the
rotated and scaled chunk offset in double before rounding the result for
Vulkan. The view matrix then contains only rotation. Other geometry, lights,
overlays and the preview camera use that same origin. Procedural materials
retain their volume coordinates and fade out bands finer than a pixel.
The viewport far plane extends to 262,144 m.

The target is a 10 km radius. Field inputs, crossing positions and the
stored scene transforms still use floats. A float step near 10,000 m is
about 1 mm. Camera-relative drawing cannot recover features already lost
at much larger coordinates. Flight is unconstrained. The camera can fly
through the surface and does not automatically align to the local horizon.

### 10. Work off the main thread

The C API defaults to synchronous operation. Forge opts in with
`lf_cms_set_async`. One job per volume owns the field, mesher and brick
cache until completion. It handles initial baking or generation, view
changes, remeshing and chunk assembly. Parallel stages use the shared
Taskflow pool. A GPU job uses its own command pool and fence. It holds
the renderer's queue mutex only while submitting.

`lf_cms_poll` publishes a complete set of immutable chunk buffers on the
engine thread. The previous publication remains readable while the job runs.
`lf_cms_chunk_ids` enumerates live IDs. `lf_cms_dirty_chunks` accumulates
changes until acknowledged, including removals with zero vertices.
A busy volume skips camera requests. After publication the engine draws
again with the current eye, so stopping mid-job still selects the final view.
The engine can request the next cut immediately, even if the current cut
takes several ticks to upload. It captures stats before submitting that
request because reading the field later could wait for the next worker.
It acknowledges the staged IDs before polling again. This lets one worker
run ahead by one cut while all upload batches read the same snapshot.

Each tick, including while paused, the engine stages up to 4 MiB of vertex
and index data across volumes, finishing the last whole chunk. At most
three upload batches can be in flight. The graphics queue orders copies
and BLAS builds before draws. Fences protect staging buffers, scratch
memory, command buffers and retired meshes. Forge switches all handles
for a cut together after the last successful submission. A failed upload
or intervening edit discards staged handles and preserves the old display.

Snapshot I/O, sculpting, raycasts, configuration changes and teardown can
still wait for an outstanding job. The brick cache budget excludes meshes,
including the overlap of displayed and staged cuts.

**Refinement cost.** The CPU mesher looks up the 18 face and edge
neighbours once per block. The 2:1 restriction guarantees that a split
neighbour has half the stride everywhere along the shared boundary.
Native blocks reuse a 9³ array of corner signs, including the shared
positive shell. Generated edges use the packed crossing bit to avoid
walking the tree again for both endpoints. Coarse baked cells still need
the conservative surface test. CPU and GPU meshers compute statistics
from cached bricks and assemble the flat vertex and index arrays only
when a reader requests them. The assembly counter covers the work done
during refresh, excluding that optional read.

**Flight measurements.** A headless C++ harness (`-O2`, Tracy, monotonic
timer) ran the CPU mesher and Forge Vulkan renderer with raster shadows,
three output buffers and no compositor. It used depth-eight terrain at
extent 256 and a 12 px target. After warming up, the camera moved from
(-180, 20, -150) along X for 90 one-unit steps and back, paced at 60 Hz.
The 960 × 540 view used 480 px focal length and started with 429,053
triangles in 60 chunks. The smaller view used 240 px and started with
149,868 triangles in 26 chunks.

| GPU and viewport | Frozen cut ms | New cuts / batches | Upload MiB | Tick p99 ms | Ticks over 16.67 ms |
|---|---:|---:|---:|---:|---:|
| RTX 3060 Laptop, 960 × 540 | 4.45 | 4 / 37 | 159.3 | 6.27 | 0 / 180 |
| Radeon Renoir, 960 × 540 | 35.68 | 8 / 87 | 369.1 | 107.56 | 176 / 180 |
| Radeon Renoir, 480 × 270 | 11.00 | 9 / 38 | 145.8 | 30.35 | 65 / 180 |

The frozen cut baseline is the mean of 30 draws with no remeshing,
including a final device wait. The harness timed each flight tick from
polling through staging, stats, buffer reuse waits and draw submission,
excluding sleep. GPU work can overlap ticks. These measurements exclude
Swift, editor UI and presentation.

The RTX 3060 peaked at 6.31 ms per tick. Tracy measured polling, camera
requests and uploads at 1.89 ms p95 and 4.38 ms maximum. GPU time from
opaque drawing through tonemapping peaked at 6.72 ms across 179 captured
draws. In a separate 480 × 270 run with GPU meshing and ray tracing,
Vulkan synchronization validation reported no errors. The flat and
chunked renders of the initial terrain differed by 0.015 of one 8-bit
colour step RMS. The CPU test checks the reassembled vertices exactly.

**The 60 Hz goal depends on GPU headroom.** Renoir already exceeded the
budget at 960 × 540 with the initial cut frozen. At 480 × 270 the longest
frame fence wait took 29 ms. A single mesh creation took 12 ms, so a byte
allowance cannot guarantee a wall-clock deadline. A responsive render
loop can still show older detail for several frames. The number of new
cuts depends on worker speed and elapsed flight time. Profile that
latency as well as frame duration when tuning LOD.

#### Planet checks

The CPU round-trip test uses a 480 px focal length and 24 px cell target
directly, without the editor's orbital adjustment. At 30 km from the centre
it produced 10,312 triangles with 132 resident bricks. Four metres above
the northern surface it reached depth 13 with 390,902 triangles and 6,238
resident bricks. No edges were unmatched. Returning to orbit reproduced
the original positions and indices exactly.

A separate offscreen run used the optimized renderer on the RTX 3060
Laptop at 960 × 540, with ray tracing off. From 30 km the cut used
a focal length of 1,440 px for meshing. At 21.6 m above the north pole
it used 480 px. Both used a 24 px target and a 480 px camera focal length.
After 18 warmup frames, 60 draws including a final device wait averaged
1.97 ms in orbit (8 chunks, 83,292 triangles) and 4.09 ms near the
surface (114 chunks, 375,326 triangles). These timings hold the cut
fixed and exclude generation, uploads, editor UI and presentation.

#### Refinement during descent

The benchmark below runs the CPU mesher synchronously at 31 fixed heights.
It uses CMS by default. Pass `--dc` for Dual Contouring on the same flight.
It descends from 20 km above the north pole to 4 m, climbs to 150 m and
repeats the last stretch. It uses the editor's orbital adjustment with
a 640 px camera focal length and a 32 px target. Preparation includes
generation, meshing and chunk publication. The last two columns count
bytes and simulated upload batches. No renderer or GPU is required.

```bash
ninja -C build Sources/CLavaForgeCMS/cms_descent
build/Sources/CLavaForgeCMS/cms_descent
build/Sources/CLavaForgeCMS/cms_descent --dc
```

The 7B.1 comparison used the median total preparation time of three runs
per configuration. A headless version of the same flight attached a Vulkan
compute context on an RTX 3060 Laptop with validation off. These timings
include compute transfers and exclude the renderer's mesh uploads and drawing.

| Mesher | CPU preparation | Vulkan preparation | Triangles at 4 m | Upload bytes over flight | Batches |
|---|---:|---:|---:|---:|---:|
| CMS | 668 ms | 750 ms | 390,902 | 228,761,064 | 61 |
| DC | 1,042 ms | 639 ms | 191,732 | 116,867,016 | 39 |

DC roughly halved geometry and cut Vulkan preparation time by 15% on
this flight. CMS prepared the same views faster on the CPU. Compare
end-to-end frame times with real mesh uploads before choosing a default.

Three paired optimized runs compared the same samples with commit
`803caa3`. Median preparation time per sample fell from **104.9 ms to
34.1 ms**. Total preparation fell from 3.13 s to 1.15 s. Both versions
produced 228,761,064 bytes in 61 batches with identical work counts at
each height. A separate check hashed chunk origins, interleaved vertices
and indices at all 31 stops. All hashes matched.

The offscreen flight harness also tested the asynchronous path on the
RTX 3060 Laptop at 960 × 540 with raster shadows and real mesh uploads.
It moved from 20 km to 8 m above the pole on a logarithmic path, then
stopped at 4 m on tick 240. Each tick was paced at 60 Hz. Mesh age counts
ticks since the camera sample used by the displayed cut, including time
spent waiting for a replacement. When a new cut changed no geometry, the
current mesh counted as up to date for that sample.

| Median of three runs | Phase 6 | With overlapping uploads and faster meshing |
|---|---:|---:|
| Displayed mesh age, median | 9 ticks | 2 ticks |
| Displayed mesh age, p95 | 17 ticks | 5 ticks |
| Time to final cut after stopping | 7 ticks | 2 ticks |
| Mesh replacements | 34 | 59 |
| Uploaded MiB | 235.3 | 340.5 |
| Tick p99 | 6.04 ms | 6.71 ms |

All six runs finished at 390,902 triangles and stayed within 16.67 ms per
tick. More frequent updates increased upload traffic. Even with the faster
worker the displayed cut could lag by eight ticks. The test excludes Swift,
the editor UI and presentation. A separate run with Vulkan synchronization
validation enabled reported no errors.

### 11. Persistence

The following versions describe the current engine. The next revision
adopts a [current-format-only policy](forge-planet-assets.md#identity-and-format-policy).

Baked snapshots use v2 for corner materials. Both v1 and v2 load
as baked fields. Baked saves continue to write v2.

Generated snapshots now use [indexed v4 pages](forge-voxel-paging.md).
The field stores the built-in scene, generator revision, extent, maximum
depth and authored bricks. The v3 reader still accepts the original pruned
tree with a single checksum. Both readers rebuild edit counts and occupancy.
The camera cache, derived ancestors and undo history stay out of the file.
Custom C++ generator callbacks have no persistent ID and cannot be saved.

## What stays

- The CMS mesher per block, `contourFace`, loop linking and fans.
- `faceStride` / `edgeStride` stitching and the 2:1 balance.
- `BrickCut`'s reasons and debug overlay, view error, and `staleAround`, as a
  sparse version.
- Per-block mesh caches in both meshers, the per-brick chunk vertex cache,
  and order-independent chunk hashes.
- Stroke resolution (`resolveEdges`), materials, stamps and raycast, run
  against generated bricks instead of baked ones.

## Phases

Each phase lands with the existing 54 CMS tests passing, plus its own.

1. **Scale-free indexing (complete).** A homogeneous depth-12 field has one
   cut leaf and no brick jobs. Tests cover deep coordinates, loop identity,
   an exact mesh comparison across volume sizes and GPU sculpting and undo.
2. **Bricks at every level, from a generator (complete).** The cut requests
   bricks at each selected level plus the owners of their boundary samples.
   Both meshers read a shared edge at the finest incident level. Tests cover
   exact full-detail buffers, coarse crossings, mixed-level watertightness
   and camera changes on CPU and Vulkan.
3. **Edits at a target depth (complete).** Sparse authored leaves,
   derived samples and crossing counts, storage-aware balancing, undo
   and v3 snapshots with v1/v2 loading. Tests cover watertight mixed
   terrain, exact mesh restoration, round-trips and CPU/Vulkan parity.
4. **Compact bricks and the cache budget (complete).** Tests cover live
   crossings, LRU order, a scripted terrain flight, authored data and undo
   under eviction, and CPU/Vulkan agreement with only the pinned set.
5. **Render chunks and async work (implemented).** Tests cover a split
   past 64 chunks and merge to one, exact reassembly including materials,
   edits and undo in flight, and Vulkan device rebinding. The target is
   a 16.67 ms frame budget during flight. See section 10 for timings.
6. **Planet generator and camera-relative rendering (implemented).**
   Tests cover an orbit-to-surface round trip, closed edges at mixed
   depths, cave sampling, sculpt persistence, CPU/Vulkan meshes, precise
   camera motion and JSON round trips.

## Open questions

- Brush detail UX: an automatic depth from the radius, an explicit "detail"
  slider, or both?
- The generator interface: C++ only, or also expressible in GLSL for GPU
  generation?
- How coarse an edit may be over finer existing edits: always the finest, as
  proposed, or let a coarse "smooth" brush deliberately erase detail?
