# Forge voxel paging

This extends [adaptive voxels](forge-adaptive-voxels.md). The unit of storage
is the authored Hermite brick. Render chunks change with the view and their
IDs can be recycled. A disk page therefore groups neighbouring edited bricks
in volume space, independent of the current mesh, renderer or camera.

Phases 7A through 7E are implemented.
The [planet asset design](forge-planet-assets.md) separates the immutable
`.planet` terrain, the `.procedural` recipe and each world's `.cms` edits.
The binary layout below documents the current implementation.

## Roadmap

| Phase | Deliverable | Acceptance check |
|---|---|---|
| 7A | Indexed snapshots and independent page decoding | Read any page without its neighbours. Compare meshes against v3 at several distances. |
| 7B | Bounded cache for decoded edits | Revisit evicted edits under a tiny budget. Verify brush queries, seams, undo and CPU/GPU agreement. |
| 7B.1 | Compose terrain and procedural sources beneath edits | Preserve exact planet output for both CMS and Dual Contouring. |
| 7B.2 | Load versioned `.procedural` recipes | Reproduce the planet preset and apply its caves to a separate terrain. |
| 7B.3 | Stream a `.planet` tile pyramid with shared page I/O | Bake a synthetic planet and verify shared signs across faces and levels. |
| 7B.4 | Bind v5 edits to the source identities and index exact edit coverage | Locate edits from metadata alone. Reject mismatches, replace the demo snapshot and retire older formats. |
| 7C | Persist derived coarse edit bricks independently of the terrain pyramid | An orbital view of a densely edited planet reads coarse data without loading all fine pages. |
| 7D | Asynchronous requests and prefetch | Fly faster than disk throughput without blocking the frame or showing unedited terrain. |
| 7E | Incremental saves and recovery | Interrupt saves at each write boundary. Reopen the last complete generation and compact without changing the field. |

## 7A. Random access

The C++ `SnapshotIndex` reads the header, directory and edit tree from a
seekable stream. Query it with a brick coordinate at the volume's maximum
brick depth. A hit gives the exact edit covering that brick and its page.
A page read seeks directly to its payload and verifies its checksum before
decoding. No neighbouring corners, generator calls or camera state are
needed to decode it.

7B.4 replaced the v4 snapshot with v5, described below. 7C added its
derived pages before any v5 file was in use, so the tag did not change. Only the current revision is read: [older files are reported](forge-planet-assets.md#identity-and-format-policy),
not migrated. Section 7B describes which bytes remain resident.

### Binary layout

All scalars are little-endian. Records have no alignment padding.

| Section | Contents in order |
|---|---|
| Header, 64 bytes | `CMSF`, u32 version 5, f32 half-extent, i32 maximum brick depth, u8 source flags (1 terrain, 2 recipe), 16-byte terrain ID, 16-byte recipe ID, u32 evaluator revision, zero padding |
| Root slots, 2 × 48 bytes at 64 and 112 | u64 generation, u64 index offset, u64 index bytes, u64 logical end, u64 index checksum, u64 checksum of the first 53 header bytes and the preceding slot fields |
| Body, from byte 160 | Pages and indexes in any order. Pages close at 64 KiB decoded. |
| Index | u32 edit page count, u32 derived page count, u64 edit tree bytes, then 28 bytes per page (edit pages, then derived pages: u64 file offset, u32 stored bytes, u32 decoded bytes, u32 brick count, u64 payload checksum), then the edit tree |

The header records the [source identity](#7b4-bound-edits-and-an-exact-index).
An absent source has a cleared flag, a zero ID and, for the recipe, a zero
revision. Generation *g* lives in slot *g* mod 2. A reader takes the newest
slot whose checksum and index both verify, and ignores everything past its
logical end. The index ends exactly there. A complete save is generation 1
with the other slot zeroed. An unedited volume occupies 176 bytes. Each
page is a Zstandard frame (level 1) or raw bytes when compression would not
shrink it. Equal stored and decoded sizes denote raw data. Checksums use
XXH3-64. The edit tree is one byte per node in pre-order. A nonzero byte
lists the octants holding edits below and zero marks an authored brick. The
*n*th zero byte of the tree is the *n*th record across the edit pages in
directory order, so the tree alone gives every edit's depth, coordinates,
page and slot. Likewise the *n*th nonzero byte is the *n*th derived record,
the [ancestor](#7c-persisted-ancestors) at that branch. Derived pages cover
every branch or none. Octant order matches the Morton order used for lookups:
X contributes the low bit of each octant, Y the middle and Z the high bit.

Each record carries f32 scale, u8 flags, 512 signed corner bytes, a
192-byte mask of live edges and one four-byte Hermite record per set bit in
ascending edge order. Material mode 0 means automatic, 1 adds one constant
byte and 2 adds 512 bytes. The depth comes from the tree. The prefix counts
used for runtime lookup are reconstructed on decode. A derived record then
adds a u16 count and, per edge whose span changes sign more than once,
a u16 edge index and u32 crossing count in ascending edge order. Undo
history, generated caches and transient mesh IDs stay out of the snapshot.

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

`lf_cms_load` uses `BrickField::loadFile`. Since 7B.4 opening reads only
metadata and retains the sparse tree and a page and record number per
edit. A corrupt payload is reported when that page is first read. The tree
keeps each edit's depth limit even when its payload is absent. A borrowed `std::istream` has no
lifetime guarantee, so `load(stream)` materialises edits before trimming.

- Point samples, materials, crossing queries and raycasts can read cold
  bricks directly. A shared reference keeps each decoded page alive for
  the duration of the read, even if a different worker evicts it.
- Cut preparation collects missing authored bricks and their shared
  boundary owners, sorts them by page and gives each a stable slot.
  Workers recompute occupancy after all corners are available. Both CPU
  and GPU meshers consume the same slots. Distant views can still read
  many pages to derive ancestors. [7C](#7c-persisted-ancestors) persists them.
- A brush restores affected bricks before mutation and disconnects their
  old file addresses. Undo owns before-images independently. If a cold
  brick has no up-to-date backing, eviction first writes a checksummed
  record to a private temporary file. Slots are reused. A failed write
  leaves the original brick resident. Temporary backing lasts only as
  long as the field and provides no crash recovery.
- Saving to the file the field reads [appends a generation](#7e-incremental-saves-and-recovery).
  Otherwise the C API writes a sibling file and renames it over the
  destination. Either way the field then reads the saved file.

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
transient and cannot be saved.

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

[Planet v1](forge-planet-assets.md#streamed-terrain) and edit pages
share [offset reads, compression and decoding](../Sources/CLavaForgeCMS/voxel/cms/page_io.hpp).
Each reader supplies its own checksum and validates its own index.
Terrain has a separate cache with six pinned roots and no dirty writeback.

On a four-level synthetic planet with the gallery recipe, opening read
6 of 510 tiles. A CPU flight with a 480 px focal length and 32 px error
had read 76 tiles at 20 km over the north pole and 215 by 4 m above it.
Returning to orbit required no additional reads. The test suite covers
cube seams, nested samples, uncertain signs, eviction, corrupt payloads,
independent edits and CPU/Vulkan agreement in both meshers.

## 7B.4. Bound edits and an exact index

A v5 file stores the source identity of the field it edits. Loading keeps
the volume's sources when the identities are equal. A built-in preset can
also be recreated from its ID. Anything else is rejected before the field
changes. `lf_cms_generate` and `lf_cms_generate_sources` take the edit path
and check the binding from metadata before scheduling any work.
`lf_cms_check_edits` performs the same check during scene load, so a
missing, older or mismatched file fails the load instead of showing the
unedited base. The engine never saves over a file it could not attach.

Every voxel node now generates. Without view LOD the volume keeps its
uniform or full-detail cut. `lf_cms_bake` remains for reference tests, but
a baked field cannot be saved.

Both examples were converted with the pre-change code, which this change
removes. [ForgePlanet's](../Examples/ForgePlanet/Planet_1.cms) 3,508 edits
went from 721,139 v4 bytes to 709,853. Opening it reads 5,378 bytes.
Mesh hashes matched the v4 file at four views, including one above the
edits. The demo terrain was a baked v2 file at brick depth 5. It is now the
built-in terrain plus 8,449 finest-depth edits in 1,555,219 bytes, down
from 2,785,375. The edits are the bricks that differed from the generator,
plus their 26 neighbours so that shared boundary edges keep their baked
records. The full-detail mesh (781,438 triangles), every lattice sign,
material and crossing matched the baked file exactly. Opening it reads
12,920 bytes.

## 7C. Persisted ancestors

A cut above edited bricks derives each coarse ancestor from the edits: its
corners are subsampled edit values, and each edge keeps the first fine
crossing and counts the others. Deriving an ancestor near the root reads
every fine page its lattice passes through. Saving now writes the ancestor
of every branch of the edit tree in its own derived pages. The header's
source identity binds them, like the edits. Unedited terrain still comes
from the `.planet` tiles and recipe.

After a load, a requested ancestor with a persisted copy is read from its
derived page, otherwise it is derived as before. Both give the same bytes,
so meshes are unchanged. An ancestor depends only on the edits and sources
inside its closed bounds, the same rule that already retires resident
ancestors. A stroke or undo therefore forgets the persisted copies of
the ancestors it retires, and those are derived from the fine edits until the next save.
Nothing is written back. The fine edits stay authoritative. Saving takes
each ancestor from the resident brick, the old file or a fresh derivation,
in parallel batches.

The acceptance test sculpts 160 overlapping strokes at depths 9 and 10 into
a 3 km patch of the planet preset. This yields 9,577 edits in 165 pages
and 2,653 ancestors in 53 derived pages, 4.3 MB in all. With a zero edit
budget, an orbital view at 30 km read 4 derived pages and no fine page.
With the derived pages disabled, the same view read 37 fine pages and
re-read 33 when returning from the ground. Meshes matched the resident field at
orbit, at 40 m above the edits, after a further stroke and after its undo.
The saved bytes were identical after each round trip.

The examples were rewritten with derived pages and their mesh hashes still match. Derived
pages add about 30%: ForgePlanet is 919,758 bytes and the demo terrain
1,948,443. Re-saving a loaded file takes 17 and 32 ms. Deriving every
ancestor, as after a fresh load from a stream, takes 52 and 140 ms on a
Ryzen 7 5800H.

## 7D. Asynchronous reads and read-ahead

The frame never waits for the disk. One worker per volume plans and meshes
each cut, and the frame only submits camera requests and polls for
publication. The previous publication stays visible until a cut and its
neighbours are complete.

[page::Cache](../Sources/CLavaForgeCMS/voxel/cms/page_cache.hpp) serves
terrain tiles and edit pages. Reads use `pread` on one descriptor, so they
run concurrently, and the cache never holds its lock during I/O. The first
request for a page performs the load, and later requests wait for it. Before,
one stream and one lock serialised every miss, including the parallel corner
pass over planet tiles. A failed load reaches every waiter and is not
cached, so the next request retries it.

Four dedicated I/O threads run read-ahead off the compute pool:

1. When a cut starts, its edit and ancestor pages are planned from the
   edit tree with the cut's own projected-error test. The terrain tiles are
   planned on the cube-sphere quadtree, at the level whose error is within
   1/32 of the cut's cell width at that distance. Reads are queued nearest
   first. The cut then issues its remaining demand reads in parallel when
   their decoded pages fit the edit budget.
2. When the cut finishes, the camera velocity, smoothed over refresh calls,
   predicts the view about two cuts ahead (0.25 to 2 s). That view's pages
   are queued in place of anything not yet started.

`lf_cms_set_read_ahead` sets the compressed budget, 32 MiB by default, split
between tiles and edits. Zero disables speculative reads. Read-ahead only
changes when data arrives, never what is meshed.

A failed read cannot expose the unedited base. A cut that cannot read an
edit or ancestor retires every slot it requested and leaves the published
chunks untouched. `lf_cms_poll` reports -2. The next refresh rebuilds the
cut from scratch and succeeds once the file is readable again. A
synchronous volume handles the error the same way instead of throwing
through the C API. Terrain read errors still stop the volume until the
asset is reloaded, as in 7B.3.

Chunk shading used to read every fine edit page. Vertex materials were
sampled on the finest lattice, which reaches the authored brick under even
a coarse vertex. Materials now come from the lattice of the brick that
meshed the vertex, its derived ancestor from afar. An orbital view of an
edited file therefore reads no fine pages through the C API either. In the
streaming test, the first cut read 65 of 258 fine pages instead of 257.

The streaming tests delay every read by 2 to 4 ms. In a 60-frame flight
low over 16,140 edits in 258 pages, no frame took longer than 0.13 ms, and
every publication matched a fresh mesher for the view that started it.
With read-ahead, 39 of 40 speculative edit reads were used. Meshing, not I/O,
limited that flight to 8 publications with or without read-ahead. On a
descent onto a level 3 planet, read-ahead fetched 58 tiles and later
requests used 31 of them. Total tile reads rose from 215 to 242, an
amplification of 13%. The final meshes matched. Corrupting an edit page under
the camera kept the previous mesh for two attempts. Repairing the file in
place then published the correct mesh.

## 7E. Incremental saves and recovery

`BrickField::commit`, behind `lf_cms_save`, saves to the file the field
already reads by appending. It truncates anything past the published end,
left by an interrupted append. It then writes the changed pages and a new
index there, syncs, and writes the root slot of the next generation. The
other slot keeps the previous generation until that root is durable. The
field then rebinds to the new index. Reused pages keep their offsets, so
the decoded cache stays valid.

Dirty tracking is the existing page binding, independent of the undo
journal. A stroke or undo detaches the edits and ancestors it changes from
their file pages. An old page is referenced again only if every record in it
is still bound to it, in the same order. Insertions and dirty records
rewrite the rest of their page. Ancestors whose page is rewritten are taken
from memory or the old page, and only missing ones are derived.

A different path, or `compact`, writes a complete generation-1 file beside
the target and renames it into place, as before. So does a save whose file
exceeds 1 MiB and twice its live bytes. The compacted file is byte-identical
to a fresh save of the field. Clearing the cache on a file change also drops
loads in flight, so a late prefetch cannot store the old file's bytes under
the new file's offsets.

The tests stop a save at each boundary: after half the appended data, after
the data, after its sync, after half the root, after the root and after its
sync. The full-write path stops after writing, after syncing and after the
rename. Reopening gives the previous field until the root lands, then the new
one. The field itself is unchanged, no temporary file remains and the next
save succeeds. A damaged newest index falls back to the previous root.

On the 24-stroke sphere test (2,386,421 bytes), adding one small stroke
appended 290,265 bytes, mostly 11 rewritten pages around it. That cost
depends on the stroke, not on the file size. 16 KiB pages cut it to 115,960
bytes, but a flight over storage with a 4 ms read latency then needed
372 reads instead of 134 and published 5 cuts instead of 8, so pages stay at
64 KiB. Repainting one region compacted the file after three appends.
