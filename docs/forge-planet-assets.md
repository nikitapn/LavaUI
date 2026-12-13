# Forge planet assets

**Design for the next format revision.** Forge currently has a built-in
[planet generator](../Sources/CLavaForgeCMS/voxel/planet.hpp) and
[paged v4 edits](forge-voxel-paging.md). External `.planet` and
`.procedural` assets are planned. Bake expensive terrain once, evaluate
local detail on demand and store each player's changes separately.

## What ships and what changes

| File | Contents | Who writes it | Runtime access |
|---|---|---|---|
| `Aster.planet` | Eroded mountains, valleys, drainage, elevation and material maps | Offline planet builder | Large, immutable, streamed by region and resolution |
| `Aster.procedural` | Seed, generator revision, ordered cave and detail operations, parameters and material rules | World author | Small, immutable recipe loaded once and evaluated on demand |
| `Saves/Expedition.cms` | Sparse sculpted and painted bricks plus their spatial index | Editor or game | Mutable, streamed by region and resolution |

A player digging a tunnel changes only `Expedition.cms`. Another save can
share both world assets and have an intact mountainside. An untouched world
needs no edit file. Ordinary saves never run erosion or rewrite either
shared asset.

The proposed voxel record resolves the three paths relative to `scene.json`.

```json
{
  "planet": "Worlds/Aster.planet",
  "procedural": "Worlds/Aster.procedural",
  "file": "Saves/Expedition.cms",
  "extent": 16384,
  "brickDepth": 13
}
```

`file` keeps its existing role as the optional edit path. A planet can omit
the recipe when it needs only baked terrain. A procedural-only world can
omit the planet when its recipe supplies a complete base field, as the
current planet preset does. A cave-only recipe requires a base. An omitted
layer is intentional. A missing referenced file is a load error.

### Layout and ownership

- **Terrain.** Store radius, units, coordinate convention, content ID and
  index roots in the planet header. Address independently compressed,
  checksummed tiles by cube face, level, X and Y. Give elevation and
  material channels separate ranges so a geometry query can skip textures.
  Border samples must agree across faces. Publish a complete bake under
  a new ID when its content changes.
- **Recipe.** Keep a versioned, deterministic list of operations with
  explicit seeds and bounds. Use planet-local coordinates so camera motion,
  page order and worker scheduling cannot move a tunnel. A recipe authored
  for a particular terrain can declare the planet ID it requires.
- **Edits.** Address bricks by depth and three volume-local coordinates.
  The edit index distinguishes untouched space from a known edit whose
  payload is cold. Mark derived overview pages separately so they can be
  discarded and regenerated without losing user data.

## One field for rendering and editing

1. **Sample the base.** The offline builder runs erosion across connected
   terrain so rivers can cross tile and cube-face boundaries. It publishes
   the finished elevation in a cube-sphere quadtree. Each tile carries
   elevation bounds, a conservative slope bound and the maximum geometric
   error of the coarser representation. Keep the coarsest level resident.
   Read finer tiles as their projected error grows.
2. **Evaluate the recipe.** In volume-local coordinates, begin with the
   radial field `length(p) - radius - elevation(direction)`. With negative
   values inside rock, a cave whose field is negative inside its void is
   subtracted with `max(rock, -cave)`. Evaluate caves in 3D so they cross
   tile seams and can have overhangs. A recipe describes how to generate
   them. Its file size need not grow with surface area.
3. **Apply edits.** An authored brick owns the final samples in its region
   at the stored depth. The first stroke there starts from the composed
   base and recipe. Subsequent strokes start from the stored brick. Never
   rerun the cave operation over a player's filled tunnel. Derive ancestors
   from the edited samples and include neighbouring owners of shared edges.

Meshing, picking, collision queries and brush evaluation must agree on this
field. Render chunks are disposable. The persistent addresses are terrain
tiles and volume-local brick coordinates.

### What changes with distance

A height tile can cover many CMS bricks. Terrain resolution and mesh depth
are independent. Select enough terrain detail to meet the cut's error
budget, including the neighbours needed to resolve its boundary. At a
shared lattice point, all incident bricks must agree on the sign. Ordinary
averaged height mipmaps can move a ridge across that point. Use nested
samples and a common boundary evaluation rule. If tile error leaves a sign
uncertain, refine the source for that sample before publishing the cut.

Radial height difference is a signed field. On steep slopes its magnitude
can exceed the distance to rock. Use conservative bounds for pruning and
ray steps, including the effects of procedural displacement. A cave or an
edit can introduce a surface in a region the elevation bounds alone would
discard. Skip a region only when the composed field proves it empty or solid.

From orbit, read coarse planet tiles and coarse summaries of edited regions.
During descent, keep the previous complete cut visible until finer terrain,
edits and shared boundaries are ready. A pending edit page must never expose
the unedited base. On ascent, release fine data independently in each cache.

## Identity and format policy

The scene paths locate files. A content ID identifies the exact terrain
used to create a save. Store the planet ID, recipe ID and evaluator revision
alongside the volume extent and lattice depth in the edit header. Include
explicit absence for optional inputs. Moving assets preserves their IDs.
Changing terrain or cave parameters changes the corresponding ID.
Reject a mismatch before attaching edits and leave the save untouched.
An explicit rebase would be a separate tool.

**Support only the current revision of each format.** Keep version tags
for clear errors. The next writer and reader can change together without
retaining migration code for earlier snapshots. This policy is independent
of content identity. Two different planets can use the same format revision.

Today the engine still writes v2 for baked objects and v4 for generated
ones, and reads v1 through v4. When switching formats, move editable
built-in objects to a deterministic source plus sparse edits and replace
[ForgeDemo's v2 terrain](../Examples/ForgeDemo/Terrain_41.cms) in the same
change. Verify its authored shape and materials before retiring the fixture.
Keep eager baking available for computation and reference tests. Retire the
old persistence paths, including v4 once superseded. Report unsupported
files in the editor instead of silently regenerating a seed or overwriting
the original file.

## Integration before 7C

- Share indexed page reads, checksums, decompression, request scheduling
  and memory accounting. Give terrain tiles and edit bricks distinct keys,
  payloads, budgets and eviction rules. Only edits need dirty writeback.
- Put exact edit coverage in the index. V4 currently scans every page on
  open to discover gaps. Opening the index should require only metadata.
  Once 7C lands, drawing the overview should also avoid fine edit pages.
- Keep the planet's offline elevation pyramid separate from 7C's derived
  edit ancestors. Invalidate an ancestor when its source IDs or dependent
  edit generations change. Never invalidate shared terrain after a stroke.

Test with two saves sharing one base, a river crossing a cube-face seam
and a cave filled by one player. From orbit to ground and back, verify the
filled cave stays filled in only that save, shared assets remain byte-identical,
and opening the overview reads no fine payloads. Also test a mismatched recipe,
an unsupported revision and a missing edit page.
