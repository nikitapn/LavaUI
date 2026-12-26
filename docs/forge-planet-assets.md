# Forge planet assets

Forge streams [version 1 elevation tiles](#streamed-terrain) and can
apply [procedural recipes](#procedural-recipes) to them. Every voxel source
supports [paged v5 edits](forge-voxel-paging.md) bound to its identity.
The first baker generates synthetic terrain.
Erosion and additional channels are described below as future work.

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

The voxel record resolves the three paths relative to `scene.json`.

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

## Streamed terrain

Open [ForgeWorld](../Examples/ForgeWorld/scene.json) for an eroded planet,
which has to be [baked](#the-home-planet-of-30-km) first. `procedural` beside
`planet` adds the caves of a recipe. The asset stores its radius in metres. Its highest point must fit
inside the volume's half-extent. Multiple nodes referencing the same
resolved path share the open file and decoded tiles. Each node has its
own field, mesh cut and edit history.

Build a larger example from the repository root with Meson.

```sh
ninja -C build Sources/CLavaForgeCMS/planet_bake
build/Sources/CLavaForgeCMS/planet_bake /tmp/Aster.planet 4
```

The optional argument is the **finest level** from 0 to 8, default 4.
Level 4 has 1,024 intervals across each face. Level 1 reproduces the
example. The tool prints the content ID for `requiresTerrain`. It writes
to a temporary file and renames it after a successful bake. An open asset
retains the previous file until scene reload.

[PlanetAsset::bake](../Sources/CLavaForgeCMS/voxel/cms/planet_asset.cpp)
accepts a radius and a deterministic elevation function of a unit direction.
The CLI supplies a 10 km radius, or that of `--radius`, and a synthetic ridge and valley crossing
the +X/+Z seam. An offline erosion solver can supply a finished heightfield
through the same interface. The builder holds a tile and directory data
in memory and hashes uncompressed samples incrementally.

### Planet v1 layout

All scalars are little-endian. The format fixes the units to metres and
uses a normalized cube projection. Face order is +X, −X, +Y, −Y, +Z, −Z.
Set the major coordinate to ±1. The next two axes in cyclic XYZ order carry
U and V from −1 to +1. Normalize the resulting direction. At equal absolute
coordinates, sampling prefers X, then Y, then Z.

| Region | Contents in order |
|---|---|
| Header, 56 bytes | `LFPN`, u32 version, u32 tile cells (64), u32 finest level, f64 mean radius, u32 channel layers (0 or 1), u32 reserved (0), 16-byte canonical XXH3-128 ID, u64 metadata checksum |
| Directory, 44 bytes per tile | u64 offset, u32 stored size, u64 payload checksum, f32 subtree elevation minimum and maximum, f64 slope bound and f64 geometric error |
| Channel directory, 20 bytes per tile | Only with a channel layer: u64 offset, u32 stored size, u64 payload checksum, in the same tile order |
| Payload | Elevation tiles, then channel tiles, each in directory order. An elevation tile is 65 × 65 f32 heights in row order, including the shared upper borders. A channel tile is 65 × 65 [flow samples](#channels) of 4 bytes. Each tile is independently compressed with Zstd level 1 or stored raw when compression would not shrink it. |

Level L has 2ᴸ tiles per side and starts at directory entry
`2 × (4^L − 1)`. Within a level, order by face, Y, then X.
The asset ID covers the first 32 header bytes followed by decoded tiles
in directory order, elevation then channels. Level 3 detail follows the
channels, so they are part of the terrain an edit binds to. XXH3-64 covers the header with its checksum zeroed
plus the directory, and separately each stored payload. The header and
directory are verified at open. A tile is verified before decompression.
A failed read keeps the previous complete chunk publication visible.
Reload the repaired asset to resume.

### Sampling and residency

The six roots stay pinned. A 64 MiB decoded tile cache per asset evicts
fine tiles independently of edited bricks. In-flight samples retain a
reference until they finish. The directory, decompression scratch and
active references outside the cache are additional memory. Reads are
concurrent and can run ahead of the camera ([7D](forge-voxel-paging.md#7d-asynchronous-reads-and-read-ahead)).
The editor prepares the cut on its mesh worker.

Coarse samples are nested exactly. The difference between two bilinear
levels reaches its extrema at fine cell corners. The baker adds each
child's worst difference to its error and takes the maximum over children.
At runtime, a density query subtracts the uncertainty from its step and
descends when the sign is uncertain or close to the surface. This decision
is independent of the camera and brick depth. A slope bound accounts for
the cube projection. Inside the minimum radius, displacement fades toward
the centre to keep the bound finite.

For edge positions and normals the mesher chooses a continuous level with
worst radial error at most one eighth of the current cell width. If its
endpoint signs disagree with the resolved crossing, it uses full detail.
This keeps bisection and gradient probes on one surface. Caves, fills and
paint still apply in volume space.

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
Modifiers require at least one operation and a terrain source. Forge checks
the binding and extent before replacing the active scene.

| Operation | Parameters | Effect |
|---|---|---|
| `galleries` | `orbit` in (0, 1.5], `radius` in (0, 1], both fractions of planet radius | Carve two winding tunnels about perpendicular axes. |
| `carve` | `center` as [x, y, z] and positive `radius` in volume-local units | Subtract a sphere. |
| `fill` | Same as `carve` | Add a sphere, including inside an earlier cave. |
| `paint` | Same sphere plus `material` of `auto`, `rock`, `dirt`, `snow` or `ice` | Set the material inside the sphere. The last matching paint wins. |
| `gullies` | `depth` in (0, 16] and `spacing` in [0.5, 256] metres; terrain base only | Carve runnels along the terrain's stored flow ([level 3](#level-3-gullies)). |

Geometry and paint are independent. Each channel follows array order.
Coordinates and sphere radii are limited to a magnitude of 10⁹. V1 accepts
up to 64 operations and 64 KiB per file. Forge rejects unknown or duplicate
keys, unsupported revisions and invalid operations during scene load.
Reload the scene to pick up changes. Paths resolve relative to the scene.

**Persistence.** Save Scene writes each sculpted node's edits to its `file`.
The edits name the terrain and recipe IDs, so they reload only with the
same assets. [ForgePlanet](../Examples/ForgePlanet/scene.json) uses the
built-in preset. Its edits cannot be attached to `Planet.procedural`, even
though that recipe reproduces the same planet.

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
   hydraulic erosion (the virtual pipe model) and thermal (talus) erosion
   on the GPU. The coarser level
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

An eroding bake stores one flow sample per vertex beside the elevation, in
tile ranges of their own with their own cache, so a geometry query never
reads them. `PlanetAsset::flow` samples them bilinearly. A sample is
4 bytes:

| Byte | Contents |
|---|---|
| 0, 1 | Flow direction downstream scaled by the ground slope (saturating at 1), signed, as components along the unit lattice axes of the face's U and V. Zero on flats, so lakes and the sea have no direction. |
| 2 | Upstream drainage area: log₂ of square metres in sixths of an octave, zero below 1 m² |
| 3 | Ground deposited (+) or eroded (−) by level 2: signed, square root companded to ±16 m, so 1 mm steps near zero and 0.25 m at 16 m |

Level 2 averages each tile's unit discharge over the second half of the
storm and blends it like the ground change, as a vector in space because
tiles from another face measure it along other axes. That gives the
direction. The drainage area comes from routing rain over the final ground,
through lakes to the sea, as level 1 does. That routing also gives the
direction where the storm left the ground dry or ran against it. A level 1 bake
without refinement stores the direction to each vertex's receiver and its
drainage area, with no deposit. Coarse levels summarise their footprint:
the largest area, so rivers survive coarsening, the area-weighted
direction and the mean deposit.

They serve level 3 gully orientation and strength, river materials,
placement of water bodies and alluvial fans. Hardness or strata, if a
baker models them, would be another layer that cave operations can
follow.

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

### Level 1 implementation

[erosion.cpp](../Sources/CLavaForgeCMS/voxel/cms/erosion.cpp) runs level 1
on the CPU. `planet_bake --erode` bakes its result.

```sh
ninja -C build Sources/CLavaForgeCMS/planet_bake
build/Sources/CLavaForgeCMS/planet_bake /tmp/Aster.planet 4 --erode --seed 1 --steps 200 \
    --checkpoint /tmp/Aster.lfer
```

- **Lattice.** The planet's cube projection, with `64 << level` intervals
  per face edge, so the finest tiles sample it vertex for vertex. Seam and
  corner vertices are shared. Neighbours are the vertices that share a face
  quad, giving 8 everywhere except the 8 cube corners, which have 6. A seam
  is an ordinary edge, so rivers cross it without stitching. Distances are
  great-circle metres, and each vertex's area is its share of the solid
  angle of its quads.
- **Initial terrain.** Seeded 3D gradient noise on the sphere gives
  continents with shelves. Uplift follows ridged belts and is strongest
  inland. Each lattice cell's hash includes the seed, so threads cannot
  change the result.
- **Step.** Apply uplift, then fill depressions with Priority-Flood+ε from
  every vertex at or below sea level. Route each land vertex to its steepest
  lower neighbour on the filled surface, ties to the lower index. Build the
  stack depth-first from each outlet and accumulate drainage area upstream.
  Solve `h = (h + F·base) / (1 + F)` with `F = K·dt·A^m / L` from the outlet
  upstream, where `base` is the receiver's new height, or its water surface
  in a lake or the sea. Lake beds do not incise. Basins are independent, so
  runs of whole basins go to the worker pool.
- **Hillslopes.** Three terms shape the ground between channels, in this
  order after each fluvial pass:
  - Erodibility is scaled by `A² / (A² + Ac²)`, with a channel area `Ac` of
    500 m², about two cells. Sheet flow then cuts no gully.
  - Slopes steeper than 0.75 (37°) fail. Four parallel passes lower each
    land vertex to at most that gradient above its neighbours. The debris
    is assumed to leave through the channels.
  - Soil creep (`D` = 0.004 m²/yr) diffuses land elevation implicitly: eight
    Jacobi iterations of backward Euler, with weights `1/(2d²)` over the quad
    neighbours. The sea is a fixed boundary. Creep runs last, so it rounds
    the creases that the slope limit leaves.

  Without these terms every vertex that collected water cut its own
  one-cell gully. Single-direction routing then aligned them into parallel
  rills that the bilinear tiles turned into notches. On a 25 m test grid the
  terms cut cell-scale roughness from 11.3 m to 2.6 m. The values were tuned
  at the level-4 spacing (15 m) over 200 steps:
  - A threshold alone let hillslopes grow to median gradients above 1.
  - `D` of 0.02 or more blurred every valley, because 4 Myr of creep at that
    rate spreads about 300 m.
  - Applying the slope limit after creep left planar facets aligned with
    the lattice.

  `--channel-area`, `--diffusion` and `--critical-slope` set the terms, and
  zero disables each one.
- **Output.** The eroded elevation, with lake beds left as basins, goes
  through `PlanetAsset::bake`. The checkpoint stores elevation, water
  surface, drainage area and receivers per vertex, compressed and
  checksummed, together with the grid and parameters, so level 2 can start
  from it.

Known limits:

- Vertices below sea level count as ocean even when enclosed, so inland
  basins become seas instead of dry lows.
- Channel heads still follow the eight lattice directions. Routing to
  several neighbours would remove that bias if it shows.
- Routing, the basin solve and the hillslope passes run in parallel. The
  flood's heap is the main serial cost. A level-4 bake has 6,291,458
  vertices at 15.3 m spacing. Its 200 steps took 311 s at 421% CPU on a
  Ryzen 7 5800H. The planet file is 30.7 MB and the checkpoint 72 MB.

### The home planet of 30 km

[ForgeWorld](../Examples/ForgeWorld/scene.json) is the world one begins in: a planet
of 30 km with sea, lakes and rivers, and a Moon of 5 km. The planet file, some
200 MB, is not in git. Bake it first, in about 15 minutes on a Ryzen 7 5800H with an
RTX 3060:

```sh
B=build/Sources/CLavaForgeCMS/planet_bake
$B /tmp/Home4.planet 4 --radius 30000 --erode --seed 1 --steps 200 --checkpoint /tmp/Home.lfer
$B Examples/ForgeWorld/Home.planet 5 --refine --from /tmp/Home.lfer
```

- `"extent": 32768, "brickDepth": 14` keeps cells at 0.5 m. Ground, water, building
  and memory are as at 10 km.
- **Uplift** is the default 5e-4. The planet of 10 km before it, with the same
  continents, had 2e-4 for the sake of its rivers. On one three times as large that
  leaves plains: peaks of 695 m and a mean slope of 0.04. The default gives peaks of
  1515 m, a slope of 0.08 (0.13 before), and rivers half as steep as those before.
- **Level 5** has a height every 23 m. Level 6 takes four times as long, and more than
  25 GB of memory to put its rivers together, which is too much for 38 GB.
- Worlds that were saved stay at the size they have.

### Level 2 implementation

[erosion_refine.cpp](../Sources/CLavaForgeCMS/voxel/cms/erosion_refine.cpp)
refines a level 1 checkpoint to the planet's finest level. It runs the tile
passes of [erosion_tile.cpp](../Sources/CLavaForgeCMS/voxel/cms/erosion_tile.cpp)
on the GPU through [gpu_erosion.cpp](../Sources/CLavaForgeCMS/voxel/cms/gpu_erosion.cpp).

```sh
# From a checkpoint, to level 5 (2048 intervals per face, 7.7 m):
build/Sources/CLavaForgeCMS/planet_bake /tmp/Aster.planet 5 --refine --from /tmp/Aster.lfer
# Both levels in one run, level 1 at level 4:
build/Sources/CLavaForgeCMS/planet_bake /tmp/Aster.planet 5 --erode --erode-level 4 --refine
# Level 1 alone from its checkpoint, at the level it was made for:
build/Sources/CLavaForgeCMS/planet_bake /tmp/Aster.planet 4 --from /tmp/Aster.lfer
```

- **Tiles.** Each face is cut into cores of 512 intervals. A tile adds a
  halo of 48 vertices on each side and is simulated as one square lattice.
  Past a seam the halo continues in its own face's projection, so it lands
  on the next face. Spacing and cell area come from the sphere per vertex.
- **Base.** Catmull-Rom interpolation of level 1 elevation. Two half Jacobi
  passes over level 1 land first damp the diagonal hatching its
  eight-direction routing leaves. Seeded noise adds 1.5 m of detail at
  wavelengths from 40 m down, so water has something to organise.
- **Rivers.** Level 1 keeps them in place. Each level 1 vertex in a tile
  with a donor outside the tile receives the donor's upstream area times
  the rain rate as discharge. Lakes start full to their level 1 surface.
  Rain falls on every cell and evaporates slowly.
- **Step.** The virtual pipe model (Mei, Decaudin and Hu 2007) moves water
  through four pipes per cell. Water dissolves ground below its transport
  capacity, which scales with speed, slope and depth, and deposits above
  it. Sediment moves semi-Lagrangian. Pairs of the eight neighbours steeper
  than the angle of repose (0.8) exchange ground. Where a stream carries
  more than 0.05 m²/s per metre of width, the angle drops to 0.35, so its
  banks fail and channels widen into valleys. Every pass writes only its
  own cell.
- **Blend.** Only the change erosion makes is kept. A vertex takes the
  changes of every tile that reaches it, on any face, with weight 1 in a
  core falling smoothly to 0 halfway through the halo. Seams, corners and
  tile edges stay continuous, and no tile's outer boundary shows.
- **Channel beds.** Erosion never takes a cell below its lowest neighbour.
  A pit slows the water, which drops a bar below it, and beds turned into
  beads of pits and bars. The limit halved bed roughness along a test
  valley.
- **GPU.** One shader holds the six passes, chosen by a specialization
  constant. A batch of 16 tiles stays on the device for the whole run, and
  steps are submitted 64 at a time. The CPU reference agrees with it to
  1 mm after 120 steps, and a device repeats its own result bit for bit.
  Another device or `--cpu` gives a slightly different planet, with its own
  content ID. `--gpu name` picks a device. `--tiles 5,6,9,10` simulates
  only those tiles for a quick look, and the rest keep the base.

The run is a storm rather than a climate. At realistic rain (2 × 10⁻⁶ m/s)
3000 steps of 0.2 s simulate ten minutes, and the river inflows had not
crossed a tile. Level 2 rains 10⁻⁴ m/s for 8000 steps of 0.25 s. Tuning
also found:

- Without the smoothing passes, new gullies followed level 1's hatching.
- A lower angle of repose everywhere slumped level 1's hillslopes by up to
  16 m. Choosing it by water depth collapsed lake shores and coasts, and by
  speed alone it caught thin sheet flow. Discharge per width singles out
  streams.

Known limits:

- Above level 6 the routing graph needs too much memory, so the drainage
  area is the storm's. Long rivers have not reached steady flow by its end:
  at level 5 it stored them about five times too small.
- Level 1 never limits slopes below sea level, so continental shelves end
  in underwater cliffs with gradients up to 3.7. Level 2 relaxes them, and
  the coast retreats a few cells.
- A level 5 bake from the level 4 checkpoint simulates 96 tiles of 609²
  vertices for 8000 steps. It took 334 s on a laptop RTX 3060, about 55 s
  per batch of 16 tiles, and 350 s with channels. The planet file is
  196 MB, 76 MB of it channels. Level 6 has four times the tiles.

### Rivers at rest

A planet with stored channels and a sea shows its rivers without simulating
them. [rivers.cpp](../Sources/CLavaForgeCMS/voxel/cms/rivers.cpp) builds the
network and the mesh, and `river.frag` moves the pattern on it.

- **Network.** Every lattice vertex that drains at least 0.05 km². The file
  stores areas, not routes, so a Priority-Flood over those vertices alone,
  from the mouths upstream, finds them again. The level 5 example has 4,510
  rivers and streams, and takes about 5 s on a background thread.
- **Water level.** Each cross-section stands 0.2 to 1.3 m over its lowest
  ground, by drainage area, and never lower than the next one downstream, so
  the river backs up behind a bump. Where no bank confines it, the water
  thins to nothing instead of hanging in the air.
- **Lakes.** On such a planet, basins under 5,000 m² start empty
  (`WaterGround::smallestLake`). Most are dips in a channel, and the 15 m
  water map drew them as blocks across the river.
- **Drawing.** The mesh holds the rivers within 7 km of the eye and is
  rebuilt when the eye has moved 1 km. Velocity comes from Manning's formula.
  Foam grows with slope. The surface is pulled toward the eye by 3% of the
  distance, about the terrain's own error at 32 px.
- `LAVA_FORGE_RIVERS=0` draws none.

Rivers are not drawn from further than 6 km.

### Live stretches

With `LAVA_FORGE_HYBRID_WATER=1`, digging or filling at a river hands that
part of it to the flood solver.
[live_rivers.cpp](../Sources/CLavaForgeCMS/voxel/cms/live_rivers.cpp) decides
which part, and the engine carries its orders to the solver
(`lf_cms_rivers_run`).

- **Start.** Every river within 120 m of the edit goes live. The solver gets
  the channel's water, a spring where each river comes in, and a drain where
  one leaves. The river mesh leaves these sections out. Flow is 8 m³/s per
  km² drained, about what the drawn depths hold at running speed.
- **A dam.** Water that backs up to a spring moves the spring 100 m upstream.
  What a drain no longer gets goes missing from the river below it, down to
  the sea or the next live stretch, so its bed runs dry.
- **The wave below.** The loss travels: `LiveRivers::advance` moves it at 5/3
  of the water's speed, the pace of a flood wave in a channel, and adds up
  what meets at confluences. The water returns the same way. It runs on while
  the flood rests, and after the stretch is gone. The rivers it is in are a
  mesh of their own (`waves` in `lf_cms_rivers_mesh`), made again up to four
  times a second: 0.6 MB on the example, where all rivers near are 40 MB.
- **Settling.** Every 5 s the water in each tile is compared with the last
  look. The total would not do: while a pit fills from a channel that
  empties, it stays the same. After three calm looks the flood stops
  stepping, still drawn, until something disturbs it.
- **End.** If the ground is by then as it was baked, after an undo for
  example, the stretch goes back to rest.
- **Lakes** give and take the flood's water themselves, so a live river ends
  and starts at their shores.
- **Thin films.** The solver dries thin moving water elsewhere, but not along
  a live channel: small streams would vanish.
- **Look.** The flood's mesh carries the solver's velocity (`packFlow` in
  layered_mesh.comp), so where water runs `flood.frag` gives it the resting
  river's ripples, foam and colour from the shared `stream.glsl`. This holds
  for any flood, not only a river's. Foam counts a slope of 0.2 at most:
  a drop within one row of cells was a solid white line.
  It is pulled toward the eye like the resting river, but only as far as the
  ground in the optical map leaves clear, so a pool does not show through its
  dam.
- **Steep water.** The four quads at a corner find the same sheets around it
  (`cornerSheets`) and share their mean height; each guessing for itself tore
  steep water into diamonds. Beyond 3 m per metre it is a fall, not a sheet.
- **Saving.** Nothing extra is stored. On loading, the saved edits bring
  their stretches to life again.

A 30 m dam on a river draining 9.4 km² cost about 1 ms of solver time per
tick in the headless probe.

Known limits:

- A stretch with a waterfall that throws spray never counts as settled, so
  it is simulated for as long as the scene is open.
- Water led away from the river follows the ground, but does not join
  another river's drawn flow.
- The wave starts again when a scene with a dam is loaded: the river below
  is full at first.
- Through a lake the wave passes slowly, but the lake's level stays.

### Level 3: gullies

A `gullies` operation in a terrain recipe carves runnels that follow the
planet's stored flow, near the camera only and without storing anything.

```json
{ "op": "gullies", "depth": 1.5, "spacing": 12 }
```

`depth` is the deepest cut in metres, from 0 to 16. `spacing` is the
distance between runnels across the flow, from 0.5 to 256 m. A runnel's
rounded V takes about a third of the spacing, so a spacing several times
the depth gives gentle runnels and a smaller one gives slots. The recipe's seed varies the
pattern. The terrain must store flow channels; Forge refuses the scene
otherwise.

- **Where.** Strength grows with slope from 0.08 to 0.4, starts below
  ridge crests (drainage area from 20 to 200 m²) and fades in trunk
  channels (from 2 × 10⁴ to 2 × 10⁵ m²), whose beds level 2 already
  shaped. Ground where level 2 deposited more than 0.25 m, such as fans
  and riverbeds, smooths out by 1.5 m. Flats, lakes and the sea have no
  slope and stay uncut.
- **Pattern.** Phasor noise (Tricard et al. 2019): wave kernels on a
  jittered lattice, each a wave across the flow under an envelope one
  spacing wide. The phase of their sum gives stripes along the flow with
  even contrast and exact spacing, which bend as the flow turns and fork
  where the sum vanishes; the cut fades there. Rotating stretched noise
  about distant lattice corners swung runnels into hooks wherever the
  flow turned, and its blends left straight seams.
- **Distance bound.** Carving only removes rock. A point in the air keeps
  the terrain's density, and rock deeper than `depth` moves up by it.
  Only the band in between reads the flow, and its density is divided by
  three times the steepest wall the profile allows, because the phase
  advances faster where kernels interfere. A test checks the result
  against the distance to a densely sampled surface: on uniform flow,
  a third of this bound fails it, so the margin covers turning flow.
- **Level of detail.** Topology and picking see the full detail. Edge
  probes fade the cut out between an eighth and half of the spacing, so a
  coarse cut never resolves runnels it cannot show.
- **Slope.** The channel layer stores the ground slope as the length of
  its flow vector, so the strength needs no extra elevation reads.
- **Cost.** Meshing the level 5 example from 700 m above the ground with
  galleries and gullies made 2 to 4% more triangles than galleries alone
  and took 20 to 30% longer, at pixel errors 32 and 16.

Known limits:

- Runnels follow the bilinear flow of the finest stored level, so they
  bend at its cell edges (7.7 m at level 5), and some end in short hooks
  where the flow turns sharply.
- The base terrain itself is bilinear between stored samples. Its facets
  show between runnels, where level 3 leaves the ground alone.

### Order of work

1. The synthetic elevation pyramid and streamed `TerrainSource` landed in
   7B.3. The same galleries can operate on either base.
2. Level 1 runs on the CPU, with checkpoints, as described above.
3. Level 2 runs on the GPU, as described above.
4. Level 3 is the `gullies` recipe operation, as described above.

Tests: a river that must cross a cube-face seam, a closed basin that must
become a lake, tiles that agree along shared edges after level 2, and
byte-identical output for the same seed and generator revision.

## Biomes

Unpainted ground on a planet takes its surface layers from
`cms::planetLayers` (`voxel/cms/biome.cpp`). The inputs are the height above
the datum radius, latitude, the ground normal, and, when the terrain stores
flow channels, drainage area and deposit. Noise on the sphere wanders the
climate lines by up to 150 units. A planet without channels gets the climate
alone, as if no water had run.

| Layer | Where it lies |
|---|---|
| Snow | Above a snowline that falls from 700 units at the equator to the datum at the poles, lower in hollows that collected deposit |
| Ice | In catchments over 2,000 m² near the snowline, reaching up to 240 units further down in the largest |
| Grass | Warm gentle ground: denser where drainage makes it wet, none below the datum |
| Dirt | Other gentle ground: dry ridges, the band between grass and snow, and the seabed |
| Rock | Cliffs, scoured channels and trunk riverbeds |

The vertex carries `dirt - ice` and `snow - grass` in its two UV floats, and
`voxel_body.glsl` takes rock as the remainder. The rules keep each pair
apart, with rock or the alpine band between them, so a triangle that
interpolates across a boundary never cancels one member of a pair against
the other. Chunk building reads flow at the coarse level matching each
block's cell size. It caches flow and noise per position within a brick,
which keeps the cost within run-to-run noise of building without biomes.

Basins below the datum show as dirt until water is rendered. The climate
lines are tuned for relief of about ±1.5 km on a 10 km planet. On a larger one
the same erosion makes higher mountains, by about the root of its size, and the
lines go up with them (`climateHeight` in biome.cpp): 1.73 times for 30 km, where
the equator's snow begins at about 1200 m. A smaller planet keeps those of 10 km.

## Ocean

A planet node with `"seaLevel": <height>` in its `voxel` block has a sea
whose surface lies that far above the datum radius. In the inspector, use
**Ocean On/Off** and the **Sea Level** slider. Only drawing reads the sea
level (`VoxelConfig.sameVolume`), so changing it never regenerates the
volume, and it is undoable like other node edits.

Rendering is split in two, because the glass pass cannot read the depth
buffer:

- The voxel shader dims and tints ground below the sea by the water its
  light crosses. That is the depth below the surface on the way down, and
  the slanted path on the way back to the eye (`water.glsl`). Red is
  absorbed first, then green, and the water fills in its own scattered
  colour.
- `ocean.frag` draws the surface as a fullscreen pass at the start of the
  glass pass. Each pixel's view ray meets the sea sphere, writes its depth,
  and blends what the surface reflects: the sky by Fresnel and the sun's
  glint off twelve travelling wave trains. Each train fades by its own
  wavelength with the pixel footprint. The eye's height above the sea is
  computed in double on the CPU, since a float sphere test at a 10 km
  radius loses metres. The surface depth is pulled three depth-buffer
  steps toward the eye, so ground a few decimetres under the sea does not
  z-fight it.

The [basin solver](../Sources/CLavaForgeCMS/voxel/cms/water_basins.cpp)
determines where water stands. The engine floods the planet's elevation at
level 4, 1,024 cells per face edge or about 15 m, in about a second on a
background thread. It does so when the ocean is turned on, the sea level
moves or the planet changes, and keeps drawing the old map until the new
one lands:

- The sea is all ground at or below sea level, as level 1 erosion counts
  it. The bake carved no outlets for basins below sea level, so filling
  them to their rims instead turned 32% of `Refined.planet` into lake,
  against 0.9% this way.
- On the first flood every other enclosed depression fills to its spill level
  (Priority-Flood without an epsilon, so flats stay dry).
- A cell is wet where any of its corners is, at its highest corner's level.
  The shoreline then falls inside wet cells and the terrain's own depth
  test draws it.

The map reaches the GPU as an RGBA8 atlas of the levels' float bits, read
with `texelFetch`. The ocean pass draws the sea sphere only over sea cells.
The voxel shader tints ground only below a wet cell's level, so a pit
drilled into a mountain below sea level stays dry and lake beds are seen
through their lakes. A planet from a recipe alone has no elevation to
flood, and keeps the sea everywhere below its level.

Lakes get their own surfaces. For each wet cell at a different level from
the sea, `lakeSurfaces` builds a flat quad at that level. The corners
come from the lattice's integer cube coordinates. Cells either
side of a face seam therefore meet exactly, and a lake's cells share their
corners: `Refined.planet` has 111,200 lake triangles. The engine uploads
them as one mesh in planet space. `lake.frag` shades them with the sea's
`waterSurface` (`water.glsl`), with the waves at half steepness, since a
lake has less fetch for the wind. For that draw the push constants carry
the planet's clip transform, multiplied in double, because the Lights
buffer that holds the planet's frame is bound to fragments only. As with
the sea, each quad covers a whole cell, and the shore's ground hides the
rest of it by depth.

Water follows voxel edits. After an edit the whole lattice floods again
in the background to find the new equilibrium. The engine tracks finite
lake volumes and animates the change in level after redistribution. The
engine builds the flood's ground (`WaterGround`) once per planet from the
asset's elevation and calls `lf_cms_ground_follow` each frame.

- The volume logs the bounds of every geometry edit and undo, and takes a
  new epoch, unique across volumes, whenever its field is replaced. A new
  epoch re-reads every edited region the field holds, saved ones included.
- Each column whose ray from the centre may cross an edit's box is measured
  twice: the first surface met falling through the edited volume, and the
  same through its unedited source. The ground keeps the difference, not
  the edited height, because recipes such as gullies carve detail the
  lattice never sees, and an absolute height would step by that much at
  every edit's rim. The fall starts above both the box and the unedited
  ground, so an edit under the surface, a cave, changes nothing.
- The [W1 basin graph](forge-water.md#w1-implementation) transfers spills
  to lower lakes and ultimately the sea. Raising a rim increases capacity.
  Digging a dry pit adds no water. A dam across a lake displaces water
  and can split it. Undo restores the terrain with the remaining water.
  A channel from the coast lets the sea in. Closing it leaves a finite
  pool that can subsequently drop below sea level.

Following runs on the loop thread, which edits the volume, and waits while
a generation or cut is in flight. The flood copies the ground, so the next
edit never waits for it.

When an edit changes the water, the change plays out over time instead of
jumping (`WaterChange`). It animates where the water ends up rather than
simulating the flow:

- Each cell eases from the level shown when the new map arrives to its
  settled level. A cell that dries sinks into its bed, the lowest ground at
  its corners, and one that wets rises from it. The bed is never above the
  wet end, so water does not climb into ground an edit raised under it.
- The ease is out, `1 - (1 - t)^2`: water leaves a breach fastest at first,
  while the head above it is highest. The change takes 1.5 s times the
  square root of its largest rise or fall in metres, from 1.5 s to 20 s.
- An edit during a change starts the next one from what is on screen. A new
  planet or sea level replaces the water at once.
- While it runs, the map texture gets a second layer of starting levels, and
  `oceanFlow.x` in the Lights header carries the eased progress. A dry end
  beside a wet one holds its bed less 10^6, so the shader knows where the
  water goes. The lake mesh covers every changing cell, sea included, and
  each vertex carries how far above its settled level it starts (`uv.x`).
  The lake pass leaves dry cells and sea cells to the terrain and the
  ocean.

`CLavaForgeCMS` compiles with `-O2` in debug builds too (`Package.swift`).
Unoptimised, the flood after an edit took 10–20 s instead of about 1 s.

One ocean is drawn per frame, for the first planet with a sea level. The
grass rule still uses the datum for its shoreline. A single height per
column cannot distinguish a lake from a cave beneath it. The
[planetary water roadmap](forge-water.md) covers rivers, underground
flow and saving water volumes to disk.

## Identity and format policy

The scene paths locate files. Use XXH3-128 content IDs for terrain and
recipes. Hash canonical terrain data incrementally during the bake and
publish the ID in the header so opening a planet requires no full scan.
Use XXH3-64 checksums for individual tiles and edit pages.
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

The engine reads and writes only the current `.cms` revision, v5. Every editable
object generates from a deterministic source plus sparse edits.
[ForgeDemo's terrain](../Examples/ForgeDemo/Terrain_41.cms) was converted
from baked v2 and verified against it. Eager baking remains for computation
and reference tests but cannot be saved. Scene load reports an unsupported,
missing or mismatched edit file instead of regenerating the seed. The
original file is left as it was.

## Integration before 7C

- Share indexed page reads, checksums, decompression, request scheduling
  and memory accounting. Give terrain tiles and edit bricks distinct keys,
  payloads, budgets and eviction rules. Only edits need dirty writeback.
- Put exact edit coverage in the index. Done in v5: opening reads only the
  header, directories and edit tree. Since 7C the overview reads
  persisted ancestors instead of fine edit pages.
- Keep the planet's offline elevation pyramid separate from 7C's derived
  edit ancestors. Invalidate an ancestor when its source IDs or dependent
  edit generations change. Never invalidate shared terrain after a stroke.

Test with two saves sharing one base, a river crossing a cube-face seam
and a cave filled by one player. From orbit to ground and back, verify the
filled cave stays filled in only that save, shared assets remain byte-identical,
and opening the overview reads no fine payloads. Also test a mismatched recipe,
an unsupported revision and a missing edit page.
