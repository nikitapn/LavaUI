# Forge dedicated server with GPU water

**Implementation plan.** Run the authoritative world in one Linux process.
Give it a Vulkan compute device for water. Box3D, terrain queries, control
logic and networking stay on the CPU. Start with one GPU shared by all
active surfaces. Size the host by simultaneous floods, moving objects
and water queries as well as player count.

The first milestone is a server that can open a saved world, advance
a flood through a turbine and save it again with no window, compositor
or connected players. The second adds two players to the same pool.
The [multiplayer design](forge-multiplayer.md) describes the wire protocol
and client prediction. All target names and new interfaces below are
proposed.

## What runs where

| Owner | Work |
|---|---|
| Server simulation thread | Own the tick, accept commands, resolve interactions, update celestial frames, step walkers and Box3D, run power and PLCs, commit water results. |
| CMS workers and server GPU | Advance layered shallow water and mass-carrying splash particles. Apply pipe transfers, springs, river and reservoir exchanges. Prepare physics samples and selected tile data. |
| Server network workers | Encode immutable committed results, track acknowledgements, coalesce changes and enforce connection budgets. Never call into a live solver. |
| Client | Predict local movement, interpolate remote bodies, mesh terrain and received water, draw skies and add cosmetic spray. |

Use the same simulation target for solo play, a player hosting friends
and a dedicated process. In a local game the existing renderer may lend
its device through the same compute interface. Keep gameplay independent
of camera position, display frame rate and renderer restarts. A client
joining a dedicated game needs no local copy of the full water solver.

## 1. Boot without graphics

The library has this now: `lf_cms_device_create`, `lf_cms_use_device`,
`lf_cms_set_meshed`, `lf_cms_flood_create_hybrid` (both solvers on the GPU
or none) and, for section 2, `lf_cms_flood_set_drawn`. A step's water view
counts from `lf_cms_flood_poll` on, not from when its worker is done.
[Simulation](../forge/include/forge/simulation.hpp) uses them. The
executable is still to come.

Use the [C++ runtime](forge-cpp-rewrite.md) targets `ForgeSimulation`
and `LavaForgeServer`. The library depends on `ForgeModel`, `CLavaForgeCMS`,
`CLavaForgePhysics` and the PLC runtime. It owns the integer tick. The
executable owns session transport through `ForgeNet`, launch options and
wall-clock pacing. Keep the editor's
NPRPC service, windowing, dma-buf export and `CLavaForgeRender` out of
this executable. [PlayerEngine](../Sources/LavaForgeEngine/PlayerEngine.swift)
still needs a renderer to send frames to a host.

1. Load the world manifest, immutable asset IDs, simulation version and
   required water backend. Load CPU mesh data for collision and create
   terrain fields without asking CMS for a viewport mesh. A seed-9
   planet must never fall into a full-depth bake because it has no eye.
2. Create one [HeadlessDevice](../Sources/CLavaForgeCMS/voxel/cms/compute_device.cpp)
   through an opaque CMS C handle. Keep the device, VMA allocator and
   shared queue mutex alive longer than all their volumes and jobs.
   Honour explicit device selection. Log device name, type, driver,
   enabled features and actual solver paths. Reject a software device
   in the production GPU profile.
3. Provide a water-only context binding. The current
   [`lf_cms_set_shared_gpu_context`](../Sources/CLavaForgeCMS/lava_forge_cms.cpp)
   constructs a GPU brick mesher and clears the compute context on
   mesher failure. Separate borrowing a [ComputeContext](../Sources/CLavaForgeCMS/voxel/cms/compute_context.hpp)
   from creating graphics-related resources. Fill its queue mutex for
   every worker sharing the queue. Hold it for queue operations only.
4. Select hybrid water explicitly when creating a flood. The existing
   environment switch and `use_gpu` preference permit a different solver
   or CPU fallback. Require both GPU layered flow and GPU particle
   transport for this profile. [`HybridWater::hasGpu`](../Sources/CLavaForgeCMS/voxel/cms/hybrid_water.hpp)
   succeeds if either exists. Verify both and run a small pour and
   reabsorption test before advertising readiness.
5. Restore terrain, water, pipes, machines and physics. Publish initial
   query coverage and start accepting players only after the first
   consistent world snapshot exists. On shutdown stop new submissions,
   drain jobs, destroy floods before volumes, then release the device.

Keep CPU layered flow available for tests and explicit experimental
worlds. In [HybridWater](../Sources/CLavaForgeCMS/voxel/cms/hybrid_water.cpp)
water can take a different path to the ground without GPU particles.
A backend change can alter which basin fills first. Never silently
switch a running save to CPU after an allocation or device failure.

## 2. Make a water step independent of drawing

Add a simulation-only output mode to the
[CMS flood API](../Sources/CLavaForgeCMS/include/lava_forge_cms.h).
Preserve the editor's current drawing behaviour by default. Omitting a
graphics queue family alone still lets the [flood worker](../Sources/CLavaForgeCMS/lava_forge_cms.cpp)
fall back to a CPU surface mesh and optical grid.

| Keep on the server | Omit in simulation-only mode |
|---|---|
| Terrain density, solid edits, inlet and outlet constraints | Camera focus, view LOD and draw publication |
| Pipe step, layered flow, particle emission, absorption and conservation counters | Surface Nets, display triangles, streaks and optical grids |
| Wet bounds, wake decisions, lake exchanges, river and turbine readings | Graphics queue handoff, imported draws and debug geometry |
| Committed physics samples, requested network tiles, checkpoint capture | Per-client solver instances and full-state downloads for drawing |

Test the same breach twice on the same GPU with drawing enabled and
disabled. Compare volumes, pipe storage, wet columns, flow samples and
turbine readings. Count calls and bytes to prove that the dedicated
path creates zero draw meshes and optical grids. Keep counters for
readbacks used by simulation, observers and saves separate.

## 3. Commit water at predictable boundaries

The engine has this clock (`SimClock`) for physics, power and PLC scans.
Water takes its intervals from it, but still commits whenever its worker
finishes. Start with 60 physics ticks per second, a 50 ms water interval and
100 ms power and PLC scans. Advance every active surface against the
same integer clock. Treat the water worker as one interval ahead of
the last committed water state.

```text
Server tick       0          1          2          3          4          5          6
Water visible     W0         W0         W0         W1         W1         W1         W2
Water worker      [ compute W1 from W0           )[ compute W2 from W1           )
Physics           P0         P1         P2         P3         P4         P5         P6
Power and PLC     read W0                                                          read W2
```

At each boundary, finish the previous interval and commit its results
once. Resolve due commands in a stable order. When a scan is due, read
the committed turbine values, solve power and scan PLCs. Freeze the
next water job's inputs, including any newly commanded valve positions.
The flood worker already steps pipes before `HybridWater::advance`.
Do not step pipes again in the server loop.

For example, a valve request arriving at tick 1 can take effect at
tick 3. The resulting water reaches physics at tick 6. Send the accepted
tick with the command result. A terrain cut also needs a matching
collision and water revision. Fence the old worker before editing its
field. Refresh affected coverage or hold entry into the changed area
until compatible samples exist.

**Completion and publication are separate events.** Today the worker
can replace a water view before `lf_cms_flood_poll` runs. Stage that
view with the interval's exchange records, pipe readings, coverage
and revisions. Atomically publish the complete set on the simulation
thread. Readers retain the previous immutable view until then. An early
GPU completion must never give one player newer buoyancy than another.

On a dedicated server, if required work misses the next boundary, stop
simulation time there and keep servicing connections. A solo or hosted
game lets its [water lag](forge-cpp-rewrite.md#late-water) instead. Record the delay. Shed optional visual
updates first. Never drop a water step, double-apply an exchange or
silently increase the time step. A busy submission is retried with the
same interval ID. An idle flood advances its logical timestamp without
launching unnecessary GPU work.

## 4. Share physics and bound readback

The current [SolidWorld](../Sources/LavaForgeEngine/SolidWorld.swift)
already groups a physics world, terrain blocks and loose bodies.
Keep one per active [surface frame](forge-orbits.md).
[`stepPhysics`](../Sources/LavaForgeEngine/LooseController.swift) already
runs ships, the walker and one `lf_physics_step` per tick of
[`SimClock`](../Sources/LavaForgeCore/SimClock.swift).
Apply all player inputs and resulting impulses in stable order, then
step each active world once. Run it even with zero players when loose
objects still move. Give each player separate input, aim and grab state.

Use three distinct sets of water data.

1. **Required physics coverage.** Combine player positions, supporting
   bodies and swept bounds of buoyant objects for the coming interval.
   Replace the fixed prefix of 48 loose objects in
   [LooseController](../Sources/LavaForgeEngine/LooseController.swift)
   with unique tile requests. Fifty crates in one tile can share a
   readback. A distant swimmer still needs their own tile. Include
   adjacent cube faces at seams. A changed wet region must find and
   wake affected sleepers even if their Box3D handles were unloaded.
2. **Optional presentation coverage.** Collect subscribed tiles across
   clients. Reuse physics data where possible. Encode a changed tile
   once per revision and share its bytes. Start with the independent
   10 Hz updates in the [payload experiment](forge-multiplayer.md#measured-payload-for-a-breach).
   Bound pending bytes per connection. A distant spectator cannot force
   a whole planet's water onto the CPU.
3. **Durable state.** Full precision water, particles, emitters, pending
   transfers and machine state belong to checkpoints. Never recover a
   server from a quantized client view.

[`WaterView::near`](../Sources/CLavaForgeCMS/voxel/cms/water_view.cpp)
already synchronises tiles under multiple centres. Its current copy
skips nonzero tile levels. Start with level-zero coverage for gameplay
or implement level-aware lookup before admitting a player onto coarser
tiles. Distinguish known dry, known wet, outside the flood domain and
required data still pending. Only confirmed absence of flood coverage
allows normal fallback to underlying lakes and rivers.

Start by measuring the existing selective download path. If it dominates,
pack just the requested column data into a staging buffer on the GPU.
Use separate budgets for required samples and optional network detail.
Wait for required samples at the commit boundary. Let visual detail
arrive later with its source tick. Never reuse an in-flight buffer.

## 5. Restart a live world

Start with a coordinated checkpoint at a water boundary before the
next interval launches. Publish a single manifest last, referencing
complete terrain edit files, water end offsets, simulation tick, body
frames, rigid bodies, machine state and accepted command sequence.
Keep the previous manifest readable if any write fails. A reconnect
after recovery starts a new session generation so old packets cannot
modify the restored world.

Two checks deserve their own integration tests.

- **Exchange ownership.** [`lf_cms_checkpoint_save`](../Sources/CLavaForgeCMS/lava_forge_cms.cpp)
  handles a completed but unpolled flood differently from an exchange
  already handed to the engine. Pin one ownership point at the boundary.
  Save a lake draining into a cave and ensure every pending transfer is
  applied exactly once after restart.
- **Pipe storage.** Done. Tank water and each turbine's flow and head come
  back on load by stable node and edge IDs, also from a save made while
  the flood was paged out, and open water keeps its motion.
  `CmsRecipe.PipesComeBackWithTheFlood` saves with a half-full tank,
  water still falling and a turbine under load, then compares the
  volume ledger before the first new step and the flow after it.

On device loss stop committing ticks. Retain the last complete
checkpoint, report its tick and restart on a compatible device. A
planned migration using `HybridWater::moveTo` requires a live source
device. It cannot rescue a lost device. Make the possible rollback
interval explicit to the host.

## 6. Decide what hardware can host a world

Run a release server on each candidate device. Record the GPU and
driver, build revision, water spacing, particle cap, active tile count,
world seed and player positions. Benchmark the combined interval across
all volumes sharing the queue. An isolated shader time cannot establish
server capacity.

| Scenario | What to measure or assert |
|---|---|
| Sleeping pool, no connections | No display work or continuous full readbacks. A running pump still moves water. |
| Two players, one floating crate | One physics step per tick, one grab winner, matching water revision and correct release on disconnect. |
| More than 48 loose objects and a distant player | No uncovered swimmer or silently dry body. Compare unique tiles and readback bytes for clustered and dispersed objects. |
| Simultaneous breaches on two planets | Queue wait, GPU time, CPU preparation, readback, commit time, peak VRAM and missed boundaries. |
| Late join during a flood and checkpoint | Movement latency, baseline size, stale tile repairs, checkpoint pause and conserved volume after recovery. |
| Missing GPU, exhausted memory or device loss | Explicit error and last recoverable tick. No silent solver change or partial save. |

For the first capacity test target a **40 ms p99** from dispatch to
required water data ready across all active volumes, leaving 10 ms
within the 50 ms interval. Also report worst case, missed boundaries,
physics tick overruns, sustained simulated seconds per wall second
and checkpoint pauses separately. This is a proposed target. The
[CPU bandwidth probe](../Benchmarks/forge-water-network.cpp) measures a
small fixture and cannot size the GPU or predict maximum player count.

### Implementation order

These are the server integration steps. Start with the dry, in-memory
two-player fixture from the [rewrite plan](forge-cpp-rewrite.md#migration-and-acceptance)
and reuse it when adding water and networking.

1. Boot headless CMS with a shared device and run a single GPU flood
   without any draw work. Prove this through the production C bridge.
2. Add fixed ticks, staged water views and save/restart tests. Exercise
   a working turbine with zero players.
3. Run the shared physics fixture with two scripted players in memory,
   including simultaneous grabs and separated water coverage.
4. Connect two clients over QUIC. Verify late join, loss, a lost final
   dry-tile update and a transition between surface frames.
5. Run the capacity matrix before selecting hardware or introducing
   multiple devices, region clocks or additional server processes.
