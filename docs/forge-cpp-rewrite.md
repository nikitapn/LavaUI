# Rewriting the Forge runtime in C++

**Decision.** Move the simulation, game client, dedicated server and editor
engine to C++23. Keep the editor and application UI in Swift. Preserve
existing projects and the Swift script SDK. Finish the rewrite before
adding gameplay: new features wait, and the Swift engine only gets fixes
until the C++ one replaces it behind the existing process boundary.

**First deliverable.** Run two players and a crate on a floor in a
headless C++ test. Both ask for the crate on the same tick. The first
valid request wins, both players get a result, disconnect releases the
crate and the world steps exactly once.

This is built: [forge](../forge) with its tests for
[players](../forge/tests/test_players.cpp) (stage 1 below) and
[terrain, water and power](../forge/tests/test_world.cpp) and the
[lakes, sea and rivers](../forge/tests/test_lakes.cpp) of a planet, whose
water is traded with the flood. A world is opened from an
[editor's scene](../forge/tests/test_scene.cpp), and says what of it it
leaves out: pipes, moving gates, programs, touchscreens, and
meshes that are no boxes.

It can be looked at (stage 3): [client](../forge/client) draws a world from
its `Changes`, and [engine](../forge/engine) is the program around it, with
the [agent](../forge/engine/agent.cpp) and the peers of `forge.npidl`. The
Swift app runs on it when `LAVA_FORGE_ENGINE` names it: walking, the camera,
pause, reset and the numbers over the picture work, and what comes with a
later stage says so. The
[sky](../forge/include/forge/sky.hpp) is the first part of stage 5: its time
follows from the tick, so guests are told of it once. A scene can have
[several worlds](../forge/tests/test_worlds.cpp). Each has its own ground,
water and solver, and every place is in the space of one of them, by its
`WorldId`: so what lies on a moon costs nothing while the moon flies. Another
world shows in the sky by a picture of its own, and the camera is carried over
to the one whose ground is nearest. [Ships](../forge/simulation/ships.cpp) go
from one to the other with who and what is in them, all by the ids they had.
In flight those have no bodies: they keep their place in the cabin. A ship
nobody flies lands by itself, and a pilot who was cut off comes back into it.
Who flies [guesses ahead](../forge/simulation/flying.hpp) as somebody on foot
does. Nobody can walk about in one that flies, nor board it by a jump. What is
left of stage 5 are physical orbits, as a mode of their own.

[run-forge-cpp.sh](../run-forge-cpp.sh) builds it optimised and starts the
editor on it.

Stage 6 has begun with [building](../forge/simulation/building.cpp): parts go
up and come down while the world runs, by its owner or by a player's hands, and
nothing is built twice in one place or through somebody. A construct's grid is
cut into pieces of 8 m, each a thing of the world, so one wall does not make a
town again nor tell all of it to everybody. Gates take their time and move what
is solid with them. Pumps, valves and tanks work, and a tank that is taken down
leaves its water behind. Server and guests need the same parts.json.
[Controllers](../forge/simulation/programs.cpp) run too: a program is compiled
by `stc` in a process of its own, with limits, while the world goes on, and is
run ten times a second for as long as it has power, with so many steps a time.
Its state goes into a save, so nothing is compiled again. A guest asks how a
program does rather than being told all the time. [Where a part goes](../forge/include/forge/snap.hpp)
that somebody points at is worked out from what is shown, alike for a guest,
the owner and the agent. [Pipes](../forge/include/forge/lay.hpp) are laid from
one place to another round what is there, and walls in rows, all of it or none.
[Touchscreens](../forge/include/forge/screen.hpp)
show what the world works out for them and do what their buttons say, alike for
everybody; the app's builder changes them, and its laptop the programs
([desk](../forge/engine/desk.hpp)). The laptop has a controller of its own, which
is nowhere and always has power; it is not saved, and not there on somebody
else's server. The app's
[build tool](../forge/engine/builder.hpp) works in all its modes, also for a
guest and while the world stands still, with undo. A part that was taken away
comes back under its old number, and with it what it was set to, its cables,
its screen and its program with all it remembered; not the water of a tank.
The [brush](../forge/engine/brush.hpp) digs, fills, paints, stamps models,
pours water and sets springs, with undo of all but the water; only in a world of
one's own, so stamps and undo are not sent to guests.
Boxes, crates, spheres, planes, lights, lava lamps, cameras, ships and models out of .glb and .gltf files are
[arranged](../forge/engine/arranger.hpp) by the handles, the scene's list and
its properties, with undo. Their colours, metal, glass and glow are part of the
world, so guests see them too. Of a model they get the shape, and the name, size
and hash of its file: who has the same one in the project or its `Assets` sees
the pictures on it. Who moves a group moves what hangs on it: the world keeps all places
in its own space, and only knows what hangs on what. The Swift scripts of a
project run too (`forge/engine/scripts.cpp`, the same libraries): they move and
paint what is seen, and nothing of the world, so people bump into a thing where
it was put and guests do not see it move. The wax of a lava lamp
is moved by whoever looks at it: a server only says what lamp it is.
Worlds are added, duplicated, taken away and given other ground by
[putting the scene away](../forge/engine/engine.cpp), changing its file and
opening that: a second or so, eight for the rivers example in a debug build.
The folder it was put away in is what undo goes back to: such steps can be undone
one after the other, but not what was arranged between them. A duplicate has
what was dug and the water, and nothing that stands on it. A world cannot be
moved: the sky does that. Gravity changes at once.
Ray tracing is switched by a second renderer, into which the world goes by a
save, as its water is on the GPU by way of the first.
[Saving](../forge/simulation/scene_save.cpp) writes the world back into the
scene.json it came from, which both engines open: only what can have changed is
replaced, and what is not known here stays as it was. It does not keep who is
in the world, nor how a ship was flying: that is what a saved world is for. [Parts look](../forge/client/part_models.hpp)
as they do in the editor: shapes made by the names in parts.json, the .glb
models, and walls of one piece of the grid as one mesh. [Tests](../forge/tests/test_engine.py) drive the running
program and look at its pictures.

Several can be in it (stage 4): [net](../forge/net) and
[LavaForgeServer](../forge/server/main.cpp). What happens once (a crate made,
the ground dug, an answer) goes the ordered way. Where things are, and the
water by tiles of 16 by 16 columns, goes as datagrams, and is owed to a player
until a packet that held its newest state is acknowledged: so the last tile to
dry up arrives too. A player's own walking is guessed at once and corrected.
[Tests](../forge/tests/test_net.cpp) run it with latency, reordering and loss,
and [over QUIC](../forge/tests/test_quic.cpp). The levels of the lakes and what
is missing in the rivers go the ordered way: all of it to who comes, and then
what changes. Who comes back is where they went from, known by a key that only
they and the server have, also once the server went on from a save. A player
is told of what is [near them](../forge/net/nearby.hpp), the farther the larger
it is, by cells that they watch: so a tick costs as much as is seen, not as much
as there is. The world itself goes on everywhere the same. Digging, lakes and
rivers are told to all, which is cheap so far: only the owner digs, a cut is
30 bytes, and a river that dries up 41. Once players dig, cuts are to wait until
somebody comes near, with those before them that they overlap. Not sent yet: flying drops.
[A benchmark](../forge/tests/bench_net.cpp) has the numbers of a large world.

This is the target architecture. The Swift engine remains the working
implementation today. Other new target names, interfaces and library choices
below are proposed.

## Why move the whole runtime?

Follow one crate through [LooseController.swift](../Sources/LavaForgeEngine/LooseController.swift).
The engine finds loose nodes, reconciles them with a dictionary, selects
colliders, samples water, builds an array of forces and steps Box3D.
It then calls `lf_loose_get` for each instantiated body and copies results
back into the playing scene. A grab, a ship transfer and a network update
must all agree on which crate that is and when it moved.

Put those decisions under one owner. Keep the crate alive when its
physics handle is released, when it changes planets and when nobody is
watching. Give rendering, replication and saves the committed changes.
This also lets the dedicated server run the same world without a viewport.

We have no measurement attributing the cost of this loop to Swift or
the C ABI. A literal C++ port would still scan sleepers. Track bodies
visited, queries, copies and bytes alongside time as each system moves.

## Where the boundary goes

```text
Swift                                   C++ processes
LavaForgeApp  ── local forge.npidl ──►  LavaForgeEngine
LavaBakedScene ── ScenePlayer ───────►    editor tools and scene playback
                                         client, prediction and Vulkan drawing
                                           │ commands ↓   ↑ committed changes
                                           ├─ local queue ─► hosted simulation
                                           └─ game QUIC ──► LavaForgeServer
                                                              simulation
                                                              Vulkan compute
```

Solo play and hosting run an authoritative simulation in the engine.
A remote client holds a replica and prediction history. A dedicated
server runs without an app, compositor, graphics queue or Swift runtime.
The existing `--play` mode draws scenes for other apps and still needs
a renderer. It remains a separate entry point from the server.

The standalone client embeds [Swift game UI](forge-game-ui.md) in its
process. C++ supplies presentation state and routes actions. LavaUI
emits draw lists for Canvas on the client's Vulkan device. The editor
continues to own its overlays in the app process.

| Proposed target | Owns | Dependencies |
|---|---|---|
| `ForgeModel` | IDs, units, frame math, scene records, commands and committed change types | Plain C++ data and math |
| `ForgeSimulation` | World registry, tick, player actions, physics, terrain, water, machines and checkpoints | Model, physics bridge, CMS and PLC runtime |
| `ForgeNet` | Session binding, input sequencing, observer state, codecs, budgets and repair | Model and C++ NPRPC |
| `ForgeClient` | Replica, shared movement prediction, interpolation, cameras, mesh and instance caches | Model, shared movement code, CMS queries and renderer |
| `ForgeGameUI` | Swift HUD, menus, player tools and interactive displays | LavaUI and a local C interface to the client |
| `LavaForgeServer` | Headless device, scheduling, network and persistence services | Simulation and Net |
| `LavaForgeEngine` | Local RPC, scene editing, undo, script hosting, agent, playback and optional hosting | Client, Simulation and Net |

Keep the simulation callable with a command batch and an integer tick.
It can run tests with no network or GPU on a dry fixture. The executable
owns wall-clock pacing. Extract the shared mover against a query interface
so client replay cannot apply impulses to the authoritative world.

### What stays of LavaForgeCore

One owner for each rule, so that none is written twice.

| Part | Owner |
|---|---|
| Grid, snapping, pipe routing, pipe networks, power, signals, sky, scene records | C++. The Swift versions go with the Swift engine. |
| Part definitions: size, ports, hydraulics, power | [parts.json](../Sources/LavaForgeCore/Resources/parts.json), which both read: compiled into the Swift programs, a file for C++. |
| Parts list, search, thumbnails, inventory | Swift, for the editor and the game UI. Quantities and permissions come from the world. |
| HMI layout editing, lamp clip editing | Swift. The layout and clip formats are shared; C++ reads, hit-tests, draws and plays them. |

Move a file only with its last Swift user, and leave the app without
rules of its own about what can be built or connected.

Use [Meson](../meson.build) for the C++ targets and SwiftPM for the app
and SDK. Start with a standalone simulation test target. Add a server
build path that can configure without building the compositor or finding
its desktop dependencies. Reuse the existing CMS, renderer, Box3D and
STVM sources. Keep Box3D headers inside [CLavaForgePhysics](../Sources/CLavaForgePhysics)
and build both sides of that bridge with `BOX3D_DOUBLE_PRECISION`.

## One world, several kinds of identity

Start with EnTT as a private registry in `ForgeSimulation`. Pin and test
the dependency in the first implementation change. Keep its handles and
storage layout private so the file, RPC and replay formats can evolve
independently. Use explicit tick phases before adding a job scheduler.

| Identity | Lifetime |
|---|---|
| Authored node or part reference | Survives scene edits, save and reload. Existing editor selections, scripts and undo use these IDs. |
| Entity ID with generation | Assigned by the authority. Survives sleep, physics eviction, frame transfer and checkpoint restore. Reject stale generations after reuse. |
| Frame ID | System, body centre or rotating surface. Shared by local poses, spatial indices, terrain and water. |
| Registry, physics and GPU handles | Local to their owners. Rebuild on load or device replacement. Keep out of saves and network messages. |

Maintain explicit mappings. A spawned player need not have a scene node.
A construct can have thousands of grid parts under one entity. Give an
individual machine an entity when it needs an independent lifetime or
behaviour. Preserve part references for wiring, pipe connections and
selection. Keep voxel bricks, mesh triangles, water columns, particles
and structural cells in their existing specialised stores.

### A crate on a moving moon

1. Spawn the crate with a double-precision local position, orientation,
   surface frame, collider description and optional buoyancy. Create a
   solver body when it enters the active collision region.
2. While active, Box3D integrates the body. Consume movement and sleep
   events through the bridge after the step. Commit pose, linear and
   angular velocity and support together. Record explicit teleports,
   wakes, creation and removal even when no movement event arrives.
3. On sleep, publish the final pose and remove the crate from the active
   list. Retain its local bounds and support in the surface index. A
   distant body can relinquish its solver handle. A nearby mover must
   restore that collider before contact.
4. Advancing the moon changes its frame once. It causes **zero crate
   visits, transform writes, collider rebuilds or replication updates**.
   Cameras compose frame and local transforms at the point of use.
5. A changed water tile, removed support or swept mover queries the
   affected local bounds and wakes candidates. Visibility never decides
   whether an awake object runs.
6. Carrying the crate aboard a ship preserves its ID. Commit the ship,
   riders and cargo together on transfer. Convert both velocities including
   frame rotation, change the transfer revision and reject late poses from
   the previous frame. Prepare destination collision coverage first.

Preserve the [current Kepler sky](forge-sky.md) for existing scenes.
Introduce explicit frame ownership before changing orbital dynamics.
Legacy scene offsets used to separate worlds have no physical meaning
in the new system. Import bindings explicitly and test the old views.
The [orbit plan](forge-orbits.md) covers integration, contact frames,
transfer equations and numerical tests for physical systems.

## What happens on a tick

One simulation thread owns mutations. Network and editor threads enqueue
commands. Workers take immutable inputs tagged with the world, tick and
source revisions. Discard obsolete work on reset. Apply structural changes
at defined phase boundaries so iteration order cannot decide a grab.

1. Commit due GPU water results, pipe exchanges and turbine readings
   together every third tick. All players see the same view. A dedicated
   server waits at the boundary for late results. A solo or hosted game
   goes on with the last committed view and [lets water lag](#late-water).
2. Resolve due commands in recorded server acceptance order. Validate
   against the current state, deduplicate retries and report the applied
   tick or rejection. Commit compatible terrain and collision revisions.
3. Every sixth tick solve power and scan PLCs. Freeze inputs for the next
   water interval when due. The flood worker already advances pipes.
4. Advance celestial frames and prepare the union of collision coverage
   for players and active bodies. Apply ship controls, buoyancy and
   walker input in stable order. Step each active surface once at 60 Hz.
5. Consume body events, resolve support, cargo and transfers, then publish
   one immutable change set. Track local pose changes separately from frame
   changes. Checkpoint only at consistent boundaries.

Use the [dedicated server schedule](forge-dedicated-server.md) for GPU
publication and restart. Headless water needs compute and bounded physics
readback. Collision still needs terrain geometry. Initially reuse the
existing collision path and test support, seams and edits before considering
a cheaper mesh. Omit viewport LOD, optical grids and water draw meshes.

### Late water

On a player's own machine drawing and water share a GPU. Most steps take
some 10 ms of the 50 ms there are, but the first one after loading or a
large terrain cut has taken up to several seconds. Stopping the world for
that would freeze somebody who is only walking by.

- **Solo and hosted games.** Ticks go on. Water keeps a clock of its own,
  which falls behind and is not caught up: water runs slower for a moment.
  Buoyancy, turbines and pipes read the last committed view. An interval
  is still computed once, committed whole and its exchanges applied once.
  After ten seconds without a commit report the flood as failed and stop it.
- **Dedicated servers.** Hold simulation time at the boundary. Late water
  there means that the machine is too small, and should be seen.
- Both are one option of the simulation, so tests run either. Checkpoints
  store the water's tick beside the world's.

### Delivery to clients

Use the same commands and results in memory and over C++ NPRPC. Bind
players to sessions on the server. Keep the local editor interface private.
Use a separate game IDL for player intent, authoritative results and state.

- Send recent inputs and replaceable poses as bounded QUIC datagrams.
  Check the encoded size including headers. A larger discovered path MTU
  for streams does not raise the application datagram budget.
- Use reliable messages for lifecycle, sleep, grab results, frame changes
  and edits. Rate-limit join data and large water repairs on reliable
  streams. Keep per-observer acknowledgements so one client receiving a
  change cannot clear it for another.
- Build interest from surface cells and explicit dependencies. Late joiners
  need resting poses. Keep final dry tiles and sleep transitions pending
  until acknowledged or superseded. Reconcile local motion against the
  authoritative tick and interpolate remote poses.

The [multiplayer plan](forge-multiplayer.md) defines loss tests, prediction
and bandwidth experiments. Measure update age during a bulk join alongside
download throughput.

## Compatibility during the rewrite

Build the C++ engine as a binary of its own and start it with
`LAVA_FORGE_ENGINE`, which [EngineLink](../Sources/LavaForgeApp/EngineLink.swift)
and [LavaBakedScene](../Sources/LavaBakedScene/BakedScene.swift) already
read. The Swift engine stays the default until cutover. Work on copies of
projects until saving is finished, and never let both write the same one.

| Contract | What the C++ engine must preserve |
|---|---|
| [Editor RPC](../idl/forge.npidl) | Generate C++ peers alongside Swift in [gen_stubs.sh](../scripts/gen_stubs.sh). Keep `--viewport`, `Hello`, `ForgeEngine`, `ForgeViewport`, `ScenePlayer` and parent shutdown. Dispatch calls onto the owner thread. |
| Viewport | The app owns compositor attachments. Keep dma-buf generations, sync files, reply before reuse, preview camera, resize, renderer replacement and crash recovery. |
| [Scene files](../Sources/LavaForgeCore/SceneFile.swift) | Read existing JSON defaults, node IDs, asset paths, script bindings and terrain overlays. A scene that is loaded and saved keeps everything it had. Refuse destructive saves of unsupported content. |
| Play and edit | Keep authored data, undo history and running state distinct. Reset restores authored state. Use explicit commands for edits during play. |
| [Swift scripts](../ForgeSDK/Sources/CLavaForgeScriptABI/include/lava_forge_script.h) | Preserve the C ABI, parameter discovery, callback lifetime and hot reload. Destroy instances with their original table and keep loaded Swift images mapped as [ScriptHost](../Sources/LavaForgeEngine/ScriptHost.swift) does. |
| Checkpoints | Version separately from authored scenes. Store entity generations, clocks, frame state, supports, machines, pending exchanges and full solver water state. Restore supports before sleepers. |

Keep Swift scripts available for trusted local projects and playback.
Their per-frame writes must stay outside multiplayer authority. Flag
projects that depend on those writes for gameplay before hosting. Port
those rules to fixed-tick systems or design an explicit server script
contract separately. Never accept native libraries from game clients.

## Migration and acceptance

Each stage leaves a runnable program or test. Do not replay the Swift
engine against the C++ one: it is not the measure of what is right. Test
what the game should do, and take the numbers that are already known to be
right from the [physics](../Tests/LavaForgePhysicsTests),
[core](../Tests/LavaForgeCoreTests) and CMS tests.

| Stage | Deliverable | Evidence before moving on |
|---|---|---|
| 1. Dry simulation | Meson test, registry, one surface, fixed clock, loose body and two walkers. Physics bridge and PLC runtime in Meson. Use [Players.swift](../Sources/LavaForgeEngine/Players.swift) and [SolidWorld.swift](../Sources/LavaForgeEngine/SolidWorld.swift) as references. | Run the opening grab test, reverse arrival order, retry a request and reuse a destroyed slot. Check one winner, one impulse at most, no stale grab and correct release. |
| 2. World and water | Import the first playable fixture, run CMS collision and GPU water headlessly, restore a checkpoint. Bring over the minimal turbine and power path for the server test. | A flood wakes a crate and drives a turbine with zero viewers. Restart conserves water and applies each exchange once. Verify zero draw work. |
| 3. Agent and first picture | C++ peers from `forge.npidl`, the [agent](../Sources/LavaForgeEngine/ForgeAgentServer.swift) with players, scene, screenshot and tick commands, and the viewport drawing the stage 2 world. | Drive the running program through the agent: walk, carry, look at the picture. Every later stage is checked this way as well as by tests. |
| 4. Multiplayer | Two C++ clients against the same simulation locally and over QUIC. Add prediction, late join and repair. | Run with latency, reordering and loss during bulk transfer. Drop the last dry tile. Check eventual agreement and no duplicate impulses. |
| 5. Worlds and ships | Port the sky, ships, cargo, local spatial indices and frame transfers. Add physical orbits as a separate mode. | Preserve legacy sky views. Fly to a moon, disconnect the pilot and return. Check transfer continuity, preserved IDs and zero work per sleeper from orbit motion. |
| 6. Factory and persistence | Port construction, snapping, terrain edits, pipes, power, PLCs, signals and HMIs. Finish save and restart coverage. | Reload a running factory, exercise a gate remotely and check device outputs, wiring and water balance. |
| 7. Editor and player | Complete the scene tools, scripts, baked playback, the rest of the agent and embedded game UI. | Run the Swift app on the C++ engine. Check edit, undo, reset, save, hot reload, preview, device switch and restart. Run the [game UI tests](forge-game-ui.md#delivery-and-verification) and inspect rendered output. |
| 8. Cutover | Package the C++ binary as `LavaForgeEngine` beside the app. Update build wrappers, CI and guides. | Verify a clean installation, both launch modes and standalone server. Keep a known-good old binary and original saves for rollback. Remove superseded Swift runtime code then. |

Start collecting fixtures now from [ForgeDemo](../Examples/ForgeDemo),
[ForgePlanet](../Examples/ForgePlanet), [ForgeWater](../Examples/ForgeWater)
and [ForgeRivers](../Examples/ForgeRivers). Reuse the
[core tests](../Tests/LavaForgeCoreTests) for expected transforms, clocks,
power, signals, parts and file semantics. Check discrete events exactly
and floating-point quantities with a tolerance that is written down.
Keep compatibility tests for the Swift consumers after cutover.

For performance runs record hardware, scene, seed, commands and tick
range. Measure p50/p95/p99 tick time, GPU wait, body visits, active count,
spatial queries, bytes copied and per-client backlog. Run the same replay
without a viewport and at 30 and 144 FPS. Hold the awake population fixed
while growing the sleeping population. A flat count of visited bodies on
an idle surface is stronger evidence than a faster small demo.
