# Forge voxel paging

This extends [adaptive voxels](forge-adaptive-voxels.md). The unit of storage
is the authored Hermite brick. Render chunks change with the view and their
IDs can be recycled. A disk page therefore groups neighbouring edited bricks
in volume space, independent of the current mesh, renderer or camera.

Phase 7A is implemented. The remaining phases describe planned work.

## Roadmap

| Phase | Deliverable | Acceptance check |
|---|---|---|
| 7A | Indexed v4 snapshots and independent page decoding | Read any page without its neighbours. Compare meshes against v3 at several distances. |
| 7B | Bounded cache for decoded edits | Revisit evicted edits under a tiny budget. Verify brush queries, seams, undo and CPU/GPU agreement. |
| 7C | Persist derived coarse bricks | An orbital view of a densely edited planet reads coarse data without loading all fine pages. |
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

The editor still uses `BrickField::load` to materialise every authored brick
and rebuild occupancy after all shared corners are available. The loader
keeps the old field intact on failure. This stage bounds the extra payload
buffer during save and load, while resident edits still grow with the
total edited area. Baked saves stay at v2. Readers accept v1–v3 and the
next save of a generated v3 field upgrades it to v4.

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

## 7B–7E. Streaming design

- **Residency.** Distinguish generator space, unloaded edits and resident
  edits. Start with a separate 128 MiB decoded edit budget alongside the
  existing 64 MiB generated cache. Pin the cut, shared sample owners and
  active brush dependencies. Clean cold pages may be evicted. Dirty pages
  need recoverable backing before eviction. Undo must keep old contents
  accessible even when the current page changes.
- **Distance.** Cache exact subsampled ancestors with first crossings,
  hidden-crossing counts and dependency versions. Invalidate ancestors
  and shared boundaries after edits or undo. The fine edits remain authoritative.
- **Scheduling.** Prioritise visible pages and pending brush queries, then
  read ahead along the flight path. Try 32 MiB of compressed read-ahead.
  Keep the last complete mesh visible until the new cut and its neighbours
  are ready. A missing or corrupt edited page must never become a generator
  sample. Measure read amplification, resident bytes and frame stalls.
- **Saving.** Track dirty pages separately from the undo stack. Append
  replacement pages and changed index paths, flush them, then publish a
  checksummed generation in alternating root slots. Keep the previous root
  readable until publication completes. Compact live pages into a replacement
  file when obsolete space warrants it. This will require a new layout
  revision beyond the single-directory v4 snapshot.
