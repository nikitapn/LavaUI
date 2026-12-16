# Forge planet assets

Forge can load [version 1 procedural recipes](#procedural-recipes)
and compose them with an in-memory terrain. Built-in scenes support
[paged v4 edits](forge-voxel-paging.md). Streaming `.planet` assets and
binding saves to external sources are planned for 7B.3 and 7B.4.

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

## Procedural recipes

Open [ForgeProcedural](../Examples/ForgeProcedural/scene.json) to try
the standalone planet. Its voxel record needs only `procedural`, `extent`
and `brickDepth`. The editor uses the planet camera and view-dependent cut.
If present, the scene's legacy `seed` field must be 9. The recipe has its
own independent noise seed.

The following [Planet.procedural](../Examples/ForgeProcedural/Planet.procedural)
reproduces the built-in planet, including its two winding galleries.

```json
{
  "version": 1,
  "evaluator": 1,
  "base": "planet",
  "seed": 0,
  "operations": [
    { "op": "galleries", "orbit": 0.972, "radius": 0.012 }
  ]
}
```

All five fields are required. The format version describes the JSON
schema. The evaluator revision identifies the code that interprets it.
The unsigned 32-bit seed varies the rock noise and gallery phase. The
planet radius is `extent × 10000 / 16384`. With an empty operations array,
the planet consists of solid noise-displaced rock.

Use `"base": "terrain"` for a modifier such as
[Caves.procedural](../Examples/ForgeProcedural/Caves.procedural).
It inherits the supplied terrain's radius, density and materials. An
optional `requiresTerrain` string pins its 32-hex-digit XXH3-128 ID.
Modifiers require at least one operation and a terrain source. The C++
field accepts them now. The editor can open standalone recipes until
the terrain reader lands.

| Operation | Parameters | Effect |
|---|---|---|
| `galleries` | `orbit` in (0, 1.5], `radius` in (0, 1], both fractions of planet radius | Carve two winding tunnels about perpendicular axes. |
| `carve` | `center` as [x, y, z] and positive `radius` in volume-local units | Subtract a sphere. |
| `fill` | Same as `carve` | Add a sphere, including inside an earlier cave. |
| `paint` | Same sphere plus `material` of `auto`, `rock`, `dirt`, `snow` or `ice` | Set the material inside the sphere. The last matching paint wins. |

Geometry and paint are independent. Each channel follows array order.
Coordinates and sphere radii are limited to a magnitude of 10⁹. V1 accepts
up to 64 operations and 64 KiB per file. Forge rejects unknown or duplicate
keys, unsupported revisions and invalid operations during scene load.
Reload the scene to pick up changes. Paths resolve relative to the scene.

**Persistence until 7B.4.** Sculpt and undo work in memory. V4 cannot
identify an external recipe. Forge rejects a voxel record that pairs
`procedural` with `file` and refuses to save a scene with outstanding
recipe edits before writing any snapshots. The original
[ForgePlanet](../Examples/ForgePlanet/scene.json) uses the built-in preset
and retains its saved edits.

## Layout and ownership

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

## Erosion and baking

Erosion is a surface process: water runs over the terrain and carves
valleys into it. Run it on the elevation heightfield, never on voxels. The
planet stores the eroded elevation. The recipe adds 3D features such as
caves, overhangs and arches on top of it.

### Resolution budget

The editor preset has a 10 km radius and 0.5 m cells (extent 16384,
brick depth 13). One cube face spans about 15.7 km of arc.

| Cell | Samples per face | Samples in total | Raw at 4 B per sample |
|---|---|---|---|
| 0.5 m | about 32k² | 6.4 G | about 25 GB |
| 4 m | 4096² | 100 M | about 400 MB |
| 16 m | 1024² | 6.3 M | about 25 MB |

Do not store the full resolution. Erosion's large structure, such as
drainage networks, valleys and ridges, spans tens of metres and more. Below
a few metres, simulated gullies are indistinguishable from well-shaped
noise.

### Three levels

1. **Global, about 16 m: tectonic uplift and fluvial erosion.** Solve
   the stream power law over geological time with an implicit O(n) solver
   (Braun and Willett 2013; Cordonnier et al. 2016 for terrain from uplift
   and erosion). The solver produces a drainage network. Rivers reach the
   sea or a lake, tributaries join, and valleys connect. Fill depressions
   across the whole sphere first (priority-flood, Barnes et al. 2014). An
   enclosed basin then becomes a lake rather than a sink that traps every
   river.
2. **Regional, about 4 m: hydraulic and thermal refinement.** Upsample
   the global result in tiles that overlap their neighbours, then run
   droplet hydraulic erosion and thermal (talus) erosion. The coarser level
   constrains the finer one. Fix river outlets and tile-edge inflows from
   the global flow so refinement cannot reroute a river. This is the finest
   level the planet stores.
3. **Local, 4 m to 0.5 m: detail evaluated on demand.** Do not simulate
   it. A recipe operation adds gullies and runnels aligned with the stored
   flow direction and slope, such as noise warped along the slope gradient.
   Full detail then exists only near the camera, and file size stops
   growing with resolution.

Each level is a deterministic function of the recipe seed and the level
above it. Checkpoint each level so a later level can be rerun without the
earlier ones.

### Sphere

- Route flow on one graph over all six faces. Edge cells take their
  neighbours from the adjacent face. Rivers must cross seams without a
  kink or a dam.
- Use real cell areas and distances in the solver. Cube-sphere cells near
  face corners are smaller, about 1.4 times. A cell grid that assumes
  uniform spacing erodes them at a different rate.
- Use an equal-area-leaning cube mapping, such as a tangent warp, to keep
  that variation small.

### Channels

Alongside elevation, the planet stores:

- **Flow direction** and **flow accumulation**: river paths and gully
  orientation for level 3, river materials and placement of water bodies.
- **Sediment and deposition**: alluvial fans, riverbeds and scree for the
  material rules.
- **Hardness or strata**, if the baker models them: inputs that cave
  operations can follow, such as dissolution along a soft layer.

These channels are separate tile ranges, like the material channel, so a
geometry query never reads them.

### Diffusion-limited aggregation

Diffusion-limited aggregation (DLA) grows branching structures that resemble
ridge and valley networks. The multi-scale form grows a coarse tree,
upscales it with a blur, adds finer growth and sums the result into
heights. It is fast, but it is not hydrology: nothing guarantees that water
drains along its valleys. Use it as **uplift input to level 1**. DLA shapes
dendritic mountain ranges, and the stream power solver carves consistent
valleys into them. For an asteroid without water, DLA alone or noise alone
is enough.

### 3D features

Overhangs, arches and karst caves need voxels. Keep them local:

- **Recipe operations informed by the bake**, such as cave systems under
  river valleys or along soft strata. They stay deterministic and cost
  nothing to store.
- **Offline 3D erosion around chosen sites**, such as a canyon or an arch.
  Store the result as an authored layer with the same addressing as edits.
  Do not run it planet-wide.

### Order of work

1. Read the planet's elevation pyramid at a coarse bake with face seams and
   the nested-sample rule from [What changes with distance](#what-changes-with-distance).
   Supply a `TerrainSource` that samples the tiles in place of `planet::rock`.
   The same `planet::carveCaves` modifier can operate on either base.
2. Write the offline baker for levels 1 and 2. It is a CLI tool with
   checkpoints. Level 1 runs on the CPU. Level 2 may use the GPU.
3. Add the level 3 detail operation to the recipe evaluator.

Tests: a river that must cross a cube-face seam, a closed basin that must
become a lake, tiles that agree along shared edges after level 2, and
byte-identical output for the same seed and generator revision.

## Identity and format policy

The scene paths locate files. Use XXH3-128 content IDs for terrain and
recipes. Hash canonical terrain data incrementally during the bake and
publish the ID in the header so opening a planet requires no full scan.
Use XXH3-64 checksums for individual tiles and v5 edit pages.
Store the planet ID, recipe ID and evaluator revision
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
