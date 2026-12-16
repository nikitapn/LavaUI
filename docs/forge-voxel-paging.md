# Forge voxel paging

This extends [adaptive voxels](forge-adaptive-voxels.md). The unit of storage
is the authored Hermite brick. Render chunks change with the view and their
IDs can be recycled. A disk page therefore groups neighbouring edited bricks
in volume space, independent of the current mesh, renderer or camera.

Phases 7A through 7B.3 are implemented. The remaining phases describe planned work.
The [planet asset design](forge-planet-assets.md) separates the immutable
`.planet` terrain, the `.procedural` recipe and each world's `.cms` edits.
The binary layout below documents the current implementation.

## Roadmap

| Phase | Deliverable | Acceptance check |
|---|---|---|
| 7A | Indexed v4 snapshots and independent page decoding | Read any page without its neighbours. Compare meshes against v3 at several distances. |
| 7B | Bounded cache for decoded edits | Revisit evicted edits under a tiny budget. Verify brush queries, seams, undo and CPU/GPU agreement. |
| 7B.1 | Compose terrain and procedural sources beneath edits | Preserve exact planet output for both CMS and Dual Contouring. |
| 7B.2 | Load versioned `.procedural` recipes | Reproduce the planet preset and apply its caves to a separate terrain. |
| 7B.3 | Stream a `.planet` tile pyramid with shared page I/O | Bake a synthetic planet and verify shared signs across faces and levels. |
| 7B.4 | Bind v5 edits to the source identities and index exact edit coverage | Locate edits from metadata alone. Reject mismatches, replace the demo snapshot and retire older formats. |
| 7C | Persist derived coarse edit bricks independently of the terrain pyramid | An orbital view of a densely edited planet reads coarse data without loading all fine pages. |
| 7D | Asynchronous requests and prefetch | Fly faster than disk throughput without blocking the frame or showing unedited terrain. |
| 7E | Incremental saves and recovery | Interrupt saves at each write boundary. Reopen the last complete generation and compact without changing the field. |

## 7A. Random access

The C++ `SnapshotIndex` reads the header and directory from a seekable
stream. Query it with a brick coordinate at the volume's maximum brick
depth. A hit gives one candidate page. Gaps inside a page's Morton range
are possible, so check the decoded brick bounds for exact ownership.
A page read seeks directly to its payload and verifies its checksum before
decoding. No neighbouring corners, generator calls or camera state are
needed to decode it.

A complete load currently validates every page before replacing the field.
Baked saves use v2. Readers also accept v1 and v3. The next revision
[retires legacy formats](forge-planet-assets.md#identity-and-format-policy).
Section 7B describes which bytes remain resident.

### Binary layout

All scalars are little-endian. Records have no alignment padding.

| Section | Contents in order |
|---|---|
| Header, 24 bytes | `CMSF`, u32 version 4, f32 half-extent, i32 maximum brick depth, u32 built-in scene ID, u32 generator revision |
| Data | Independent pages in octree traversal order, each at most 64 KiB decoded |
| Directory, 72 bytes per page | First and last inclusive maximum-depth brick coordinates (each 3 × i64), u64 file offset, u32 stored bytes, u32 decoded bytes, u32 brick count, u32 payload checksum |
| Footer, 8 bytes | u32 page count, u32 checksum of header, directory and page count |

The footer lets the writer emit pages in one pass without seeking back.
An unedited volume occupies 32 bytes. Each page is a Zstandard frame
(level 1) or raw bytes when compression would not shrink it. Equal stored
and decoded sizes denote raw data. Checksums use 32-bit FNV-1a over stored
bytes, as in the legacy snapshot. The directory must describe contiguous
payloads with disjoint, increasing Morton ranges. X contributes the low bit
of each octant, Y the middle and Z the high bit. Three coordinates keep
all 59 bits per axis supported by the lattice.

Each brick carries its u8 depth, three i64 brick coordinates **at that
depth**, f32 scale, u8 flags, 512 signed corner bytes, a 192-byte mask of
live edges and one four-byte Hermite record per set bit in ascending edge
order. Material mode 0 means automatic, 1 adds one constant byte and 2
adds 512 bytes. The mask replaces the v3 requirement to sample neighbouring
bricks to know which edges have records. The prefix counts used for runtime
lookup are reconstructed on decode. Undo history, generated caches, derived
ancestors and transient mesh IDs stay out of the snapshot.

### First comparison

The reference field was a sphere of half-extent 3 with maximum brick depth
13. Three strokes at depths 3, 6 and 4 produced 1,944 edited bricks across
28 pages. The v3 file was 1,391,729 bytes. V4 used 225,028 bytes including
2,048 bytes of metadata. Saving directly and converting the v3 file gave
identical v4 bytes. Hashes over positions, normals and triangle indices
matched at all three views (373,080, 130,264 and 6,572 triangles).

The page bodies totalled 1,803,376 bytes before compression. A single-threaded
in-memory comparison on a Ryzen 7 5800H averaged 100 passes over those
same bodies per run. Times below cover a full pass and exclude disk I/O,
checksums, brick reconstruction and meshing.

| Codec | Payload bytes | Encode | Decode |
|---|---:|---:|---:|
| Zstd level 1 | 222,980 | 1.55 ms | 0.62 ms |
| LZ4 default | 273,622 | 0.85–0.95 ms | 0.25 ms |

V4 uses Zstd for the smaller files. Revisit that choice with cold reads
and real planet edits in 7D. The sphere has many uniform regions.

## 7B. Bounded edit residency

`lf_cms_load` uses `BrickField::loadFile`. V4 does one sequential validation
pass, retaining the sparse tree and a page and record number per edit. The
directory alone cannot distinguish holes inside a page range. Open time
therefore still scales with file size. The tree keeps each edit's depth
limit even when its payload is absent. A borrowed `std::istream` has no
lifetime guarantee, so `load(stream)` materialises edits before trimming.

- Point samples, materials, crossing queries and raycasts can read cold
  bricks directly. A shared reference keeps each decoded page alive for
  the duration of the read, even if a different worker evicts it.
- Cut preparation collects missing authored bricks and their shared
  boundary owners, sorts them by page and gives each a stable slot.
  Workers recompute occupancy after all corners are available. Both CPU
  and GPU meshers consume the same slots. Distant views can still read
  many pages to derive ancestors. This motivates 7C.
- A brush restores affected bricks before mutation and disconnects their
  old file addresses. Undo owns before-images independently. If a cold
  brick has no up-to-date backing, eviction first writes a checksummed
  record to a private temporary file. Slots are reused. A failed write
  leaves the original brick resident. Temporary backing lasts only as
  long as the field and provides no crash recovery.
- Save still writes a whole snapshot. The C API creates a sibling file,
  closes it and renames it over the destination. The active field can
  keep reading the old inode until it closes, including after Save As.
  The next load uses the replacement. Incremental commits and durable
  recovery remain in 7E.

### Budget and counters

The edit budget defaults to **128 MiB per volume** and survives generation
and load. Use `BrickField::setEditCacheBudget` or
`lf_cms_set_edit_cache_budget`. It is independent of the 64 MiB generated
brick budget. `lf_cms_cache_stats` reports the following values.

| Counter | Meaning |
|---|---|
| `edited_bytes` | Authored working bricks plus decoded LRU pages |
| `pinned_edit_bytes` | Working bricks required by the active cut and its ring |
| `decoded_page_bytes` | Decoded pages retained for reuse |
| `page_reads`, `page_evictions` | Demand reads and LRU removals, including private spill records, excluding the initial scan |
| `spill_writes` | Completed private writebacks |

At zero budget the cut keeps its pins. Active operations can temporarily
hold additional bricks and one page buffer per worker. The budget excludes
octree and directory metadata, the 64-stroke undo journal, allocator
overhead, renderer resources and the OS file cache.

### Stress check

With the 1,944-brick field above and a 256 KiB edit budget, one save
followed by three views at Z = 2.5, 4 and 20 reproduced the v4 bytes and
all three mesh hashes. The near cut pinned 1,881,360 bytes. At Z = 20 the
field retained 261,956 bytes of edits with no pins. The initial cache
performed 42,796 demand reads. Temporary read buffers and sorting requested
owners by page brought that to 410 in one run. Worker scheduling changes
the exact count. These are page decodes, including OS cache hits.

The zero-budget tests compare against an in-memory field, visit near
and far cuts, and check sculpting, paint, raycasts, undo, snapshot bytes
and watertightness. The Vulkan test compares CPU and device meshes after
eviction and return.

## 7B.1. Composable field sources

[FieldSources](../Sources/CLavaForgeCMS/voxel/cms/field_sources.hpp) accepts
one base. A procedural recipe can provide that base itself or modify the
density and materials of a supplied terrain. A modifier can require a
particular terrain ID. The field validates the combination and binds the
callbacks once when the volume opens. Both meshers, picking and the first
stroke then use the same generator. Authored bricks retain final density
and material values, including any rock used to fill a procedural cave.

The source identity records the optional terrain and recipe IDs, evaluator
revision, extent and actual brick depth. Each ID is an unseeded XXH3-128
digest in canonical byte order, matching `xxhsum -H128`. The built-in presets
use their canonical scene name as the recipe content. The revision tracks
changes to the evaluator. Custom callbacks without an identity remain
transient. V4 still writes only built-in scene IDs and rejects external
sources before writing any bytes.

The 31-step [descent benchmark](forge-adaptive-voxels.md#refinement-during-descent)
produced byte-identical chunk origins, vertices and indices before and after
7B.1 for each CPU mesher. The composed planet test also compares separate
rock and cave callbacks against the single preset at orbital and cave views.

## 7B.2. Versioned procedural recipes

[ProceduralRecipe](../Sources/CLavaForgeCMS/voxel/cms/procedural.cpp)
uses Glaze to read a [typed recipe](forge-planet-assets.md#procedural-recipes).
Hash the compact JSON emitted from the validated fields in schema order.
This preserves operation order while ignoring whitespace, object key order
and equivalent spellings of numbers. The engine compiles each distinct
path once per scene load. Workers retain immutable operations even after
the scene releases the recipe handle.

The example recipe matched the built-in planet byte for byte for all 31
descent views with both CPU meshers. Tests also apply the galleries to a
separate terrain and check ordered fills, paint, edits and undo.

## 7B.3. Streamed elevation

[Planet v1](forge-planet-assets.md#streamed-terrain) and v4 edit pages
share [offset reads, compression and decoding](../Sources/CLavaForgeCMS/voxel/cms/page_io.hpp).
Each reader supplies its own checksum and validates its own index.
Terrain has a separate cache with six pinned roots and no dirty writeback.

On a four-level synthetic planet with the gallery recipe, opening read
6 of 510 tiles. A CPU flight with a 480 px focal length and 32 px error
had read 76 tiles at 20 km over the north pole and 215 by 4 m above it.
Returning to orbit required no additional reads. The test suite covers
cube seams, nested samples, uncertain signs, eviction, corrupt payloads,
independent edits and CPU/Vulkan agreement in both meshers.

## 7C–7E. Streaming design

- **Distance.** Cache exact subsampled edit ancestors with first crossings,
  hidden-crossing counts and dependency versions. Bind them to the planet
  and recipe IDs. Invalidate affected ancestors and shared boundaries after
  edits or undo. The fine edits remain authoritative. Use prebuilt elevation
  tiles for the unedited landscape.
- **Scheduling.** Request terrain tiles and edit pages for the same cut.
  Prioritise visible pages and pending brush queries, then read ahead along
  the flight path. Try 32 MiB of compressed read-ahead.
  Keep the last complete mesh visible until the new cut and its neighbours
  are ready. A missing or corrupt edited page must never become a generator
  sample. Measure read amplification, resident bytes and frame stalls.
- **Saving.** Write only the world's `.cms` overlay. Track dirty pages
  separately from the undo stack. Append replacement pages and changed
  index paths, flush them, then publish a
  checksummed generation in alternating root slots. Keep the previous root
  readable until publication completes. Compact live pages into a replacement
  file when obsolete space warrants it. This will require a new layout
  revision beyond the single-directory v4 snapshot.
