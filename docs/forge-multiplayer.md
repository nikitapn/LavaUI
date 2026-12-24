# Forge multiplayer from the first playable build

**Recommendation.** Give one server authority over the whole game,
including water. Run that same simulation in process for solo play and
for a player hosting friends. Make a separate headless executable another
way of running it. Begin with two players, one moving crate and a pool.
That small scene exercises most of the decisions that are expensive to
change later.

This proposal assumes a small cooperative game on one server. The
[dedicated server plan](forge-dedicated-server.md) targets a headless
Vulkan GPU for authoritative water across all active planets.

## The boundary to put in now

```text
Editor UI ── existing local Forge RPC ── Engine viewport
                                          │
                            input, camera, prediction, drawing
                                          │
                         commands ↓       ↑ snapshots and events
                                          │
                          in-process queue or game connection
                                          │
                              Authoritative simulation
                              ├── clock, players, commands, saves
                              ├── celestial frames
                              └── active surfaces
                                  ├── collision world and loose bodies
                                  ├── terrain, constructs and machines
                                  └── floods, rivers, lakes and pipes
```

Extract a simulation target that can load collision data and tick without
an editor, viewport, renderer, player or network. Keep pure IDs, commands,
frame math and snapshot types in Swift alongside [LavaForgeCore](../Sources/LavaForgeCore).
The simulation can depend on CMS, physics and the PLC runtime. Keep
transport and renderer dependencies at its callers. A [dedicated
server](https://dev.epicgames.com/documentation/en-us/unreal-engine/setting-up-dedicated-servers-in-unreal-engine)
can then boot exactly that target. Forge's existing
[PlayerEngine](../Sources/LavaForgeEngine/PlayerEngine.swift) presents
Vulkan frames to a host, so `--play` would still need a graphics device.

Start with three operations, even in a single process.

```text
enqueue(connection, sequence, targetTick, intent)
step() → committed tick, changes, command results
snapshot(observer, acknowledgedState, byteBudget) → updates
```

The local player goes through the same validation and result handling.
Pass immutable values across this boundary. On the server, resolve the
player from the connection. Accept movement buttons, look direction,
grab/release and targeted use/build/dig requests. Derive reach, collision,
hand pose, buoyancy, inventory and permission checks there. A client
cannot assign itself a position, water level or turbine output.

### Changes that matter while implementing loose bodies

| In the working tree | Multiplayer consequence |
|---|---|
| [SolidWorld](../Sources/LavaForgeEngine/SolidWorld.swift) owns an `LFPhysics` and nearby colliders. | Built: walkers, input, holds and helms are per player ([Players.swift](../Sources/LavaForgeEngine/Players.swift)), and the ground is the union of what all of them need. Still to do: share one per active surface. Stream the union of required collision blocks and retain support under sleepers. Disconnecting a player must leave other players' ground intact. |
| [The physics bridge](../Sources/CLavaForgePhysics/lava_forge_physics.cpp) applies impulses when a walker pushes or stands on a crate. | Step walkers in stable player order, then call `lf_physics_step` once per surface per tick. Give client prediction a query-only path that suppresses those impulses. Replaying input must never push a shared crate twice. |
| [LFLoose and LFWalker](../Sources/CLavaForgePhysics/include/lava_forge_physics.h) refer to local physics handles. | Map server-assigned entity IDs with generations to local handles. Replicate support ID, pose, linear **and angular** velocity, sleep, frame and holder transitions. Keep raw Box3D handles off the wire and out of saves. |
| A single carried category excludes carried shapes from walker queries. | Built: one holder at a time, the first who asked; a leaving player lets go. Everybody walks through what is carried. Still to do: a grab revision, and the result sent to both. Exclude only the holder's own item where appropriate. Arbitrate simultaneous grabs once, send both results and release on disconnect. Decide explicitly whether other players collide with it. |
| [WaterView](../Sources/CLavaForgeCMS/voxel/cms/water_view.hpp) is gaining multi-point coverage. | Collect all sample centres once per flood, deduplicate tiles, then publish one immutable view with a tick and terrain revision. Each walker and buoyant body reads that same view. One player leaving removes only their interest. |

### Ships

A [ship](forge-sky.md) has one pilot, who asked for the helm first. Others
standing in the cabin at take-off ride along: they keep their place in it,
may look about, and cannot walk until it stands. What lies in the cabin is
held the same way. A pilot who disconnects leaves the ship landing by
itself, and a passenger can take the helm meanwhile. Everybody aboard goes
to another world with the ship, in the same tick.

Replicate a ship with its world, engines, pilot, riders and cargo as one
record, riders and cargo by their place in it. The pilot's mouse turns it,
so predict the flown ship for its pilot too, or steering lags by a round
trip. Boarding by a jump onto a flying ship is not covered.

Use Box3D movement and sleep events to maintain an active set. A sleeping
crate gets a final acknowledged pose, then no recurring pose traffic.
Keep a spatial index of sleepers so rising water or removed terrain can
wake affected crates even when nobody is looking. An awake body may
need physics with no network observers. A new observer still needs the
resting pose.

## One clock, several rates

These are starting rates to profile. The [engine tick](../Sources/LavaForgeEngine/Engine.swift)
currently follows elapsed frame time. Its flood scheduling caps outstanding
time and uses the camera for publication. Move authoritative work to
integer ticks independent of camera, render rate and wall-clock timers.

| Work | Initial cadence | Rule |
|---|---:|---|
| Movement and rigid bodies | 60 Hz | One input slot per player per tick. Bound late and future inputs. Expire held input on silence. |
| Water and pipes | 20 Hz | One 50 ms job every three ticks. Pipes advance inside the flood job. |
| [Power](../Sources/LavaForgeEngine/PowerController.swift) and [PLCs](../Sources/LavaForgeEngine/PLCController.swift) | 10 Hz | Read committed turbine values, solve power, scan PLCs and queue actuator changes for the next interval. |
| Movement snapshots | 20 Hz | Prioritise the local player, supports, held and nearby moving objects. |
| Nearby water presentation | 5–10 Hz | Send changed tiles and flows. Include the owner's actual water sample with movement corrections. |

At a water boundary commit the previous job's water, pipe transfers,
reservoir exchanges and turbine readings together. Freeze the next
job's inputs after applying queued edits and controls. Use the last
committed water view for the three intervening movement ticks. Stamp
the view with its source tick. A terrain edit must have an explicit
effective tick shared by collision, water topology and clients.
If the job reads mutable terrain, fence the edit or give it an immutable
input. Never publish a result over newer geometry.

Initially wait at the next water boundary if required work is unfinished.
Keep network I/O responsive, count overruns and slow the simulation
under sustained overload. Never silently skip volumes of pumped water
or run the same trade twice. A stalled flood delaying the whole world
is the cost of this simple first policy. Measure it before adding
independent region clocks. A client opening a menu never pauses the server.

## Water belongs on the server

Water determines swimming, current, buoyancy, pressure, electricity and
which machines operate. Two clients running different solvers could
conserve the same volume while disagreeing about a floating platform.
Forge's [CPU/GPU comparisons](forge-water-v2.md) already show differences
in transferred volumes across seams. [Deterministic lockstep](https://gafferongames.com/post/deterministic_lockstep/)
would require much stronger agreement across all participants.

**Use GPU hybrid water for the first dedicated server.** In
[HybridWater](../Sources/CLavaForgeCMS/voxel/cms/hybrid_water.cpp) the
CPU path can deposit water directly into layers. The GPU path can send
mass through moving MPM particles and return it later. This affects
where and when water lands. Pick a backend for the world and record it
in saves. Keep CPU layered flow for small fixtures and comparisons.
Test drains, waterfalls, cave entries, in-flight particle mass and
turbine output before allowing any backend change.

Add an explicit simulation-only option to
[`lf_cms_flood_step`](../Sources/CLavaForgeCMS/lava_forge_cms.cpp).
Today the hybrid path can call `buildSurfaceInto` and `buildGrid` when
there is no graphics consumer. Skip draw, CPU mesh and optical grid
generation on the server. Keep the simulation, exchanges, physics
queries, checkpointing and bounded extraction of subscribed tiles.
Separate selecting simulation work from selecting network detail.
A remote pump must continue to drain its reservoir with zero viewers.

### What crosses the network

- **World baseline.** Match immutable terrain, recipe and part catalog
  content IDs. Send relevant edited pages, constructs, sleeping bodies,
  reservoir levels and tile topology with revisions. Keep complete
  solver state in server checkpoints.
- **Near water.** Key tiles by surface, volume, cube face, level and
  tile coordinates. A baseline identifies floors, ceilings and ordered
  layers. Send quantized depth and two tangential flow components for
  changed layers, including newly dry cells. Include topology revision,
  sample tick and tile sequence. Replacing or retiring a tile requires
  acknowledgement or repair. A missing update never means dry.
- **Far water.** Send lake levels, river discharge, coarse flood extents
  and outlet activity. Generate ripples, foam and visual spray locally.
  Build a client mesher from received columns. Never let visual particles
  add authoritative water. Keep optical grids, GPU buffers and solver
  particles off the gameplay connection.
- **Corrections.** Include depth, flow, swimming state and support motion
  in the local player's snapshot. Prioritise these small records above
  bulk water. Clients can wade while a detailed surface is catching up.
  If coverage is unknown, retain the last valid sample briefly and
  request repair. Distinguish it from a known dry column.

### Measured payload for a breach

The [standalone probe](../Benchmarks/forge-water-network.cpp) uses the
[wall-hole tank fixture](../Sources/CLavaForgeCMS/tests/test_layered_flow.cpp).
It drains a 34,848 m³ tank for five simulated seconds on the CPU. The
observer sees nine fixed 16 × 16 tiles across the outlet. Each column
has four layer slots, each with three signed 16-bit values at centimetre
and centimetre-per-second resolution. The fixture uses fixed geometry,
zeros samples at or below 1 cm and compresses each tile with Zstd level 1.

| Publication rate | Raw full view | Changed tiles, independent | Changed tiles, previous-sample deltas |
|---:|---:|---:|---:|
| 20 Hz | 1,105,920 B/s | 58,448 B/s | 42,837 B/s |
| 10 Hz | 552,960 B/s | 29,398 B/s | 24,767 B/s |
| 5 Hz | 276,480 B/s | 14,892 B/s | 12,537 B/s |

Start with independent tiles at 10 Hz nearby. In this scene the
optimistic delta saves only 4.6 kB/s per observer at that rate.
Eight such observers would cost about 235 kB/s outbound for the
independent water payload alone. Encode a common tile once for all
subscribers. Each connection still pays its own bandwidth.

These are payload sizes, excluding initial state, headers, repair,
topology, other players and loss. The delta column assumes immediate
receipt of the previous sample. A noisy four-layer cave may be much
larger. The largest independent update here was 849 bytes. A raw tile
is 6,144 bytes. Design for both. Two Ryzen 7 5800H runs measured 3.35 ms
and 2.33 ms at the 95th percentile for the solver alone over 100 steps. This does
not establish total server capacity or GPU parity.

To reproduce with the standard Linux Meson debug build, from the root
run the following in Bash. This reuses the CMS test objects. No server,
graphics device or network connection is needed.

```bash
ninja -C build Sources/CLavaForgeCMS/cms_tests
objects=build/Sources/CLavaForgeCMS/cms_tests.p
c++ -std=c++23 -O2 -pthread -D_GLIBCXX_ASSERTIONS=1 -D_FILE_OFFSET_BITS=64 \
  -ISources/CLavaForgeCMS -ISources/CLavaForgeCMS/include \
  -Ithird-party/{unordered_dense,vma,hlslpp,glaze}/include \
  -Ithird-party/tracy/public -Ithird-party/taskflow \
  Benchmarks/forge-water-network.cpp "$objects"/voxel_*.o \
  "$objects"/.._CLavaVma_vma_impl.cpp.o -lvulkan -lzstd -lxxhash \
  -o build/forge-water-network
build/forge-water-network
```

## Connections and replication

Try the existing NPRPC Swift bindings over native QUIC first. Keep the
[editor IDL](../idl/forge.npidl) local. A separate game interface should
expose only session, input, approved actions and replication. Keep editor
file access, native script loading, agent commands and device control
out of the game service. Authenticate sessions, enforce permissions,
bound message sizes and limit action rates before public hosting.

The sibling NPRPC checkout inspected at `0284b6d` routes Swift
`sendUnreliable` through `CNprpc/nprpc_bridge.cpp` and
`RpcImpl::send_unreliable` to the session datagram path. Its
`src/quic/quic_ngtcp2.cpp` caps the entire NPRPC frame at 1,286 bytes
before any smaller peer limit. The RPC wrapper discards the send
boolean. Measure the encoded frame including headers and test actual
delivery both ways. [QUIC datagrams](https://www.rfc-editor.org/rfc/rfc9221.html)
cannot be fragmented by QUIC and share congestion control with streams.
Budget bulk transfers so movement still gets through during a late join.

| Delivery | Contents | Handling |
|---|---|---|
| Fresh datagrams | Held movement, aim, input edges | Sequence by player, repeat recent samples, consume each edge once and acknowledge the last processed input. |
| Fresh datagrams | Nearby poses, sky clock corrections, small water updates | Reject stale records by entity or tile revision. A newer packet for a different entity cannot supersede this one. |
| Reliable control | Spawn/despawn, grab result, sleep/wake, frame transfer, build, terrain and device edits | Give operations unique IDs. Deduplicate retries, validate expected revisions and return the committed tick or rejection. |
| Rate-limited reliable streams | Join state, topology, oversized tiles and repairs | Bound queues, coalesce obsolete pending tiles and cancel transfers for departed regions. |

Independent updates still need loss recovery. Keep the latest changed
tile pending until the client acknowledges applying it or a newer one.
A flood that dries up and sleeps may never send another change. Use
bounded retries and reliable repair. If adding [delta compression](https://gafferongames.com/post/snapshot_compression/),
reference only an acknowledged baseline still retained by both sides.

### Hiding latency

Predict only the local walker initially. Save input history, movement
state, sampled water and support poses. On correction restore the server's
walker, discard processed inputs and replay the rest using the same
fixed-step mover. Include spring, swim, climb, grounding, filtered depth
and support ID alongside position and velocity. Correct simulation
immediately and smooth the visual offset. If a terrain edit invalidates
the replay history, resynchronise from a valid baseline.
See [client prediction and reconciliation](https://www.gabrielgambetta.com/client-side-prediction-server-reconciliation.html).

Render other players and loose bodies from a short
[interpolation buffer](https://gafferongames.com/post/snapshot_interpolation/).
Keep a player standing on a crate and the crate on the same visual
timeline. Preview a grab with a local hand animation. Only the server
can grant the hold, move the real crate or wake the stack. A rejected
grab clears the preview. Never roll back the flood, PLC or other
players to service a late input.

### Planets, interest and joining

Keep [surface coordinates](forge-orbits.md) on the wire. Identify a
pose by frame ID, transfer revision, tick and local pose. For the
[current Kepler sky](forge-sky.md) send the orbital configuration,
epoch, speed and clock corrections. Clients can evaluate it locally.
If gravity later changes trajectories, replicate centre states. A
transfer atomically replaces frame, pose and both velocities. Discard
old-frame packets and interpolate across the boundary only in common
coordinates. An orbit never dirties every object on a planet.

Index entities and dirty tiles by surface and local cell. Build shared
lists once and subscribe each observer to nearby cells plus explicit
dependencies such as a remote panel's readings. A player on another
moon needs the planet's coarse appearance. They rarely need individual
crates or flooded cave columns. Separate static baselines from active
updates as in Epic's [replication graph](https://dev.epicgames.com/documentation/en-us/unreal-engine/replication-graph-in-unreal-engine).

For a join or reconnect, pin a consistent baseline at tick T, retain
subsequent changes, stream the spawn region first, then apply changes
after T before enabling input. If history expires, restart the affected
region from a newer baseline. Gate poses on spawn and topology revisions.
Persist authoritative checkpoints including water, pending exchanges,
machine state, clocks, support relationships and entity generations.
Network tiles are too lossy to restart the solver.

## First playable test

1. Run two independent players through in-memory connections to one
   simulation. Have them grab the same crate on the same tick. Check
   one winner, one physics step, no duplicate impulse and correct release
   when the winner disconnects.
2. Run the same test with a headless process and two QUIC clients.
   Add 100 ms round-trip latency, jitter, reordering and 2% loss. Track
   input acknowledgement age, correction distance, tick times, bytes by
   message type and oldest pending water revision.
3. Put the players in separate flooded areas. Open a gate upstream,
   float a sleeping crate, power a turbine and have a third player join
   mid-breach. Drop the last dry-tile packet deliberately. Check matching
   final state, conserved water and no stale pools.
4. Leave the factory running with no viewers, land on another body,
   return, then restart from a checkpoint. Verify stored water, PLC
   state and sleepers. Compare work counts with a stationary planet.

Defer distributed worlds, host migration, full rigid-body prediction
and elaborate compression until these tests expose a need. The critical
early decisions are who may mutate state, when changes commit and how
to enumerate the changes since a given tick.
