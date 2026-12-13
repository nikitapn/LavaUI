# Forge voxels: adaptive storage depth

Phases 1 and 2 are implemented. Phases 3–6 remain design proposals.

`BrickCut` now stores a sparse tree and visits leaves in the original z/y/x
order. Each GPU job has 27 neighbour entries. A coarse entry can refer to
shared sparse descendants because the field still stores crossings only at
the finest depth. Both meshers key those crossings by the fine sub-edge's
level, axis and signed 64-bit coordinates. Vulkan meshing requires
`shaderInt64`. Forge enables it when available and falls back to CPU
meshing otherwise.

Use `BrickField::generate` for a read-only field backed by a scene or a
custom `Generator`. Set a view or uniform level before the first rebuild.
Without either, both meshers request full detail. The C API takes the first
view in `lf_cms_generate` and accepts camera changes via `lf_cms_refresh_view`.
In generated space, `pixelError` sets the target projected cell width.
Generated bricks stay cached across camera moves until the field is replaced.
The editor still uses `lf_cms_bake` for editable, saveable volumes.

## Why

`BrickField` stores one uniform finest lattice. `brickDepth` fixes it for the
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

A voxel object has a **generator**, a deterministic SDF plus materials
(today's `Scene` functions, later a planet: sphere + layered noise + caves).
Unedited space is never stored as authoritative data. Bricks are produced from
the generator on demand at whatever depth is asked for. They live in a cache
that can be evicted under a memory budget.

**Edited** bricks are authoritative. A stroke replaces the generator inside
its region from then on. They are what gets saved and journalled.

`bake()` becomes "attach a generator". Today's eager bake survives only as a
test convenience.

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

  Re-deriving after a stroke touches only the stroke's ancestors: O(depth) per
  brick touched.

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
way. Keys become (level, axis, lattice index at that level). The "key by the
fine sub-edge" trick is only needed while a derived coarse edge stands for a
fine one; a derived edge can store which fine sub-edge it came from.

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

- A stroke picks a **target depth**: by default the level whose cell is about
  brush radius / 4, clamped to the generator's maximum. An explicit "detail"
  control can override it (open question).
- Inside the stroke's AABB plus one cell: split nodes down to the target
  depth, materialise bricks from the generator (or by subsampling the stored
  parent), then apply the CSG as `applyStroke` does today.
- If finer edited bricks already exist in the region, the stroke is applied
  at **their** depth too, so earlier fine detail is never discarded by a
  coarse brush.
- Re-derive the ancestors (section 2). Mark the region dirty for the cut and
  the mesher (today's `update(lo, hi)`).
- Undo journals each brick it changes, at every level. The derived ancestors
  are re-derived, not journalled. Store journal bricks compressed (section 8).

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
  reports per brick (for example the maximum normal turn inside it). Keep
  today's geometric error where finer stored data exists (edited space). This
  is the usual planet/clipmap criterion and needs no lookahead.

Rough working set for a flat view: each LOD level covers a distance shell of
about `3π d²` surface in `(8h)²` blocks, about `3π F² / (64 k²)` blocks per
level. At focal 800 px and `k = 8`, that is about 1.5k blocks per level, about
20k for 13 levels. A uniform lattice can't come close to that.

### 7. Meshing and the GPU

The per-block mesher is unchanged in substance: 8³ cells at the block's
stride, faces at the finer side's stride, edges at the finest stride around
them. It reads through a **block view** instead of global lattice lookups:
the block's own brick plus its face/edge/corner neighbours' bricks at the
strides the stitching asks for. That view is built once per job.

- **CPU:** the block view replaces `findLeaf` per lookup.
- **GPU:** no global page table. Each job uploads a 27-entry neighbour slot
  table (brick slot and level per neighbour), and the shader reads through
  it. Brick upload becomes "the cut's working set", sent incrementally like
  today's edited-brick copies.
- Generation can move to the GPU later (the generator in GLSL, one dispatch
  per batch of new bricks). It is not needed for v1.

### 8. Memory

- Edge records are 6 KB of a 6.7 KB brick and mostly dead: only edges whose
  corners straddle zero are read. The save format already drops dead edges.
  Do the same in memory for cached and edited bricks (corners plus a compact
  list of live edges) and expand on demand when meshing. Expect 5–10× smaller
  bricks.
- A generated-brick cache with a byte budget and LRU eviction. Bricks in the
  current cut plus one ring are pinned.
- Edited bricks stay resident in v1. Paging them to disk is a later step.

### 9. Precision and rendering

- Lattice indices become `i64` (or `(level, i32)` pairs). World positions on
  the CPU are double, or integer lattice plus a float fraction.
- **Render chunks** replace the 64 fixed chunks: octree nodes at a chunk
  level (each about 16–64 blocks), created and destroyed as the cut moves.
  Vertices are in **chunk-local float coordinates**, with one transform per
  chunk, BLAS per chunk as now, and the per-brick chunk vertex cache keyed the
  same way.
- At planet scale the engine needs camera-relative rendering (the per-chunk
  origin minus a double-precision eye). That is an engine-wide change, flagged
  here and not designed here.

### 10. Work off the main thread

A planet's cut changes every frame while flying. Generation and meshing run
on the Taskflow pool (`cms::parallelFor` today, a proper task graph then).
The cut can show the previous mesh for a block until its replacement is ready.
Pop-in is acceptable; frame hitches are not. Uploads stay batched
(`lf_renderer_begin/end_mesh_batch`). This is the "async remesh" step that was
deferred earlier, and it becomes required here.

### 11. Persistence

Format v2 stores:

- the generator: its kind and parameters (seed, radius, noise stack, maximum
  depth);
- the edited bricks only, keyed by (level, index) and compressed as in
  section 8;
- no derived ancestors and no generated bricks, since both are rebuilt on
  load.

v1 files load as "no generator" plus every brick as edited at `brickDepth`,
so today's `.cms` files keep working.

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
3. **Edits at a target depth.** Splitting and materialising, derived
   ancestors, the stored-depth limit in the cut, undo, and format v2 with v1
   loading. Test: a fine stroke in coarse ground is watertight; undo restores
   the exact mesh; save→load round-trips.
4. **Compact bricks and the cache budget.** Live-edge lists and LRU
   eviction. Test: memory stays under budget while flying a scripted path.
5. **Render chunks and async work.** Dynamic chunks with chunk-local
   coordinates, and generation and meshing off the main thread. Measure with
   Tracy: no frame over budget while flying.
6. **Planet generator and camera-relative rendering.**

## Open questions

- Brush detail UX: an automatic depth from the radius, an explicit "detail"
  slider, or both?
- The generator interface: C++ only, or also expressible in GLSL for GPU
  generation?
- How coarse an edit may be over finer existing edits: always the finest, as
  proposed, or let a coarse "smooth" brush deliberately erase detail?
- Whether derived coarse edges keep their fine sub-edge (needed for the
  key-matching trick) or crossings are re-keyed per level everywhere.
- Paging edited bricks to disk for very large edited worlds, and its file
  layout.
