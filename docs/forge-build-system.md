# Forge Modular Build & Pipe Network System — Design Spec

## 1. Goals & Requirements

Build a general-purpose **3D modular building and utility-pipe system** in LavaForge that:

1. **Fine-grained `0.25 m` (¼-unit) placement:** Supports both large utility runs (pipes, pumps, tanks, foundations) and small adjacent props (valves, gauges, junction boxes, brackets) on a crisp integer lattice.
2. **Planet-native & flat-world native:** Uses **Local Construct Grids** — placing the first piece on curved planet terrain anchors a gravity-aligned (`+Y = normalize(p - center)`) `0.25 m` grid; on flat worlds, pieces default to a single world-aligned `0.25 m` grid.
3. **Dual-mode pipe construction:** Place individual modular segments (straight, 90° elbow, T, cross, valve, pump, intake, outlet, tank) *or* drag from an open port to **auto-route** a clean orthogonal run with automatic elbows and T/cross junction upgrades.
4. **Full 1D pressurized hydraulic coupling with `HybridWater`:** Intakes draw from 2.5D SWE (`LayeredFlow`) and 0D reservoirs (`WaterBasins`), pumps add hydraulic head, valves throttle/block flow, tanks buffer volume, and open-air outlets render a smooth ballistic water stream and deposit exact `2^-16 m³` water quanta where the stream strikes terrain or water (spawning `GpuMpmSplash` splashes on high-energy impacts).
5. **Procedural + glTF part catalog:** Ships with crisp built-in procedural meshes (pipes with flanges, elbows, valves, pumps, sight-glass tanks, foundations) while supporting external `.glb`/`.gltf` parts from day one.

---

## 2. Architecture Overview

```mermaid
flowchart TB
  subgraph App["LavaForgeApp (Editor UI)"]
    BuildUI["Build Toolbar & Palette\n(Single / Auto-Route / Delete)"]
    PropsUI["Part Inspector\n(Pump Head, Valve %, Flow Readout)"]
  end

  subgraph Core["LavaForgeCore (Swift, Portable)"]
    Catalog["PartCatalog\n(Procedural + glTF defs, Ports)"]
    Construct["Construct & OccupancyGrid\n(0.25 m Cell3, Orientation24)"]
    Router["Orthogonal 3D Auto-Router\n(A* + Segment Packing + Auto-Tee)"]
    SceneIO["SceneFile JSON\n(constructs[])"]
  end

  subgraph Engine["LavaForgeEngine (Runtime & Rendering)"]
    BuildCtrl["BuildController\n(Raycast, 3-Tier Snap, Ghost Preview)"]
    InstSync["Instanced Mesh Sync\n(CLavaForgeRender indirect batches)"]
    AgentAPI["ForgeAgentServer\n(Headless MCP Build Commands)"]
  end

  subgraph CMS["CLavaForgeCMS (C++ Simulation)"]
    Pipes["PipeNetwork 1D Solver\n(EPANET Nodal Head-Flow)"]
    Hybrid["HybridWater\n(LayeredFlow + WaterBasins + GpuMpmSplash)"]
    Pages["WaterPages v2\n(kPipeState = 7)"]
  end

  BuildUI -->|NPRPC| BuildCtrl
  PropsUI -->|NPRPC| BuildCtrl
  BuildCtrl --> Construct
  BuildCtrl --> Router
  Construct --> Catalog
  Construct --> SceneIO
  BuildCtrl --> InstSync
  Construct -->|Sync topology & states| Pipes
  Pipes <-->|Exact 2^-16 m³ quanta| Hybrid
  Pipes --> Pages
```

### Key Boundary Decisions
- **Constructs are data-owned containers, not 2,000 individual `SceneNode`s:** Each `Construct` holds a compact array of placed parts and emits instanced draw calls (`LFInstance`) directly into `CLavaForgeRender`. This keeps the Scene Tree clean, avoids NPRPC `ForgeScene.nodes` bloat, and lets 10,000 pipe segments render in ~10 instanced draw calls.
- **Exact integer math inside a construct:** All cell coordinates, rotations (`Orientation24`), and port face-matching use integer arithmetic — zero floating-point drift even at 10 km planet radius.
- **Hydraulic simulation lives in `CLavaForgeCMS`:** `PipeNetwork` runs on the same flood worker thread as `HybridWater::advance()` so intake/outlet quantum transfers are synchronous, thread-safe, and guaranteed 0-quanta drift.

---

## 3. Spatial Model: Local Construct Grids

### 3.1 Coordinate Frame
- **Cell unit:** `kBuildCell = 0.25 m` (quarter unit), indexed by integer `Cell3(x, y, z: Int32)`.
- **Construct:** Stores `id: UInt32`, `name: String`, `hostNodeId: Int32` (`-1` for world space, or a Voxel/Planet node), double-precision `origin: SIMD3<Double>`, `orientation: Quat` (`+Y` aligned to local gravity), `cellSize: Float = 0.25`, and `parts: [PlacedPart]`.
- **Local → Host position** of cell `(x, y, z)` center:
  `p = origin + orientation.rotate((SIMD3<Double>(x, y, z) + 0.5) * Double(cellSize))`
- **Flat worlds:** The first placement creates Construct `#0` at `(0, 0, 0)` with identity quaternion. Subsequent terrain placements snap to Construct `#0` automatically.
- **Planets (`VoxelConfig.isPlanet`):** Placing on terrain away from existing constructs creates a new `Construct` anchored at the hit point with `+Y = normalize(hit - planetCenter)` and user yaw. Placing near or snapped to an existing construct joins that construct's local grid.
- **Grid Snap Multiplier:** The base lattice is always `0.25 m`, with a toolbar snap step (`0.25 m` / `0.5 m` / `1.0 m`, i.e. 1, 2, or 4 cells).

### 3.2 Discrete 24-Orientation Group (`Orientation24`)
Every placed part stores `rot: Orientation24` (`rawValue: UInt8`, `0..<24`), indexing a precomputed table of the 24 proper 90° rotation matrices of a cube (`det = +1`):
- Exact integer `3×3` rotation of `Cell3` offsets and `CardinalDir` normals.
- Exact group composition (`a * b`), inverse (`a.inverse`), yaw/pitch step helpers, and `Quat` conversion for rendering.

---

## 4. Part Catalog & Typed Ports

### 4.1 Initial Built-In Part Catalog (0.25 m Cells)

| Part ID | Category | Footprint (cells) | Real Size (m) | Ports | Role / Hydraulics |
|---|---|---|---|---|---|
| `pipe.straight.1` | Pipe | `1×1×1` | `0.25` | `±Z` (water, Ø0.20) | Short connector / spacer |
| `pipe.straight.2` | Pipe | `1×1×2` | `0.50` | `±Z` (water, Ø0.20) | Half-meter segment |
| `pipe.straight.4` | Pipe | `1×1×4` | `1.00` | `±Z` (water, Ø0.20) | Standard 1 m run |
| `pipe.elbow90` | Pipe | `1×1×1` | `0.25` | `-Z, +X` (water, Ø0.20) | 90° bend |
| `pipe.tee` | Pipe | `1×1×1` | `0.25` | `±Z, +X` (water, Ø0.20) | 3-way branch |
| `pipe.cross` | Pipe | `1×1×1` | `0.25` | `±Z, ±X` (water, Ø0.20) | 4-way junction |
| `pipe.valve` | Pipe | `1×1×1` | `0.25` | `±Z` (water, Ø0.20) | Throttle (`0..100%`) or check valve |
| `pipe.pump` | Machine | `2×2×3` | `0.50×0.50×0.75` | `-Z` in, `+Z` out | Active head pump (configurable `ΔH`, ON/OFF) |
| `pipe.intake` | Machine | `1×1×2` | `0.25×0.25×0.50` | `+Z` (water, Ø0.20) | Strainer intake drawing from SWE / reservoir |
| `pipe.outlet` | Machine | `1×1×2` | `0.25×0.25×0.50` | `-Z` (water, Ø0.20) | Nozzle discharging into SWE or ballistic stream |
| `pipe.tank.small` | Storage | `4×6×4` | `1.0×1.5×1.0` | 4 bottom side ports + 1 top vent | `~1.0 m³` buffer tank with sight glass |
| `struct.foundation` | Structural | `4×1×4` | `1.0×0.25×1.0` | Top/side mount | Flat platform for pumps, tanks & props |
| `prop.gauge` | Prop | `1×1×1` | `0.25` | `-Y` (mount) | Small pressure/flow dial placed next to pumps |
| `prop.bracket` | Prop | `1×1×1` | `0.25` | `-Y` (mount) | Pipe support clamp |

External `.glb`/`.gltf` part packs can be loaded from `<project>/Parts/catalog.json` using the exact same `PartDef` schema.

---

## 5. Snapping, Placement & Auto-Routing

### 5.1 Three-Tier Smart Snapping
1. **Port Snap (highest priority):** Matches open compatible ports face-to-face (`dirB == -dirA`, `cellB == cellA + dirA`). `R` rolls around the matched port axis; `T` cycles which port on the ghost attaches.
2. **Construct Grid Snap:** Snaps adjacent to a hit part's face on the construct's `0.25 m` lattice. `R` rotates yaw (`90°`), `Shift+R` tilts pitch (`90°`).
3. **Terrain Anchor Snap:** Raycasts CMS voxel terrain (`lf_cms_raycast`). On flat worlds uses Construct `#0`; on planets anchors a gravity-aligned `Construct` at the hit point.

### 5.2 Port-to-Port Auto-Router (Drag-to-Pipe)
- Bounded 3D orthogonal A* on `Cell3` (max 4,096 expansions, `< 0.5 ms`), penalizing bends (`turnPenalty = 0.35`) and avoiding occupied cells and solid terrain.
- Greedily packs straight runs into `pipe.straight.4` → `pipe.straight.2` → `pipe.straight.1` and emits `pipe.elbow90` at turns.
- Tapping into the side of an existing straight pipe automatically splits and upgrades it to `pipe.tee` (or `pipe.tee` → `pipe.cross`).
- Committed as a single atomic Undo step.

---

### 5.3 Many Parts: Drawing and Finding Them

- **Drawing.** `PlacedParts.swift` keeps the parts of each construct in cubes of 64 cells. Each cube is a group in the renderer (`lf_renderer_add_group`, `groups.hpp`), made again only when a part in it is built, removed, or looks different (a gate moving, a lamp brightening by 1/32). Rotors, see-through pieces and the part under the cursor are drawn anew every frame, outside the groups.
- **Leaving out.** `Culler` drops groups, then single parts, that are out of view or under 0.7 pixels. What is out of view but may throw a shadow into it (80 m along the sun, a lamp's range, 3 m for ambient occlusion) stays in the ray tracing scene and is not rasterised. These reaches must match the rays in the shaders.
- **Simpler models far away.** A part's mesh is uploaded with up to four simpler versions (`lf_renderer_add_mesh_levels`; `simplify.cpp`, on meshoptimizer, the submodule `third-party/meshoptimizer`). Each part is drawn with the simplest one that is off by under half a pixel at its distance. The error alone is not enough: a beam thinner than it could go, and a pylon is nothing but such beams. So each piece of a mesh that hangs together keeps 70% of its surface or stays as it was. Every version has its own ray tracing structure, as a simple surface would be shaded by the full one round it. Textured models do not get any: how a texture lies on them is not kept.
- **Shadow history.** The denoiser starts over when `shadowSceneHash` changes, so that hash covers everything placed, not what the camera takes of it: turning must not change it.
- **Finding.** `PartFinder.swift` has a box per part in a tree (Box3D's `b3DynamicTree`, `lf_box_tree_*`). The build tool sweeps it along the cursor's ray, asks it what is round the ghost, and the walker asks it what is within reach. `Engine.finder` is up to date with the scene whenever it is read; an edit changes only the boxes of the parts it touches. `BuildSnapper` itself is without the tree: it is given fewer parts, and must come to the same result as with all of them (`testSnappingWithThePartsNearbyIsTheSame`).
- **Cost** of 20,000 parts in view, RTX 3060 Laptop, small viewport, before and now: a frame 26 and 4.2 ms of processor time (38 and 60 fps), the main pass 5.3 and 2.1 ms; with ray tracing 5.2 ms and 5.6 ms now. Pointing at them 101 and 0.6 ms, snapping a part 103 and 0.9 ms, an edit 2.3 ms in the finder. With the simpler models, looking over all of them at once: 10.0 and 2.6 million triangles, the main pass 7 and 5 ms; with ray tracing 37 and 51 fps, the shadow rays 3.5 and 1.3 ms. What is left there is mostly pixels, and 20,000 groups: one per part, as these constructs are spread thin.

## 6. 1D Pressurized Pipe Network (`PipeNetwork`) & `HybridWater` Coupling

### 6.1 Nodal Head-Flow Solver
Per water tick (`dt = 0.05 s`), `PipeNetwork` in `CLavaForgeCMS` solves the connected graph of pipes, valves, pumps, tanks, intakes, and outlets using damped nodal Newton-Raphson (EPANET-style):
- **Darcy–Weisbach pipe/fitting loss:** $H_u - H_v = R_{uv} Q|Q| + R_{\text{lin}} Q$, with valve conductance scaling by $\text{openFraction}^2$ and check valves clamping $Q \ge 0$.
- **Pump head curve:** $H_v - H_u = H_{\max}(1 - (\max(Q, 0)/Q_{\max})^2) - R_{\text{int}} Q|Q|$ when enabled.
- **Gravity head:** Node elevation is `y` on flat scenes and `length(p - planetCenter) - planetRadius` on planets.

### 6.2 Open-Air Outlet Ballistic Stream & Exact Impact Deposit
Because the 2.5D SWE grid has `1.0 m` cells (1 voxel unit) and `GpuMpmSplash` has `0.5 m` grid bricks, a `0.20 m` pipe outlet is sub-voxel in cross-section. Rather than emitting blocky `0.5 m` MPM blobs directly from a narrow pipe nozzle, open-air outlets use a **two-part ballistic stream + impact deposit**:

1. **Submerged outlet:** If the nozzle is below the local water surface in `HybridWater`, it injects integer quanta `q = floor(Q * dt / kQuantum)` directly into the submerged `LayeredFlow` column (boundary head $H_{\text{ext}} = z_{\text{surface}}$).
2. **Open-air outlet:**
   - **Ballistic trajectory:** Integrate $\vec{p}(t) = \vec{p}_0 + \vec{v}_0 t + \frac{1}{2}\vec{g} t^2$ with exit velocity $\vec{v}_0 = (Q / A_{\text{nozzle}})\hat{d}_{\text{world}}$ until it strikes either CMS voxel terrain (`density < 0`) or a wet `HybridWater` surface, yielding impact point $\vec{p}_{\text{hit}}$ and flight time $t_{\text{hit}}$.
   - **Procedural stream mesh:** Render a smooth tapered translucent water tube along $\vec{p}(t)$ (radius thinning slightly with acceleration by continuity $r(t) = r_0 \sqrt{|\vec{v}_0| / |\vec{v}(t)|}$, animated UV flow). Costs microseconds and stays razor-sharp at any pipe diameter (`0.20 m` or `0.50 m`).
   - **Impact water deposit:** At $\vec{p}_{\text{hit}}$, deposit exact `q` quanta (`2^-16 m³`) into `HybridWater`:
     - **High-energy / high-flow impact:** Spawn a localized `GpuMpmSplash` splash cluster at $\vec{p}_{\text{hit}}$ carrying exact `q` quanta (which splashes and absorbs into 2.5D SWE).
     - **Steady / low-flow impact (or when MPM is saturated):** Deposit `q` quanta directly into the `LayeredFlow` column under $\vec{p}_{\text{hit}}$, letting water pool and flow outward over the terrain with zero voxel aliasing at the nozzle.
   - **Exact conservation:** Optional in-flight quanta along the arc are tracked in `PipeNetwork::inFlightQuanta()`, preserving exact 0-quanta drift across `SWE + MPM + Pipes + Tanks + InFlight`.

---

## 7. Structures in the Water

Parts that stop water hold floods and dam rivers as terrain does: structural parts and tanks by default, any other with `blocksWater` in its `PartDef`. Pipes, pumps and intakes let it by.

- **Exact boxes, not samples.** The 2.5D water has 1 m columns and asks the terrain about a few points of each, which a 0.25 m panel falls between. `Construct.solidBoxes` gives the parts as boxes instead (`lf_cms_set_solids`, `voxel/cms/solids.hpp`), and `LayeredFlow` asks which heights they block between the middles of two neighbouring columns. Walls of any thickness and angle hold as long as their boxes touch. What is left open becomes ordinary portals with a sill and a lintel, so water goes over a low wall and under a raised one, on the CPU and the GPU alike.
- **Drawing.** Where a wall crosses a face, a spare portal slot (`kPortalWall`) says how far along, and both surface meshers end the sheet there.
- **Splashes.** The splash grid's cells are 0.5 m, so walls look thicker to it, each particle is held out of them (`sampleSdf` in `mpm_splash.comp`), and it lands in a column it can reach without crossing one (`LayeredFlow::besideSolids`).
- **Changes.** `ForgeEngine.followStructures` compares the scene's constructs every frame, so placing, deleting, undoing and opening a scene all count. To the water a changed part is an edit like any other: it wakes the flood it reaches and brings a resting river to life.
- **Cement and gates.** `struct.cement.2`, `struct.cement.4` and `struct.gate.sluice` are a metre thick. Their lowest metre is a `footing` that goes into the ground, as water finds every dip under a wall that only stands on it. `BuildSnapper.alignToWall` puts them side by side with their feet level, wherever on the face the cursor is. A gate is fixed `solids` plus a `panel` that slides up its own +Y as far as `PartState.openFraction` says (shut when unset).
- **Moving gates.** In the Operate mode a click opens or shuts a gate and a drag sets it; agents use `set`. The scene holds where the panel is to go, and the engine takes it there at 0.5 m/s. The water is told every eighth of a metre. Flow under a gate is 0.6 of the free fall from its head, as under a real one, and up to a third less at an angle to the columns.
- **Limits.** A column is wholly on one side of a wall, so ground right behind a panel thinner than a metre can show a faint tint of the water in front. Constructs in world space (no host volume), and ordinary scene meshes, do not stop water.

---

## 8. Power

A turbine in a dam makes electricity, cables carry it, and lamps use it. `power.turbine`, `power.pole`, `power.pylon`, `power.transformer` and `power.lamp` are the parts so far. `prop.person` is 1.8 m tall, to judge everything by.

- **Models.** `tools/forge-parts/make_parts.py` builds them in Blender (`blender -b --factory-startup --python make_parts.py`) and exports a `.glb` each to `forge/models`; `parts.blend` is the same scenes to edit by hand. The engine (`partPieces`) draws every mesh of the file and goes by the start of the object names: `rotor…` turns about its own axis, `glow…` shines with the power the part gets, the empties `terminal_<side>_<wire>` are where cables are tied (`PartDef.power` has their positions, and `PowerGridTests` compares the two), and `cutter…` shapes the block in Blender and is not exported. A scene's own `Parts/turbine.glb` replaces the built-in look.
- **The turbine is a section of dam** three metres wide, with the bore through it, so nothing has to be cut out of a wall or the terrain. Water flows along the part's +Z, away from the side with the bars.
- **Its water** is a `Turbine` edge in `PipeNetwork`: it takes from the columns on one side and gives to the other, exactly conserved. It passes 0.4 of the free fall through the bore, and shuts itself as the level falls to the top of the bore. So on a river it settles at passing what comes and keeps the pool up; it does not empty it. In the Operate mode a click switches it off and on.
- **The circuit** (`AcGrid` over `PowerGrid`, `forge/simulation/power.*`) is solved by nodal analysis every 100 ms: G·V = I, eliminated directly with the least connected node first. A turbine is 400 V behind 0.02 Ω. A lamp is a resistance of 1 kW at 400 V. `World::electrify` makes the grid anew each time from what stands there, and it goes on from what the machines and cables remember (`Turbine`, `Motor`, `Cable::heat`), so anything may be built meanwhile. Saves keep that too.
- **Frequency.** All turbines that are joined turn together, at 50 Hz when as much is made as is used. More load slows them, and a governor opens the water. Outside 47.5 to 52.5 Hz for 0.2 s the breakers trip: the turbines there are switched off, all of it is dark, and somebody has to go and switch one on again. With too much still tied to it, it trips again: switch pumps off first. A turbine is let on the grid after it has run for 1.5 s.
- **Pumps** need a cable: 8 kW at 400 V, and five times that for the second it takes them to start. Two at once trip a 50 kW turbine that also has a street of lamps; one after the other they do not. A pump lifts by the square of its speed, and its flow is limited so that the water never gets more than 75% of the motor's power. One that ran when the scene or world was saved starts without the rush.
- **Touchscreens** can show the frequency (`gridHz`) and switch pumps (`togglePump`).
- **Transformers** have two sides, 400 V (the single insulator) and 10 kV (the three tall ones), and carry power either way. To the solver one is a line whose far end counts at 25 times the volts, which keeps the matrix symmetric. Its windings lose 1.5% at 63 kW, and its core 150 W for as long as it is on. The point of them is distance: twenty lamps two kilometres away lose 2.4 kW on the way at 400 V, and glow dimly; at 10 kV everything, transformers included, loses 0.5 kW.
- **Cables** (`Scene.cables`) join two terminals, also of different constructs. In the Cable mode click one part and then the other, a transformer near the side that is meant; the same again takes the cable away. They go with their parts. One reaches 40 m, and between two pylons 160 m (`PowerSpec.reach`). Between parts with three insulators three wires are drawn, but it is one cable to the solver. `Scene.cableProblem` refuses to join lines of different volts, looking through the poles. Agents use `connect_cable` (`sideA`/`sideB` 1 for the 10 kV side) and `power_status`.
- **Cables** are 50 mm² copper on the 400 V side (180 A) and 50 mm² aluminium on the 10 kV side. One that carries too much for too long burns through and is gone.
- **Not there yet.** Choosing thinner or thicker cables and drives that start a pump softly: the solver has both (`CableGrade`, `VfdSpec`), the parts do not. Limits on transformers. A turbine takes its full flow whatever is used, as if the rest were burnt in a ballast.

---

## 9. Walking

**Walk** in the toolbar stands a 1.8 m figure on what the camera looks at and puts the camera behind it, which is also how to judge the size of what is built. WASD walks (1.8 m/s), Shift runs (5.5), Space jumps, dragging looks about, the wheel brings the camera nearer until it looks from the head, and Escape stops. Building and digging work meanwhile.

- **Physics engine**: [Box3D](https://github.com/erincatto/box3d), the submodule `third-party/box3d`, pinned to a commit because it is still version 0.1 and calls its character mover experimental. It is built with `BOX3D_DOUBLE_PRECISION`: positions in the world are doubles and everything within a body is float, so nothing shakes 10 km from the origin and no origin has to be shifted. The define changes the sizes of its structs. Only `CLavaForgePhysics` includes its headers; everybody else sees `lava_forge_physics.h`.
- **Gravity**: Box3D has one gravity vector for a world, which no planet has. Its own is zero. The walker falls towards the planet's middle, and what is loose is given that force every step.
  - Each planet has its own (`VoxelConfig.gravity`, m/s² at the surface, 0.5 to 30; not saved when it is Earth's 9.81). Properties ▸ Voxel ▸ Gravity sets it. The ground is not made again.
  - `Engine.pull(at:)` is the one place that says which way is up and how hard it pulls. Of several planets only the one there counts (`Engine.world(at:)`), so floors and water stay level. Above the surface it weakens with the square of the distance from the middle.
  - Water, pipes and turbines use the surface value at every height (`lf_cms_flood_set_gravity`), and a change wakes resting water. The waves run at its speed (`LFOcean.gravity`), and moons go round at another pace from where they are (`SkySystem.setGravity`).
  - A stream's friction is Manning's, whose steady speed does not depend on gravity. So the resting rivers, worked out beforehand, look and run the same on every planet, and live stretches agree with them.
  - What somebody can lift is a weight: 90 kg on Earth, 545 kg at the Moon's 1.62.
- **What is solid** (`SolidWorld.swift`) exists only near the walker and near loose things: build parts and the scene's meshes within 40 m, as they are drawn, gate panels where they stand, but no cables or turbine rotors; and the terrain at least 8 m round.
- **Terrain** is triangles made from the field's finest cells (`collision_mesh.hpp`), 16 cells to a block, not the drawn chunks: those change with the view. Two blocks a frame are made, and all of them again after an edit. A block whose triangles an edit did not change is left alone, as taking ground away wakes what lies on it. The walker stands still when the block under it is not there yet.
- **The walker** (`lf_walker_step`) is a capsule moved by Box3D's cast and plane solver, held 0.4 m over the ground by a spring, which is what climbs steps. Steeper than 50° does not hold it. Triangles are solid from outside only, so a walker who gets buried is put on top of the ground.

- **Water** (`Engine.water(at:)`) is asked for at the feet once a frame. Where the flood has ground it answers; elsewhere the lakes and sea of the planet file, and the resting rivers. The flood runs on its own thread and partly on the GPU, so it leaves a copy of what is within 16 m of the walker and of up to 48 loose things (`water_view.hpp`) after every step, and a last one when it goes to rest.
- **Wading** is slower the deeper it is, and from the knees up the current pushes. **Swimming** starts at 1.5 m and ends at 1.3 m. The walker floats with the head out, drifts with the current and swims at 1.2 m/s, with Shift 2.2. C dives and Space comes up; under water, or looking steeply down, it swims where the camera looks. Space while swimming against an edge climbs out, if there is room to stand on it and it is not more than about 0.9 m over the water. Holding the breath is not limited.
- **The camera** stays on the side of the surface that the head is on.

The walker does not push the water: no splashes or wake. Streams in the air (particles) do not count as water.

### Loose things

**+ Add ▸ Crate** drops a wooden crate of 0.6 m and 54 kg where the camera looks, or before the walker. Any mesh can be made loose under **Properties ▸ Physics**, with what hangs on it; its density decides its weight and whether it floats (under 1000 kg/m³). On foot, a click picks up what is under the dot or before the figure, up to 90 kg, another puts it down and the right button throws it. Walking into something pushes it with up to 420 N.

- **A loose thing is a scene node** (`SceneNode.loose`), so it is selected, moved, duplicated, painted, saved and undone like any other. Its body is the convex hull of its mesh. The playing scene's transform follows the body; the authored one is where it was put, which is where Reset puts it back. Saving saves where things lie. Undoing something else about a node leaves it where it lies.
- **Steps** are always 1/60 s, whatever the frames do. With steps that change from frame to frame a pile of 300 crept for ever and never slept.
- **Sleep** (`LooseController.swift`). What lies still sleeps. Further than 30 m from the walker, or from the editor's camera and what it looks at, sleepers have no body and need no ground, so they cost nothing. After an edit to terrain or parts, or while a gate moves, they are woken a few at a time to see whether they still lie on something.
- **Water** pushes up each eighth of the box round a thing and drags it along (`buoy`). Light cubes do not float upright, as real ones do not. Near sleepers are asked a few times a second whether the water has come. Far ones are not: a flood that reaches them finds them only when somebody comes near.
- **Buried** things come out on top, as the walker does.
- Moving meshes (scripts) and gates are put where they are each frame rather than given a speed, so they wake what lies on them but do not carry it along smoothly.
- Loose things do not hold back water, and do not weigh on anything built.

The agent's `arrange` makes a box loose or fixed by its `density`, `things` lists what is loose and whether it is asleep, and `act` picks up and throws. `forge/tests/test_physics.cpp` has the rules.

## 10. Phased Implementation Plan

| Phase | Scope | Key Deliverables & Verification |
|---|---|---|
| **Phase B1** | **Core Grid, Catalog, Procedural Meshes & Serialization** (`LavaForgeCore`) | `Cell3`, `Orientation24`, `PartDef`, `PortDef`, `Construct`, occupancy & port-matching graph, procedural mesh generator for all 14 starter parts, `scene.json` round-trip. **Tests:** `LavaForgeCoreTests`. |
| **Phase B2** | **Build Mode, 3-Tier Snapping, Ghost Preview & Instanced Rendering** (`idl/forge.npidl`, `LavaForgeEngine`, `LavaForgeApp`) | `Build` toolbar, raycast + port/grid/terrain snapping (flat & planet), translucent ghost + port-ring overlay, instanced construct rendering, Undo/Redo, MCP agent commands. |
| **Phase B3** | **Port-to-Port Auto-Router & Auto-Junctions** (`LavaForgeCore` + `LavaForgeEngine`) | Bounded 3D orthogonal A* avoiding occupied cells & terrain, greedy `4/2/1` straight + elbow packing, automatic `straight → tee → cross` upgrades, live multi-part ghost preview, atomic Undo. |
| **Phase B4** | **1D Pressurized `PipeNetwork` Coupled to `HybridWater`** (`CLavaForgeCMS` + `LavaForgeEngine`) | C++ `PipeNetwork` EPANET solver, intake/outlet coupling + ballistic stream mesh & impact deposit into `LayeredFlow` / `GpuMpmSplash`, exact `2^-16 m³` ledger, `.water` v2 checkpoint (`kPipeState = 7`), live telemetry & flow overlay. |
| **Phase B5** | **External glTF Part Packs & Cross-Construct Flex Bridges** | Load `<project>/Parts/catalog.json` + `.glb` assets, flexible coupler bridging two separate planetary constructs, tank sight-glass fill & flow-direction visuals. |
