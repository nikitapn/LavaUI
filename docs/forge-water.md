# Forge planetary water

**W1 is the default.** Forge tracks finite lake volumes in memory and
[draws the resulting water levels](forge-planet-assets.md#ocean).
[W2 surface flow](#w2-cpu-prototype) is available for testing. The
[W3 volumetric solver](#w3-cpu-reference) runs in the editor behind a flag,
[drawn and queried by position](#w4-local-surfaces-and-underwater-queries)
since W4. It [trades water with lakes, the sea and surface flow](#w5-exchange-with-lakes)
since W5. W6 runs the solver and surface extraction on Vulkan.
[W7](#w7-sleeping-paging-and-coordinated-saves) saves accepted water
alongside the terrain and pages out quiet floods. W8 and an
[adaptive volumetric grid](#adaptive-volumetric-grid) are proposed work.

The first end-to-end test is a lake above a dry cave. Dig through the lake
bed from below. Water should fall into the cave, run through a tunnel and
emerge in a lower valley. Fly into orbit, save, reload and come back. The
upper lake should have lost exactly the water now in transit and downstream,
within a measured numerical tolerance. Plug the tunnel and the remaining
water should back up.

Two rules guide the design.

1. **Every cubic metre has one owner.** A change in level follows from a
   change in volume or available space. Moving between representations
   transfers ownership once.
2. **Activity drives simulation.** The camera selects rendering detail.
   A moving flood keeps advancing out of view. A quiet lake costs little
   even when the camera is on its shore.

## Three ways to represent water

| Region | Authoritative state | Initial resolution target | Update target |
|---|---|---|---|
| Ocean and settled lakes | Fixed ocean level, finite basin volumes and outlets | 15–60 m basin lattice | On topology changes and exchanges |
| Rivers and overland floods | Water depth and discharge across cell edges | 2–15 m surface cells | 5–30 Hz |
| Tunnels, overhangs and waterfalls | Liquid fraction and face velocities in sparse 3D bricks | 0.5–2 m cells | 30–60 Hz |

These are starting points for benchmarks. The solvers share a simulation
clock and can take smaller steps for stability. A lake can use all three
representations at once in disjoint regions.

```text
 Upper lake  ⇄  Shoreline breach  ⇄  Tunnel       Valley  ⇄  Lower lake
 Reservoir      Surface tiles       3D bricks    Tiles      Reservoir
                                        └─ Fall ──▲
```

For background on coupling local 3D flow to large expanses of surface
water, see [Chentanez, Müller and Kim](https://diglib.eg.org/items/e8fb33da-d8a6-4b58-bc8d-87a65e2a42f4).
Forge also needs to preserve connections under solid terrain and across
unloaded regions.

## W1 implementation

[Water basins](../Sources/CLavaForgeCMS/voxel/cms/water_basins.cpp) run on
the existing water worker for planets backed by a `.planet` asset. The
first solve fills natural depressions on the original terrain to their
spill elevations, then applies any saved terrain edits. Later solves
start from the last accepted `WaterState`. The renderer can interpolate
between maps without affecting that state.

- Priority-Flood records the first entry to each depression and follows
  the drainage path across dry ground to a downstream basin or the ocean.
  Process basins upstream first so a spill can fill a lower lake before
  leaving the graph. Ties use lattice order. Each solve rebuilds the whole
  graph. Basin IDs are local to that solve.
- Each physical vertex owns the adjacent quarter cells up to their
  midpoints in cube coordinates. Compute each footprint from its solid
  angle times the squared datum radius. Sum the pieces across seams once.
  This approximates a sloping shoreline with columns of constant bed
  height. A wet corner only contributes its own footprint.
- Sort columns by bed elevation. The capacity at level `h` is the sum of
  `area × max(0, h − bed)` up to the spill. Below the rim, neighbouring
  pools may still be separated by a ridge. Sweep the beds from low to
  high to find where pools join. Only excess above a saddle can reach
  the other side. Once submerged, the pools share a level.
- Carry water forward by column. A new wall displaces water into the
  surviving parts of its old pool in proportion to their old volumes.
  Exposed water follows its drainage path. A channel open to the sea
  stays at the sea level. Cutting it off leaves finite water behind.
- `lf_cms_water_stats` reports the basin count and the balance in m³.
  Initial volume plus water received from the fixed sea should equal
  stored volume plus water returned to the sea and runoff through the
  lowest outlet on planets without a sea. The fixed sea itself lies
  outside this accounting.

W1 computes an equilibrium after each accepted edit batch. A spill
arrives downstream in that solve. The visible animation shows the change
in levels. W2 transports water over time. A buried tunnel still has
no effect on the surface lattice.

Undo restores terrain and redistributes the current water. It cannot
recover water already lost downstream. Renderer replacement retains the
snapshot. Changing sea level starts a new water state. A scene with a
water checkpoint restores its last accepted state.

Run the [water tests](../Sources/CLavaForgeCMS/tests/test_water_map.cpp)
from the repository root with a configured Meson build.

```sh
ninja -C build Sources/CLavaForgeCMS/cms_tests
build/Sources/CLavaForgeCMS/cms_tests --gtest_filter='CmsWater*'
```

## W2 CPU prototype

Build the engine, then start the editor in a compositor session with the
experimental solver enabled.

```sh
./build-debug.sh --product LavaForgeEngine
LAVA_FORGE_SURFACE_FLOW=1 LAVA_CLIENT=1 ./run-debug.sh LavaForge Examples/ForgeTerrain
```

Enable Ocean on the planet, unpause, and cut through a lake rim into a
lower valley. Make the breach several lattice intervals wide. Water
advances between neighbouring columns, even out of view. Pause stops
transport. An edit still updates the bed. The same environment variable
must reach the engine if launching it separately.

The prototype runs at **8× simulated time** by default. Set
`LAVA_FORGE_FLOW_SPEED=1` for real time or `LAVA_FORGE_FLOW_SPEED=32`
for a quick drainage test. The engine clamps the multiplier to 0.25–32.
Leave the solver tick at 50 ms. The multiplier changes the number of
steps per publication, so increasing speed preserves the integration
step. Actual speed depends on available worker and rendering time.

[SurfaceFlow](../Sources/CLavaForgeCMS/voxel/cms/surface_flow.cpp) uses
the original W1 lake volumes before applying terrain edits. The prototype
promotes all finite lakes to the surface solver once and retains their
volume and momentum between accepted snapshots. It never runs the W1
instantaneous spill calculation over a breach. Original ocean samples
still below sea level provide a fixed boundary. New channels exchange
water with them through open edges. The balance counts these exchanges.

- A sparse index of 16 × 16 tiles maps physical lattice vertices to
  columns. A newly wet column creates its neighbouring pipes on the next
  substep. Seam copies share the same column. Each pair of orthogonal
  neighbours shares one signed discharge in m³/s, including where U on
  one cube face meets V on another. The three edges at a cube corner are
  distinct. The solver uses the same spherical footprints as W1.
- Each 50 ms tick subdivides for small cell spacing. Accelerate the
  discharge by the free-surface height difference and apply drag.
  Limit the cross section to the water above the higher bed and cap
  its depth at one pipe length. Scale all outgoing transfers together
  against the volume at the beginning of the step. Apply the same
  transfer at both endpoints. Keep even sub-threshold residual water
  in the balance. Drag is 0.10 per second. The map omits films at or
  below 1 cm so a trace of runoff cannot hold four full quads above
  the downhill bed. It also skips projecting a corner across a slope
  if the flat quad would exaggerate its depth more than twentyfold.
  Both thresholds affect presentation only.
- `lf_cms_ground_flow` advances a copy of the accepted snapshot on the
  water worker. The engine targets five publications per second with
  up to 128 ticks per batch. It debits elapsed time only when accepting
  a snapshot. An idle map waits for the next terrain change.
- The prototype uses the resident W1 elevation lattice and rebuilds the
  entire atlas and flat lake mesh for each publication. Slopes can look
  stepped. The solver retains visited cells, and the complete terrain
  lattice must fit in memory. Dirty patch uploads, sloping surfaces,
  paging, retirement of quiet tiles and GPU acceleration remain open.

On a local level-4 `Refined.planet` run at sea level 0, the solver held
59,369 columns in 1,662 tiles including dry neighbours. After lowering
one bed sample in each large lake, copying the state and advancing four
ticks took 4–6 ms per batch. Generating the full atlas and mesh took
54–56 ms more on the CPU, excluding GPU upload. These are measurements
from one machine with the optimised Meson test objects. They make sparse
updates the next priority before enabling the prototype by default.

The [flow tests](../Sources/CLavaForgeCMS/tests/test_surface_flow.cpp)
run under the `CmsWater*` filter above. They cover a dry downstream tile,
a cube-face crossing, a stationary lake, a sealed coastal channel,
replaying the same ticks in different batches and an axial brush edit
that must only sample the face it intersects. A drainage regression checks
that a small lake wets the slope, the trail clears and the receiving pit
retains water without a volume loss.

## W3 CPU reference

[VolumeFlow](../Sources/CLavaForgeCMS/voxel/cms/volume_flow.cpp) is the
CPU reference for [volumetric flow](#volumetric-flow). Since W4 the
engine runs it for poured water only. Coupling it to reservoirs and
surface tiles is W5.
It takes any CMS density function, negative in rock, and a gravity field:
uniform, or radial toward a planet centre.

- Bricks of `8³` cells are keyed by integer brick coordinates and
  allocated on demand. A brick holding water allocates its 26 neighbours,
  so a front always has open faces to move into. Each brick caches the
  indices of its neighbours.
- Geometry is cut-cell. Eight sub-samples give each cell's open volume
  and four give each face's aperture, through a smooth step a quarter
  cell either side of the surface. Below 0.1 % open, a cell or face is
  rock.
- Each substep advects wet faces semi-Lagrangian, adds gravity and drag,
  then projects. Air drag is quadratic, g / v_t² per metre of speed
  (`Settings::terminalSpeed` v_t; the engine uses 20 m/s), so water
  falling down a deep shaft arrives near v_t as spray does. Without it a
  150 m fall reached the 60 m/s speed limit, and the CFL step put every
  awake brick through eight substeps a tick. Slow water barely feels it:
  at a tenth of v_t it is a hundredth of g. Pressure is solved by
  Jacobi-preconditioned conjugate
  gradients over liquid cells, warm-started from the last substep.
  Transport then moves each face's upwind share, scaling a donor's
  transfers so it never gives more than it holds. Every transfer leaves
  one cell exactly as it enters another. A cell holding more than its
  open volume asks the projection to push the excess out.
- The free surface comes from a height function. A cell is liquid when
  the water in its column, read up the grid axis nearest to "up", reaches
  past its centre. Air across a face sits at a ghost-fluid distance θ
  taken from that height and the face's upward component. Air beside or
  below the water is atmospheric at its own centre. A column that meets
  rock while full is pressurised.
- After projection, velocities extend two layers into air from the
  liquid, so water resting on the surface moves with it rather than
  sliding down it. Air cells pour into the room below them, and traces
  under a millionth of a cell drop through.
- `setDensity` re-samples the bricks in a box and keeps their water.
  Water in a cell that closes moves through the new rock to the nearest
  open cell, up to 16 cells away, or into `pending()`.
- `stats()` reports bricks, liquid cells, substeps, CG iterations, the
  worst relative residual and how often the 60 m/s safety limit applied.
  `added()` equals `stored() + pending()` to rounding.

Treat the rejected approaches as findings. Classifying each cell by its
own fraction made a smeared surface flicker. A ghost distance taken from
fractions along each face's own axis, or a floor on θ of 0.1, misplaced
a surface oblique to the grid. Leaving surface air ballistic let it
slide. Each of these kept a resting lake circulating at 0.2–1 m/s under
tilted gravity. Fixing the ghost pressure instead of scaling it with the
unknown made steps unstable at the gravity wave speed. Merging small cut
cells into the liquid let a nearly empty sliver blow up to 57 m/s.

The [tests](../Sources/CLavaForgeCMS/tests/test_volume_flow.cpp) run under
the `*CmsVolumeFlow*` filter at 0.25 m cells. Run them with gravity both
along the grid and tilted 36° off it.

- A U-pipe's arms lie in different bricks. Within 30 s they hold the
  same water to within 0.1 m³ aligned, or 0.25 m³ tilted.
- A pool on a 1.5 m slab leaves the cave beneath it exactly dry. Cut a
  shaft and over 80 % of the water reaches the cave within 17 s.
- Raising a floor under water displaces all of it upward.
- A tilted surface between grid walls and a level surface between tilted
  walls each come to rest.

Every test checks the volume balance to 1e-9 relative. An aligned pool
rests at about 1e-8 m/s. With tilted walls, cut cells keep trading traces
of water at around 2 cm/s RMS. Single sliver faces reach 0.5 m/s at the
default drag of 0.2 per second. The suite takes about 45 s with the
optimised Meson objects. Still open:
- trapped air;
- velocity momentum carried through edits;
- sleeping;
- a faster preconditioner;
- the smallest reliable tunnel width.

## W4 local surfaces and underwater queries

Start the editor with volumetric water enabled. The sculpt brush gains a
fourth operation, Water, which pours a ball of the brush's radius into
the volumetric solver. Pour above a cliff or a pit to make a waterfall.
Poured water counts as a source in the balance.

```sh
./build-debug.sh --product LavaForgeEngine
LAVA_FORGE_VOLUME_FLOW=1 LAVA_CLIENT=1 ./run-debug.sh LavaForge Examples/ForgeTerrain
```

- [`lf_cms_flood_*`](../Sources/CLavaForgeCMS/include/lava_forge_cms.h)
  wraps `VolumeFlow` over the volume's field at 0.5 m cells, falling
  toward the planet's centre. A step runs on its own thread and first
  follows the edit log, as `lf_cms_ground_follow` does. Edits, saves and
  new fields wait for a step in flight. A step never starts while a cut is
  meshing, and a view refresh that had to back off makes the next step
  wait for it, so a slow flood cannot starve the terrain's LOD.
- [Surface Nets](../Sources/CLavaForgeCMS/voxel/cms/volume_surface.cpp)
  meshes the half-full level of the liquid fraction over cell centres.
  Rock takes the fullest fraction of its nearest open neighbours, so
  water against a floor or a wall has no surface there. The free surface
  runs on into the rock, which hides it. `flood.frag` shades it as the
  lakes are shaded, facing along the mesh normal.
- A grid of liquid fractions, a byte per cell and four cells to an RGBA8
  texel, answers position queries. Ground marches its view ray through
  it and its column above, so only the water actually in between tints
  it. The grid covers at most 256 cells along each axis, around the eye
  when the water spreads wider.
- The water's far side is discarded unless the eye is in the water. The
  ground behind already carries that water's tint.
- A planet without a sea still gets the ocean's frame for this water
  (`LFOcean::no_sea`), with no sea or lakes drawn.

The lake and sea map now also queries by position. Its atlas gains a
last layer holding each cell's bed, the lowest ground at its corners.
Ground more than 4 m below the bed is under rock, so a sealed chamber
25 m under the sea floor stays dry. The margin covers ground between
the lattice's corners. Edited ground follows the column tops, as the
basins do. Chambers closer to the bed than the margin are still tinted.

Run the [tests](../Sources/CLavaForgeCMS/tests/test_volume_surface.cpp)
under `CmsVolumeSurface*:CmsFlood*`. They cover a pool's flat top with
no wall faces, a closed hanging block facing out, the grid's packing and
window, and a pour that settles in a pit and survives filling the pit
back in.

Still open in W4:
- Discrete pours fall as separate blobs rather than a sheet. Thin films
  under half full have no surface.
- A waterfall seen against the sky is only its reflection, with no foam
  or spray (W8).
- Nothing masks lake surfaces where 3D water owns the same water, since
  no handover exists before W5.

## W5 exchange with lakes

With `LAVA_FORGE_VOLUME_FLOW=1` and the ocean on, carving or filling where
water stands above the edit makes the volumetric solver simulate the
space around it. A cave dug under a lake stays dry. Open a shaft into
it and the lake drains through.

- `VolumeFlow::setReservoir` describes water standing outside the
  solver. For each cell centre it gives which body stands over it, how
  deep under its surface, and how far above its floor. An open cell above
  the floor and below the surface, with open space straight up to that
  surface, is a boundary cell. It holds the body's own water, not the
  solver's.
- Boundary cells are known pressure, hydrostatic for their depth, in the
  projection. Into air beside or below them they spill at that pressure:
  a lake under 2 m of head enters a shaft at Torricelli's 6.3 m/s. Water
  falling onto a body's surface lands in it. Inside a body, and up out of
  its surface, faces rest.
- After every substep each boundary cell returns to the body's level.
  The difference is traded with that body, by key. The balance becomes
  `added + exchanged = stored + pending`. Boundary water never halos, so a
  lake is not simulated brick by brick.
- Cells below the floor are the solver's, so a shaft through a lake bed
  costs the lake what fills it. The floor sits 4 m under W1's bed, the
  lowest lattice corner, as the shaders' water test does. Cut cells along
  a bed reach below it. Taking them for the solver's let one shaft grow
  the solver across a whole crater floor.
- [`lf_cms_flood_set_water`](../Sources/CLavaForgeCMS/include/lava_forge_cms.h)
  hands the flood a copy of W1's settled levels and beds, keyed by map
  cell. `lf_cms_flood_exchange` reports each step's trade.
  `lf_cms_water_exchange` moves it into the basin over that cell, drawn
  from its pool, or into the sea as ocean in or out.
  `WaterState::volumetric` carries the net across solves, and `error()`
  counts it.
- The engine applies the trade to the last accepted snapshot whenever no
  solve is reading it. It solves again at most every 2 s while water
  moves. The new levels then reach the flood.

Two fixes in the solver came out of this. A planet's density is a
height difference over a Lipschitz bound, not metres. Cut cells read it
as metres and opened a sheet of rock about 2 m deep under every surface.
Each cell now rescales its samples by the field's gradient. Also, air is
vented, so a liquid cell at least half open with no air beside it asks
for the water it lacks. Otherwise the last air under a cave's roof stayed
forever.

Run the [solver tests](../Sources/CLavaForgeCMS/tests/test_volume_exchange.cpp)
under `CmsVolumeExchange*`.

- A sealed cave under a lake stays exactly dry.
- A shaft fills the cave from a lake at a fixed level.
- A finite lake loses what the cave gains, to 1e-9 m³. With the shaft
  plugged, the balance holds while the lake rises and falls over
  boundary cells.
- Water poured above a lake joins it.

`CmsWaterExchange*` runs the same exchange end to end through the C API,
on the 1 km test planet's crater lake, 140 m deep under radial gravity.
The cave fills, the lake loses that much, and a fresh W1 solve keeps
`volumetric` and an error under 1e-6 m³. In the editor, a 66 m deep lake
on ForgeTerrain filled a cave 6 m in radius through a 1.5 m shaft with
968 m³. It came to rest within seconds, its error at 1e-11 m³.

### Surface flow

With `LAVA_FORGE_SURFACE_FLOW=1` as well, W2's cells own the lakes and
the solver trades with them the same way. The flood's reservoirs are W2's
published map, and `lf_cms_water_exchange` takes the ground the next
surface job reads.

- `SurfaceFlow::exchange` draws from the cells at a map cell's corners, in
  proportion to what they hold. A sea corner trades with the ocean,
  whether or not W2 has woken a cell there. A deposit lands on the
  lowest corner, made on dry ground if needed, and starts the flow.
  `volumetric()` enters W2's budget.
- Water resting on open ground leaves the solver for W2. That means rock
  below it, 32 m of open space above, and no standing water over it. A
  stream out of a tunnel mouth then runs on as surface flow, instead of
  a film the solver follows down a valley. Water in a shaft under a lake
  stays, or the shaft would hand back what it drains.
- W2 publishes several times a second. Only bricks over map cells whose
  level or bed changed are classified again.

`CmsWaterFlow.ExchangeWithTheVolumetricSolverKeepsTheBudget` and
`CmsVolumeExchange.RestingWaterUnderTheSkyRunsOffToTheSurface` cover
these. The crater test runs once with each owner. In the editor, 64.6 m³
poured on a mountain slope with both flags passed 62.2 m³ to surface
flow within seconds, with nothing lost. Spread over a 32 m surface cell
it is a few centimetres deep, too thin for W2's map to draw.

Still open in W5:
- The lake's surface is redrawn only after its next solve, so it lags
  the trade by up to a few seconds. A basin drained past empty before
  that solve shows its shortfall in `error()`.
- Ground dipping more than 4 m under W1's bed between lattice corners is
  filled by the solver from the lake, exactly but at a cost.

## W6 Vulkan acceleration

W6 starts on the CPU. A profile of the reference showed the pressure
solve was cheap: 0.7 s of 26 s across the solver tests. Most of the
time went to passes over every face of every allocated brick, most of
them dry halo:

| Pass | Time |
|---|---:|
| Extrapolation and reservoir faces | 15 s |
| Advection | 5 s |
| Correction | 3 s |

The GPU port will be organised around the same active lists, so the CPU
reference now uses them too.

- Each substep's `gather()` lists the cells holding the solver's own
  water, then the faces they touch. It adds the reservoir faces that can
  spill into open space, rebuilt only when classification changes.
  Advection, projection, extrapolation, the speed limit, transport,
  settling, boundary exchange and runoff visit those alone.
- A face leaving the list comes to rest, so every face outside it stays
  at zero. Advection reads zero there, as it did.
- Marks stamped per pass replace per-pass clears of whole arrays.

| Test | Before | After |
|---|---:|---:|
| Tilted U-pipe | 14.1 s | 1.4 s |
| Tilted sealed cave | 16.4 s | 2.9 s |
| Crater lake drain | 8.0 s | 1.1 s |

Reordered sums exposed a flaw in W5's air-pocket rule. A surface smeared
over two cells read as a pocket and sucked the upper cell down at 70 m/s.
A pocket now also needs rock above its column of liquid (`roofed()`).

### The port

[`GpuVolumeFlow`](../Sources/CLavaForgeCMS/voxel/cms/gpu_volume_flow.hpp)
runs the substeps on a dedicated lower-priority Vulkan compute queue
allocated by [`CLavaForgeRender`](../Sources/CLavaForgeRender/gpu.cpp)
(a separate async compute family when available, else a second queue in the
graphics family) so heavy flood submissions never contend with the
renderer's graphics queue or `queueMutex`. Set
`LAVA_FORGE_VOLUME_FLOW_CPU=1` to run the CPU reference instead,
`LAVA_FORGE_VOLUME_FLOW_SPACING=<m>` to override the default `1.0 m` cell
spacing (`0.25…4.0`), and `LAVA_FORGE_VOLUME_FLOW_CUBES=1` (`=2` with
reservoir boundary cells) to render wet cells as inset debug cubes.
`LAVA_FORGE_VOLUME_FLOW_LEVELS=<1…3>` turns on the
[adaptive grid](#adaptive-volumetric-grid), and
`LAVA_FORGE_VOLUME_FLOW_BRICK_BUDGET=<n>` coarsens as far as grading
allows past `n` bricks.

The worker keeps water, velocities and pressure on the device across
ticks. The CPU owns brick topology, reservoir classification and edits.
Each tick uploads changed bricks and submits one command buffer per
substep so graphics frames can interleave. W6.6 below describes the
summary sent back to the worker.

- [`volume_flow.comp`](../Sources/CLavaForgeCMS/shaders/volume_flow.comp)
  holds every pass. Each pass uses the same packed `activeBricks[]`
  indirection buffer (open bricks holding solver water, velocity, or
  reservoir spill faces plus a 1–2 brick open halo; dry/solid bricks
  outside the halo are skipped).
- Water is a whole number of 2⁻²⁴ m³ on the device, and on the CPU through
  `Settings::quantum`. Transport and settling are gathers: each cell
  computes every face's amount exactly as its neighbour does, so a
  transfer leaves one cell as it enters the other. The GPU's books balance
  exactly, not to rounding.
- Advection reads the previous velocities from `u` and writes `advected`.
  Pressure correction writes back to `u`. Transport writes `waterNext`,
  then settling reads that snapshot and writes back to `water`. Exchange
  and readback always see the same buffer bindings. This removes three
  copy dispatches and their barriers per substep.
- The CPU and GPU pressure rows correct overfill at up to 2.5 per
  second and trapped air under a roof at up to 1.25 per second. Scaling
  these rates by the inverse substep length made deep, full columns
  oscillate harder as CFL shortened the step. The correction time now
  has a 0.2 s floor. `CmsVolumeGpu.DeepTunnelStaysCalmAfterFilling`
  checks the bulk speed and safety limiter after a tilted, lake-fed
  tunnel fills with roughly 40,000 m³.
- **2-level Galerkin Multigrid pressure solve.** Replaced the initial
  Jacobi-preconditioned CG solve (which required 5 dispatches + 2 global
  reductions per iteration, up to 2,000 dispatches/substep) with a 2-level
  Galerkin Multigrid V-cycle:
  - Fine level (`8³` cells/brick): Red-Black SOR smoother (`P_SOR`, 4 pre
    + 4 post sweeps, pure Gauss-Seidel `ω = 1` on the first and last
    sweeps to damp boundary overshoot, `ω = 1.6` in between).
  - Coarse level (`2³` cells/brick, 64× fewer cells): exact
    piecewise-constant Galerkin `R A P` restriction, 24 coarse Red-Black
    SOR sweeps (`P_MG_COARSE`), and prolongation (`P_MG_PROLONG`).
  - Assembly stores six liquid neighbour bits in `solve.w`. Smoothing,
    restriction and residual measurement reuse this stencil until the
    next classification. Off-brick faces use the brick neighbour table.
  - Restriction uses one 4×4×4 group per coarse cell. Devices with
    compute subgroup arithmetic sum each subgroup's contributions and
    combine the partial sums after one barrier. Other devices use a
    shared-memory tree. Both paths keep water transport in fixed point.
  - Both smoothers compute x from y, z and the requested colour. Fine
    SOR uses one 4×8×8 group per brick. Coarse SOR packs 16 bricks into
    64 lanes and checks the final partial group before reading the list.
    All remaining passes use one 8×8×8 group per brick.
  - The first substep after GPU attachment, a pour, terrain resampling
    or a change in reservoir membership or depth runs 8 V-cycles. Uploading
    new dry neighbours, growing buffers and ordinary runoff preserve the
    warm pressure budget of 4 cycles.
  - After two converged ticks with no speed limiting, a tick with unchanged
    substep duration can use 2 cycles. A failed check restores 4 on the next
    tick. The iteration counter reports actual fine sweeps across all ticks.
  - Once per tick, `P_MEASURE` evaluates the last substep's pressure system
    using the same stencil as SOR. The largest absolute row error must be
    below `1e-3 * spacing` and its ratio to the largest absolute right-hand
    side below `1e-4` (denominator floor `1e-12`). These are scheduling
    thresholds. The reported GPU residual is the worst of the sampled
    ratios over an advance, not a guarantee for every substep.
- Uploads reset anchor flags. The first substep after an upload still runs
  8 anchor passes and subsequent substeps run 2. Each pass relaxes the
  distance across its whole brick in shared memory (up to 24 Jacobi
  sweeps, stopping once nothing changes), so the anchor crosses at least
  a brick per pass. At one cell per pass, liquid deeper than 8 cells was
  solved as sealed on the first substep: the regularization pulled its
  pressure toward zero and a 36 m tank fell at 1 m/s for about a second.
  Bodies that never reach air or a reservoir are solved as sealed.
- A cold start seeds the pressure of uploaded cells that have none
  (`VolumeFlow::seedPressure`): hydrostatic below the surface for water
  whose column stands on rock, and zero for water with air below it, which
  is falling. Columns follow the axis nearest to gravity and each cell is
  walked once. With both changes a 36 m tank's first tick moves 3 mm/s
  instead of 0.4 m/s (`CmsVolumeLevelsGpu.ADeepTankStartsAtRest`).
- The same measurement pass finds the fastest face with water in its
  upstream cell after reservoir exchange. Even a single quantum counts.
  These three maxima travel with the speed-limit counter in the first
  16 bytes of the tick summary. The next tick uses that speed for CFL subdivision.
  Each substep still limits transport to one cell. Backtraces through dry
  extrapolated velocities stay inside the one-brick sampling halo.

[`CmsVolumeGpu*`](../Sources/CLavaForgeCMS/tests/test_volume_gpu.cpp)
runs each check on both solvers:

- A pool stays at rest.
- The U-pipe's arms agree with the reference within 0.15 m³.
- A falling block lands as on the reference.
- A shaft drains a fixed-level lake within 5 % of the reference.

`CmsWaterExchange*/BasinsOnGpu` repeats the crater drain through the C
API on the GPU.

`CmsVolumeGpu.BenchmarkByActiveCells` at 0.25 m cells (RTX 3060 Laptop,
historical measurements before the 4-cycle solver and compact workgroups):

| Wet cells | Bricks | CPU | GPU (Jacobi CG) | GPU (2-level MG + packed readback) |
|---:|---:|---:|---:|---:|
| 1,024 | 48 | 4.6 ms | 17.2 ms | **2.9 ms** |
| 4,096 | 108 | 21.0 ms | 23.5 ms | **3.1 ms** |
| 16,384 | 270 | 98.6 ms | 31.9 ms | **10.3 ms** |
| 65,536 | 810 | 456.3 ms | 49.5 ms | **12.3 ms** |

### Real-time editor integration & problem-solving notes

Profiling large CSG carves near lakes and 22 m water pours with Tracy
(`LAVA_TRACY=1`) uncovered and resolved six distinct bottlenecks:

1. **12 s main-thread sculpt hangs (`CMS wait flood`):** Carves near a
   lake activated the full 3D bounding cube of the brush (up to ~6,859
   bricks at 0.5 m spacing), sampled every brick twice (`activate` then
   `setDensity`), and ran single-threaded. Fixed by filtering
   `VolumeFlow::activate` to the reservoir band + 1-brick neighbour shell,
   running `setDensity` before `activate`, skipping the 12 face
   sub-samples in solid cells (`open == 0`), and parallelizing brick
   sampling, classification, Surface Nets (`volumeSurface`), debug cubes
   (`volumeCubes`), and 3D grid packing (`volumeGrid`) over Taskflow
   (`cms::parallelFor`).
2. **741 ms `vkQueueSubmit` stalls & unsynchronized `vkDeviceWaitIdle`:**
   `GpuVolumeFlow` originally shared the renderer's graphics queue,
   called `vkDeviceWaitIdle` from the flood thread during `reserve()`,
   and packed all substeps into one giant command buffer. Fixed by
   allocating a dedicated async compute queue in `CLavaForgeRender`,
   splitting submissions to one command buffer per substep, and removing
   unsynchronized `vkDeviceWaitIdle` calls.
3. **169 ms `Engine: publish flood` stalls:** Every flood publication called
   synchronous `lf_renderer_create_mesh` (which built an unnecessary RT
   BLAS and waited on `vkWaitForFences`), synchronous
   `lf_renderer_create_texture_rgba8`, and `TextureStore::remove` (which
   called `gpu.waitForDevice()`). Fixed by adding
   `lf_renderer_create_raster_mesh` (no BLAS), using async mesh batches
   for flood and lake uploads, and adding deferred fence-retired uploads
   and removals to `TextureStore`.
4. **Infinite lake fill/refill loop & idle GPU drain:** Trace boundary
   exchange (`flood.moved > 0`) re-triggered a ~500 ms `settleWater`
   basin rebuild every 2 s, which re-woke the flood. Raised the lake
   re-solve threshold to `1.0 m³`, added sleep-when-settled in
   `Engine.swift` (`max_speed < 0.5 m/s`, `|Δexchanged| < 0.05 m³`,
   `|Δstored| < 0.05 m³` for 15 steps), and throttled slow steps to 1
   tick so backlogs cannot compound.
5. **15 FPS when viewing large water blobs (`Pass 1: Opaque & Wax`):**
   `floodPath()` in `water.glsl` marched up to 96 + 64 steps per terrain
   pixel using 8-fetch manual trilinear `floodAt()` (`nonuniformEXT`
   inside the loop) — up to 1,280 texture fetches per pixel. Replaced
   with a single jittered `texelFetch` per cell-sized step (at most 32
   steps) and dropped `nonuniformEXT` on the uniform texture index (~20×
   fewer fetches per pixel).
6. **Static/dynamic water boundary seam:** `volumeGrid()` previously
   omitted reservoir boundary cells while `voxel_body.glsl` applied
   `underOcean()` and `floodPath()` as two separate `throughWater()`
   passes, causing a brightness step and double-tinting band across
   `bed - kBedMargin`. `volumeGrid()` now includes reservoir boundary
   cells inside the active wet box, and `voxel_body.glsl` merges standing
   and volumetric water into a single `throughWater(lit, max(lakeDepth,
   fAbove), max(lakePath, fPath), ...)` pass while keeping dry caves
   under lakes completely dry.

### W6.5 — GPU flood surface and optical grid

With a shared graphics device, the worker runs three compute passes after
the last substep and any CPU runoff adjustments. Each workgroup owns one
8³ brick. The passes reuse solver scratch until the next tick.

1. Pack raw fill fractions into the camera-cropped RGBA grid, four cells
   per texel, including reservoirs. Extend the mesh field into rock using
   face, edge and corner neighbours in that order.
2. Generate one Surface Nets vertex per crossing cube of sample centres.
   The minimum corner owns the vertex, so adjacent bricks share its ID.
3. Emit two triangles per crossing edge with outward winding. Skip faces
   owned by a standing reservoir. Atomic allocation makes vertex and
   triangle order variable. Interpolation uses single precision.
   At the sparse boundary, an allocated neighbour emits crossing edges
   owned by virtual air and reconstructs missing vertices on demand.

One device-local buffer holds the indexed indirect command, counters,
vertices, indices and grid. The worker reads back a 32-byte header to
check capacity. On overflow it grows the budget
for the next tick and publishes the CPU result for this one. Device size
limits, debug cubes and CPU-only callers also use the CPU extractor.

Graphics waits on a semaphore before copying the grid into the sampled
texture and drawing directly from the buffer. Mesh retirement keeps the
buffer alive through the last frame that references it. The periodic
engine log reports `GPU, indirect` when this path is active.

A local 100-tick comparison on the same falling sphere (22 m radius,
1 m cells, 436–1,232 bricks at the first and last ticks) averaged
**2.32 ms GPU vs 3.19 ms CPU** for mesh and grid generation. All 100
ticks used GPU extraction. This includes GPU allocation and the header
wait, and excludes simulation, CPU mesh conversion, renderer uploads
and drawing. The seam test compares grid bytes, index count, surface
height, normals and winding against a level pool across brick boundaries.

### W6.6 — GPU-resident simulation state

The engine gives each flood exclusive use of its GPU solver. An 8×8
workgroup reduces the eight Z layers of each active brick after the last
substep. The normal transfer is **28 bytes per tick plus 88 bytes per
active brick**, down from 16 bytes plus 14,336 bytes per active brick.
The tick header includes eight bytes for W7 dispersion. The separate
indirect draw header remains 32 bytes per publication.

- Six words per brick give the exact water total, wet cell count, motion
  flag, maximum wet donor speed and mass-weighted squared speed. Two
  words with explicit carry hold the total in 2⁻²⁴ m³ units. The CPU uses
  these summaries to expand halos, select active bricks, choose surface
  candidates and report mass and speeds. RMS uses single-precision
  partial sums.
- When uploading geometry, the CPU identifies open ground with sky
  above it and records the receiving surface cell. After measuring the
  CFL speed, the GPU removes runoff once per tick. Runoff and reservoir
  exchange share a signed list of cell IDs and amounts with capacity
  for eight transfers per active brick on average. If it overflows,
  the worker reads just the exchange field and accounts for it once.
- Growing the allocation copies persistent buffers on the GPU. A new
  neighbour can change a brick's topology while its CPU water is stale.
  Such uploads skip water, velocity and pressure.
- Changing reservoir levels downloads only resident bricks needing
  reclassification. Pours, terrain edits, CPU mesh or grid fallback,
  cell queries and device switches request a CPU snapshot. The worker
  coalesces adjacent brick ranges and grows host readback storage on
  demand. Standalone callers can retain an eager CPU mirror by using
  the default `useGpu(device)` mode.

Local RTX 3060 Laptop measurements with `CmsVolumeGpu.BenchmarkByActiveCells`
at 0.25 m spacing, two warmup ticks followed by 20 timed ticks. Times
cover simulation alone. Small cases varied between runs.

| Wet cells | W6.5 ms/tick | W6.6 ms/tick | W6.6 KiB/tick | Substeps | Fine sweeps |
|---:|---:|---:|---:|---:|---:|
| 1,024 | 6.5 | 5.2 | 0.7 | 57 | 1,552 |
| 4,096 | 5.3 | 5.6 | 2.8 | 56 | 1,648 |
| 16,384 | 11.4 | 12.4 | 9.3 | 56 | 1,744 |
| 65,536 | 17.9 | 14.8 | 29.6 | 56 | 1,648 |

The 22 m falling sphere at 1 m spacing averaged **19.46 → 10.40 ms
per tick** across two runs of 100 ticks per revision. This includes
simulation (12.64 → 8.51 ms), GPU surface generation (2.48 → 1.89 ms)
and CPU balance and speed queries (4.35 → 0.002 ms). It excludes rendering.
Both versions took 221 substeps per run and ended at 1,232 bricks with
exact volume balance. Fine sweeps changed from 6,688 to 6,736. The
adaptive solve and floating-point speed measurements can differ slightly.

Device storage remains above the proposed 32 bytes per cell. The solver
reserves about 129 bytes per cell including scratch, plus the published
mesh and optical grid. CPU brick arrays still reserve space for snapshots.

## Extending the water map

Keep the geometry edit log and field epoch used by
[`lf_cms_ground_follow`](../Sources/CLavaForgeCMS/lava_forge_cms.cpp).
Give the simulation its own cursor over the original 3D edit bounds,
including undo. Today's column-top comparison can miss a tunnel entirely.
Wake intersecting water and inspect adjacent openings even when every
column top is unchanged. Ignore paint-only edits. Sample the composed
[`BrickField`](../Sources/CLavaForgeCMS/voxel/cms/field.hpp) under its
existing access rules and pass immutable geometry updates to the worker.
Both CMS and Dual Contouring should give the same fluid boundaries.

## Reservoirs and outlets

Store each settled lake's volume in double precision, together with a
monotone capacity curve giving volume below each elevation. Invert the
curve to recover the current surface elevation. Exclude space owned by
active tiles and bricks. Recompute affected portions when terrain changes.

An outlet records which regions it connects, the height and open area
of its entrance, and the discharge through it. Surface flow begins when
the lake rises above a spill point. A submerged tunnel can drain a lake
well below that point. Keep the 3D solver responsible for a new tunnel
until its connectivity and pressure response are known.

When a dam splits a basin, assign the existing water on each side using
the old wetted geometry. When basins connect, let them exchange water
through the opening. Merge them only once they settle at a common level.
This preserves the time it takes to drain through a narrow passage.

Treat the ocean as a fixed-level boundary initially. Record every cubic
metre it supplies or receives. Only a connected opening can admit seawater
into a newly excavated cavity. The sea-level control changes this boundary
and wakes affected shores.

## Surface flow

Extract the water and flux passes from the CPU
[erosion solver](../Sources/CLavaForgeCMS/voxel/cms/erosion_tile.cpp)
and its [Vulkan counterpart](../Sources/CLavaForgeCMS/shaders/erosion_tile.comp).
Start with their virtual-pipe model. Keep the terrain fixed and disable
the baker's rain, evaporation, sediment exchange and imposed inflows.

Use the difference in free-surface elevation to accelerate flow. Carry
discharge forward between steps so water has momentum. Limit total outflow
to the volume available upstream. Update each cell using its local area.

```text
volume       = depth × area
volume_next  = volume + dt × (sum_incoming_discharge − sum_outgoing_discharge)
depth_next   = volume_next / area
```

The baker lets water drain off a tile. At runtime each shared edge has one
signed discharge, including across cube faces. Map edge orientation and
tangent directions through the seam. Wake a dry neighbour before the
front crosses it. If its terrain page is still loading, retain the water
upstream and defer the exchange. A missing page must never drain a river.

Promote a region to 3D where a single free surface fails, for example at
a shaft, a waterfall lip or two vertically separated channels. Use the
actual terrain near narrow cuts. A 15 m surface cell can hide a 1 m trench.

## Volumetric flow

Use a sparse staggered grid (MAC) with volume-of-fluid transport (VOF).
The [MAC formulation](https://basilisk.fr/src/navier-stokes/mac.h) places
pressure at cell centres and normal velocities on faces.
[Geometric VOF transport](https://basilisk.fr/src/vof.h) tracks how much
liquid crosses each face while keeping a sharp water-air interface.

Use planet-local Cartesian coordinates and `8³` cells per brick. Align
bricks to the terrain lattice, with independent allocation and resolution.
Start with uniform spacing in each connected active region. Address bricks
by stable spatial coordinates and spacing, independent of render chunk IDs.

| Quantity | Location | Lifetime |
|---|---|---|
| Fraction of open space filled by liquid | Cell centre | Persistent |
| Normal velocity | One owner per shared face | Persistent while moving |
| Open volume and open area | Cell and face | Derived from terrain, cached |
| Pressure, divergence and transport buffers | Solver workspace | Rebuilt as needed |

Cell water volume is the liquid fraction times the open volume. A rock
wall closes faces to flow. Newly excavated space starts empty. Adding rock
displaces existing water into connected open space. If an edit seals a
completely full chamber with nowhere to displace the water, preserve the
excess explicitly until the editor's policy for such edits is settled.

### One substep

1. Refresh dirty geometry and neighbour data. Include a halo around the
   wet front so flow can enter previously dry bricks.
2. Advect velocity and apply gravity toward the planet centre. Use
   `-g * normalize(p)` for planet-local position `p` near the surface.
3. Solve pressure across connected liquid cells, including brick seams.
   Enforce zero normal flow through stationary rock, atmospheric pressure
   at exposed water and hydrostatic pressure at reservoir boundaries.
4. Correct face velocities to remove divergence. Record the residual.
5. Transport liquid with those velocities. Use one bounded volume transfer
   per face and update both cells. Choose substeps from speed, cell size
   and open capacity so a thin cut cell cannot empty beyond its contents.
6. Wake newly reached regions, evaluate sleep criteria and publish dirty
   surfaces at the end of a complete tick.

A U-shaped pipe is the first pressure test. Water must rise in the far
arm and settle at equal levels under equal air pressure. Initially treat
air as vented. Trapped air pockets, compressibility and cavitation are
outside the first solver.

Forge's existing [wax solver](../Sources/CLavaForgeRender/volumes.cpp)
provides compute and surface extraction examples. Its particle density
constraint, bottle walls and thermal forces are specific to the lamp.
Build a CPU water reference before porting the expensive passes to Vulkan.

## Exchange between solvers

At each shared boundary, agree on orientation, opening area and a common
time interval. Exchange water height or pressure and normal velocity.
Choose one solver to compute the signed discharge. Integrate it over its
substeps, limit the transfer by available water and receiving capacity,
then apply equal and opposite volume changes. Carry the corresponding
momentum into the receiving solver. A coarse edge receives the sum of
the transfers on the fine faces covering it.

For example, a tunnel carrying 3 m³/s for 0.2 s takes 0.6 m³ from the
lake. If 0.4 m³ exits into the valley during that interval, the tunnel
holds an extra 0.2 m³. The downstream solver must receive only the 0.4 m³
that actually reached the exit.

Change ownership at tick boundaries. To promote a patch, measure its
water, remove that capacity and volume from its old owner, and initialise
the new cells with the same volume and compatible velocities. Fill only
connected open space. A sealed cave under a lake stays dry. Reverse the
transfer when the patch settles and the simpler representation can
preserve its topology. Keep separate pools under the same roof distinct.

Track the following balance in double precision after every tick and
across save boundaries. Count sleeping and paged-out water under its owner.

```text
expected = initial finite volume + net ocean inflow + sources − sinks
held     = reservoirs + surface tiles + 3D bricks + pending displacement
error    = held − expected
```

Report absolute and relative error, pressure residual, active cells,
substeps and solve time. Test small local exchanges separately so an
error in a cave cannot disappear into a planet-wide relative tolerance.

## Scheduling and storage

Run a fixed simulation clock per planet, independently of viewport
refresh. The engine queues edits and consumes complete snapshots tagged
with field epoch and simulation tick. Discard obsolete publications after
field replacement. Keep simulation state separate from renderer resources
so changing the view or recreating the device cannot reset a flood.

Dry regions need no liquid payload. Active regions include moving water
and its neighbours. Sleep a region after sustained low velocity and low
boundary exchange, then wake it on edits, inflow or changes in neighbouring
pressure. A motionless full pipe can still transmit pressure. Retain its
connection when simplifying it, or keep it in the pressure solve.

At 16,384 m half-extent and brick depth 13 the terrain's finest cell is
0.5 m. A dense grid would contain 65,536³ cells and consume 4 PiB at
16 bytes per cell. The following estimates assume 32 bytes per active
cell and exclude halos, additional solver buffers, indexes and meshes.

| Active bricks | Cells | Raw storage |
|---:|---:|---:|
| 1,000 | 512,000 | 15.6 MiB |
| 5,000 | 2,560,000 | 78.1 MiB |
| 10,000 | 5,120,000 | 156.3 MiB |
| 50,000 | 25,600,000 | 781.3 MiB |

Budget active simulation separately from terrain residency. Coarsen
distant surface flow conservatively when necessary. If the work still
exceeds budget, expose simulation lag and carry time forward. Never
evict moving water as though it had settled.

## W7 Sleeping, paging and coordinated saves

### Moving films on slopes

Use **Engine → Water Aging** to toggle cleanup during a flood.
The setting applies to all floods starting with the next simulation
batch. Turning it off clears age as water advances and preserves the
volume still present. The switch lasts for the engine session, including
scene reloads. Sleeping floods pick it up on wake. The agent command
`set_water_aging` accepts a boolean `enabled` and `get_settings` returns
`water_aging`.

Forge gives shallow moving water three simulated seconds before it
starts fading. Set `LAVA_FORGE_FILM_SECONDS` to change the grace period,
or to `0` to start with aging off. Enabling it then uses three seconds.
Standalone solvers default to zero.
The clock follows water through transport and settling. Incoming amounts
mix by volume. Full cut cells preserve that history, so crossing a ridge
doesn’t restart the clock. Slow water loses age. Reservoirs, stationary
pools and cells at least half full do not disperse.

Only films near exposed ground can fade. A cut cell or a cell with
rock 1.5 cell widths down must have clear sky along the local up
direction for 32 m. Where a planet water map exists, the solver also
protects water below the mapped bed margin and under standing water.
This keeps thin streams flowing through tunnels and down shafts.
Terrain edits invalidate nearby sky probes, including in adjacent bricks.
The GPU reads the result from the existing boundary target word.

Eligible films lose
a fraction proportional to elapsed simulation time and clear after one
further second of motion. This is an artistic sink.

The GPU carries age in the fourth velocity component. A two-word
fixed-point counter records the exact amount removed. The editor logs
`dispersed` separately from the trade with lakes. The local balance is

```text
added + exchanged = stored + pending + dispersed
```

In `CmsVolumeGpu.DownhillFilmReleasesItsTrail`, a 280 m³ pour travels
down a 0.6 gradient at 1 m cell spacing. After eight simulated seconds
the conservative run held 1,780 wet cells in 262 bricks. The default
run held 87 wet cells in 143 bricks, with 0.354 m³ remaining and
279.646 m³ dispersed. The test checks exact balance on every tick.
`CmsVolumeGpu.CoveredSlopeFeedsDistantSump` puts a roof over the same
gradient and runs with the engine’s default drag for 20 simulated seconds.
The stream reaches the far end of the tunnel with zero dispersion.

### Residency and wakeup

Every 40 completed flood batches, domains of at least 64 bricks check
whether at least a fifth of the bricks lie outside wet and reservoir
bricks and their complete neighbour halos. If so the worker compacts
brick IDs, repairs neighbour and face references and releases device
storage for a smaller allocation at the next step. CPU brick storage
grows in blocks. Transfers for CPU snapshots use batches of at most
1,024 bricks (12 MiB).

The normal sleep path requires 15 calm publications. A large pool can
also settle when small lake exchanges keep reversing direction. Over
60 consecutive intervals, RMS speed must stay below 0.08 m/s and peak
speed below 4 m/s. Stored and exchanged volumes must stay within 0.05%
of the initial pool volume (at most 20 m³), end within 0.75 m³ of their
starting values and show both directions of exchange. Active dispersion
or displacement resets this check.

On sleep the worker writes compressed brick pages to an unlinked
temporary file and releases CPU and GPU solver storage.
The renderer keeps the last mesh and optical grid. A pour, terrain edit
or lake change wakes the flood. The worker restores the domain and
rebuilds geometry and pressure. This whole-flood sleep pages everything
out. Within an awake flood, [islands](#islands) sleep one body of water
at a time. Surface-flow tiles are paged in the save file but remain
resident during simulation.

### Islands

On the GPU, each tick joins the bricks that hold water or reservoir
cells into islands: union-find over their 26 neighbours, and across
level changes. A physics engine sleeps its rigid-body islands the same
way. An island is calm in a tick when its peak speed is under 0.1 m/s,
its RMS speed under 0.02 m/s, and its volume within 1e-5 of itself. The
volume test allows 64 quanta besides. These are
`Settings::islandPeak`, `islandRms` and `islandDrift`. After
`islandTicks` calm ticks in a row it falls asleep: its bricks leave the
active list. Their state stays on the GPU, and their water still counts
in the stored volume and the wet cells, as their last summary had it.
The engine uses 20 ticks, a second. The CPU reference never sleeps an
island.

An island wakes when any brick of it is uploaded again: a pour, an edit
or a regrid. It also wakes when an awake island's halo would take in
one of its bricks. The halo is as far as awake water reaches in a tick,
so sleeping water never borders moving water. Idle bricks' outflow and
drop are zeroed each tick, so an idle neighbour neither sends nor takes
water. A calm lake therefore sleeps while a pour runs elsewhere, and
water running toward it wakes it before it arrives. The tests compare
that against the same run with islands off. When every island sleeps,
nothing is dispatched. The whole-flood sleep above then sees a still
flood and pages it out.

### Save and recovery

| File | Role |
|---|---|
| `.planet` | Shared baked elevation and erosion channels |
| `.procedural` | Shared generation rules, including caves |
| `.cms` | Authored terrain edits and source identity |
| `.water` | Water pages and immutable checkpoint directories |

The scene records `file`, `waterFile` and `waterEnd` together. A paired
save writes a new terrain file, waits for the current flood worker and
captures the accepted lake snapshot. The worker’s unpolled exchange
or the engine’s queued trades travel with the save, along with pending
pours and activations. An in-flight surface solve is speculative until
the engine accepts its result.

[`WaterPages`](../Sources/CLavaForgeCMS/voxel/cms/water_pages.cpp)
stores a page per basin, surface tile and populated 3D brick. Dry halo
keys preserve allocation order. Payloads use Zstd when smaller than raw
and XXH3 checksums over stored bytes. Each 40-byte directory entry gives
the kind, spatial key, sizes, checksum and offset. The 32-byte footer
binds the directory to a digest of the exact terrain file. The engine
reuses identical pages, appends changed pages and the new directory,
syncs the file, then atomically replaces the scene JSON. A torn append
cannot invalidate an earlier scene’s offset. Old terrain generations
and obsolete water pages are retained. Automatic compaction is pending.

Load checks terrain sources, file digests, page checksums, lattice,
sea level, surface solver, spacing, film lifetime and solver precision
before replacing the scene. Use the same simulation settings on reload.
The first publication rebuilds the water surface without advancing time,
including when paused. Pressure is rebuilt, so continued motion can
differ slightly from an uninterrupted solve. Hybrid water keeps its
motion, and its pipes come back with it: the water in tanks by node ID,
and each turbine's flow and head by edge ID. They wait in the flood
until the engine sends the pipe graph, and stay in memory when the
flood is paged out. Scenes without a checkpoint
retain the original Priority-Flood initialization.

## Adaptive volumetric grid

**Proposed.** Bricks are sparse, but each holds 8³ cells at one spacing.
A 104 m ball at 1 m spacing is 13,091 bricks and 2.27 M wet cells. A
GPU tick takes 0.6 s against a 50 ms budget. The water owns no octree.
The octree belongs to the terrain field.

Give each brick a level. A level-L brick holds 8³ cells of spacing
h·2^L, so the bricks form an octree on the terrain-aligned lattice, as
[volumetric flow](#volumetric-flow) anticipates. Key bricks by level and
position. Face neighbours differ by at most one level (2:1 grading), so
a coarse face meets at most four fine faces.

| Brick | Level |
|---|---|
| Free surface, wet front and one brick of margin | 0 |
| Cut cells against rock | 0 |
| Reservoir boundary, runoff and film cells | 0 |
| Recent edit or pour | 0 |
| Entirely full and open, surface at least one fine brick away | May coarsen |

Coarsening needs the condition to hold for several ticks. Refinement is
eager. The margin is one brick plus the distance the fastest donor can
carry water in a tick, so a brick refines before the surface reaches it.
The margin is a setting. Compare a fixed margin against the velocity
term on a falling ball and a dam break before choosing the default: which
looks better is easier to see than to predict. Simulation spacing never
follows the camera. [Activity drives simulation](#forge-planetary-water).

### Level changes

Regrid at tick boundaries, in the halo and classification step. A
change of level moves no water between owners and keeps the
[volume balance](#exchange-between-solvers) exact.

- **Restriction.** A coarse cell holds the sum of its eight children's
  volume. A coarse face carries the sum of its four fine fluxes.
- **Prolongation.** Children share their parent's volume equally. Fine
  faces take the parent face's flux. Interior fine faces interpolate
  linearly. The next pressure solve removes the divergence this leaves.
- **Pressure.** Use a finite-volume stencil with a symmetric coarse-fine
  face, after [Losasso et al. 2004](https://dl.acm.org/doi/10.1145/1015706.1015745).
  A coarse cell's flux through a graded face is the sum of the fine
  fluxes on it.
- **Transport.** Coarse cells are full by construction, so the water-air
  interface and all partial cells stay fine. A coarse-fine face moves
  volume as summed fine fluxes.

### Phases

| Phase | Deliverable | Acceptance check |
|---|---|---|
| A1 | CPU leveled brick index, cross-level neighbours, grading, conservative regrid, pressure and transport across levels | Regrid round trips preserve every brick's volume exactly |
| A2 | Tests against the uniform solver | A hydrostatic column with a coarse core rests exactly. A U-pipe with a coarse middle equalises. A falling ball and a filled basin match volume and front positions within tolerance, also under rotated gravity |
| A3 | GPU: spacing per brick, cross-level neighbour entries, multigrid over the brick octree | A2 on the GPU with exact volume balance |
| A4 | Surfaces: Surface Nets and the optical grid read fine bricks. Coarse bricks enter the grid as full water | No seams at level changes |
| A5 | Engine: bricks per level in the HUD, budget coarsening that spares surface and wall bricks, an optional coarser finest spacing for large pours | Memory per active cell reported |

**A1 status.** The CPU solver regrids each tick when `Settings::maxLevel`
is set; `regrid()` applies the table above. Reservoirs refine coarse
bricks they would claim, edits refine the coarse bricks they touch, and
saved pages hold level-0 bricks only. The GPU still refines everything
first. A 64 m × 64 m tank filled to 64 m at 1 m spacing, after settling:

| `maxLevel` | Bricks | Coarse | Liquid cells | CPU ms/tick |
|---:|---:|---:|---:|---:|
| 0 | 1,000 | 0 | 262,144 | 476 |
| 1 | 664 | 48 | 90,112 | 146 |

Level 2 needs a ring of level-1 bricks: a body this size, walled by
fine rock bricks, has none.

**A2 status.** `CmsVolumeLevelsA2` runs each case uniform and adaptive.
An 80 m U-pipe channel stays coarse in its middle while water crosses it.
After 6 s both arms are within one cell layer of the uniform solver's,
at the same RMS speed. A full sealed chamber under gravity 25° off the
grid rests, so graded seams balance pressure in every direction. A free
surface tilted 15° against gravity spreads its water across the tank
within 3% of the uniform solver's, third by third. Every case keeps the
volume balance.

**A3 status.** The GPU crosses levels: `keys[b].w` carries each brick's
level, every pass scales by its own spacing, and a `Cross` table names the
coarser brick or the four finer ones on each side without a same-level
neighbour. A fine cell's high face on a coarser cell keeps its velocity
in an `Edge` buffer. Anchoring, assembly, the smoother, the residual,
correction and transport visit those faces from both sides with the same
arithmetic, so water stays exact to the quantum. Activity crosses levels
through all 26 neighbouring positions; across faces alone, water moved
into a brick diagonal to a coarse one was paid but never received.
`CmsVolumeLevelsGpu` checks a coarse core in a tank, a coarse cube falling
within 5 cm of the CPU's, and a deep tank that coarsens by itself.

The multigrid's coarse level couples across level changes too. A fine
brick faces a quarter of a coarser brick's side, which is exactly one of
that brick's 2³ coarse cells. So each coarse cell on such a side has one
neighbour there, or four in one finer brick. Restriction sums the graded
pressure weights between liquid cells into `CoarseGraded` (a vec4 per
coarse cell and axis), the same faces from both sides. The coarse sweeps
add them to the same-level couplings. Without them a cold start over a
coarse core stalled at a residual of 4e-3 and moved at 7 mm/s for a
second; with them, 4e-4, and it rests within 7 ticks
(`CmsVolumeLevelsGpu.AColdCoarseCoreConvergesAcrossLevels`). A dam break
over a coarse core sees its worst residual fall from 4.4e-3 to 8e-4.

The cold start of deep water, which once moved it at up to 1 m/s for
3 s, is fixed (anchor passes and the pressure seed above); a deep tank
now coarsens within 40 ticks.

Regridding still runs on the CPU every 20 ticks, but no longer from a full
download. The per-tick summary ORs two more bits per brick beside
"moving": a cell that is a reservoir cell or open and short of
`kSettled` (99 %) full, and a cell not wholly open. They become
`Brick::gpuSettled` and `gpuCore`, which regrid reads for bricks the GPU
holds newer. Cells come down only when a brick is about to split
(coarsening syncs by itself), and compaction re-uploads anyway. A resting
deep tank used to download its 112 bricks at every regrid and now
downloads none (`CmsVolumeLevelsGpu.RegridAtRestDownloadsNothing`).

**A4 status.** Surfaces and the optical grid read across level changes.
A coarser brick is full water with full fine bricks around it, so it is
never meshed. Where a fine brick has no level-0 neighbour, Surface Nets
read the coarser cell over the position (`VolumeFlow::atAnyLevel`), not
air. On the GPU, `draw()` uploads a table of covering coarser bricks per
level-0 brick for the 27 neighbour positions into solver scratch
(binding 14). It is filled only when any brick is coarse. The surface pass
computes fractions at each brick's own spacing. A coarse cell fills the
span³ level-0 cells of the grid it covers: with its neighbour along x, an
invocation owns whole texels. The debug cubes draw coarse cells at their
size. `CmsVolumeGpu.ACoarseCoreDrawsAsAFineOne` meshes a 28 m tank with
two coarse groups. Its mesh and grid match the all-fine tank exactly, on
the CPU and the GPU. Read as air, the coarse bricks added 9,216 seam
indices to its 6,144 on the CPU and 3,072 on the GPU.

**A5 status.** The engine opts in with `LAVA_FORGE_VOLUME_FLOW_LEVELS`
(off by default), through `lf_cms_flood_set_levels(flood, max_level,
brick_budget)`. Setting level 0 refines every brick. Flood stats carry
bricks by level, the bricks' host memory and the GPU solver's buffers.
The HUD's water section shows the coarse brick count and KiB per wet
cell, and the periodic flood log line shows both. Past
`Settings::brickBudget` bricks, regrid uses a one-brick shell, ignores
the speed term and coarsens after one regrid. Surface, wall and reservoir
bricks never count as settled, so they stay fine
(`CmsVolumeLevels.OverItsBrickBudgetATankCoarsensAnyway`). A coarser
finest spacing for large pours is the existing
`LAVA_FORGE_VOLUME_FLOW_SPACING`.

The first live pour (a 52 m bowl at 1 m) never coarsened, for three
reasons:

- **Bubbles never closed.** A splash left about 5 % of the ball's volume
  as deficits deep in the water. The solver refilled a deficit only under
  a roof, so they stayed, and no brick reached the settled level. Cells
  below `kRefill` (98.5 %) now also refill when they are *submerged*: the
  cell above is liquid and at least as full, with liquid above that, and
  all six faces are at least half open. The column rule keeps the top two
  cells of a surface out of it. The face rule stops refills through slivers
  cut by oblique walls, which drove faces past the 60 m/s limit in the
  tilted cave test. The dead band below full stops transport's percent-level
  deficits trading with overfills, which kept the aligned U-pipe rocking at
  3 cm/s. `kSettled` is now 98 %, so a refilled cell counts. In the bowl
  every cell below 25 m is settled by tick 600, where 9,900 m³ was short
  before (`CmsVolumeLevelsGpu.DeepBubblesCloseAndTheSurfaceDrops`).
- **Slivers kept wall bricks unsettled.** They never refill, and they
  spoiled the shell of every brick beside a wall. The settled test now
  skips cells under half open, the same as the refill rule. Coarse bricks
  still need every cell open.
- **`coarsenAfter` counted regrids, not ticks.** On the GPU that is
  10 regrids, or 10 s. It now counts ticks.

A second live pour (a 70 m bowl, aging on) coarsened but never slept.
Its level-1 count went 0, 3, 2, 0 within seconds, and up to 8 m³ a
second dispersed as films. The margin's speed term took the fastest
water anywhere. Whenever a film down the bowl's wall passed 4 m/s (half a
brick per regrid at 1 m), every deep group refined. When it calmed, they
coarsened again, and each change jolted the water and kept the films
moving. The speed term now only decides what may coarsen. A coarse brick
stays while the base margin around it is settled
(`CmsVolumeLevelsGpu.FastWaterElsewhereKeepsCoarseWaterCoarse`).

A 40 m bowl still stays uniform: only the brick layers from 8 m to 24 m
qualify, and aligned 2×2×2 groups straddle them. A group needs about 40 m
of uninterrupted depth under the fine shell. The same ball in a 100 m
well of radius 30 coarsens four groups.

Expected gains follow the ratio of interior to surface. A falling 104 m
ball is mostly surface and front, so expect 2–4× once its core coarsens.
Settled deep pools gain roughly in proportion to their depth over two
fine bricks (16 m). Films and thin channels stay fine and gain nothing.

The targets:

- A 200 m × 200 m × 60 m flooded basin at rest uses at least 5× fewer
  cells than the uniform grid.
- A 104 m pour reaches rest at least 3× sooner than the uniform solver,
  measured with the Tracy flood zones.

Prefer speed to fidelity in the interior. A settled coarse core passes
to a reservoir where one can hold it, through the
[W5 exchange](#w5-exchange-with-lakes), and leaves the solver.

## Rendering

Keep the analytic ocean, lake meshes and [shared water shading](../Sources/CLavaForgeRender/shaders/water.glsl).
Draw moving surface tiles as patches and extract local 3D water surfaces
with Surface Nets. Mask coarse surfaces where finer geometry owns the
same water. Match water heights at patch borders and suppress interfaces
against solid rock. Use visual interpolation between simulation snapshots
without feeding interpolated levels back into physics.

Replace the direction-only underwater query in volumetric regions with
a position query. For attenuation, measure the water traversed along the
view ray. A camera in a dry cave beneath a lake should see dry rock, while
a submerged camera in the same tunnel should see through water up to the
exit surface. Drive foam and spray from fast flow and impacts later.

## Implementation sequence

| Phase | Deliverable | Acceptance check |
|---|---|---|
| W1 | Basin graph, capacity curves and volume accounting | A dam changes capacity. Digging a dry pit adds no water. Splitting and rejoining a lake preserves volume. |
| W2 | Persistent surface flow and shared tile edges | A dam-break front crosses a cube seam, wets dry tiles and continues off-screen. A lake at rest stays still. |
| W3 | CPU sparse MAC and VOF reference | A U-pipe equalises across bricks. A sealed cave stays dry until opened. Repeat under rotated gravity. |
| W4 | Local water surfaces and underwater queries | View a waterfall from above and below. A dry chamber under a lake receives no underwater tint. |
| W5 | Two-way reservoir, surface and 3D exchange | Run the lake-to-cave test. Reverse flow, close the outlet and compare the volume balance through repeated ownership changes. |
| W6 | Vulkan acceleration | Compare discharge, volume error, pressure residual and wet fronts against the CPU reference. Benchmark time and memory by active cell count. |
| W7 | Sleeping, paging and coordinated saves | Evict quiet regions, save mid-flood, interrupt a commit and recover a consistent pair. Compare continued flow with an uninterrupted run. |
| W8 | Weather, springs and visual detail | Account for rain and evaporation. Visual spray must not duplicate simulated water. |

Use the W1 synthetic basins and prototype the W3 U-pipe before fixing the
surface solver's boundary API. These tests establish how the reservoir
and pressure solver exchange water. Keep the current ocean path available
throughout development.

Before fixing the file format, decide whether editor undo should also rewind
simulation time, how to handle edits that displace more water than a
sealed cavity can accept, and how to identify a terrain revision across
save compaction. Benchmark the pressure solve and the smallest reliable
tunnel width before choosing default brick budgets and cell sizes.
