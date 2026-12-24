# Forge orbits and local physics

**Design proposal.** A player can build a factory on a spinning moon,
leave a crate on its floor, fly to an asteroid and return. During the trip
the moon orbits its planet and both travel around the Sun. The factory
keeps its grid coordinates. The crate stays asleep until something
disturbs it. A telescope on another planet can still see both move.

**Advancing an orbit or a spin must do zero work per resting object.**
Advance the celestial bodies, keep surface simulation in coordinates
fixed to each body, and convert between frames at the point of use.
This rule covers terrain, colliders, spatial indices, water, cables and
render groups as well as rigid bodies.

## Two frames per celestial body

Use a system-wide inertial frame with its origin initially at the centre
of mass and its axes fixed relative to the stars. Give each body a
non-rotating frame at its centre of mass and a rotating surface frame
with the same origin. The centre frame accelerates with the body. A
moon follows the motion of its planet's centre without inheriting the
planet's daily rotation.

```text
System
├── Sun centre
│   └── Sun surface
├── Planet A centre
│   ├── Planet A surface → terrain, sea, port, walker
│   └── Moon centre
│       └── Moon surface → mine, parked ship, sleeping cargo
├── Planet B centre
│   └── Planet B surface
└── Asteroid centre
    └── Asteroid surface → rock mesh, landing pad
```

The tree describes useful coordinates. Gravity acts across branches.
The orbit solver publishes each centre's system state once. Derive a
moon's offset from its planet by subtraction if requested. Never add
the planet's displacement a second time. Changing the displayed primary
of a captured asteroid leaves its trajectory continuous.

Every simulated object has one owner frame. Identify frames by stable
body ID and kind (`centre` or `surface`), plus a distinguished `system`.
Within a frame, keep Forge's existing scene hierarchy and construct grids.
A frame is a rigid transform with no scale. A mesh may be scaled within it.
Put the offset of an irregular asteroid's model from its centre of mass
on the mesh node.

## Orbital motion

Use metres, seconds, radians and doubles throughout the orbital solver.
For each body store position, velocity and the gravitational parameter
`μ = GM` in m³/s² at a common epoch. Store the initial surface orientation
and spin vector separately. Derive constant spin from elapsed simulation
time, reducing the angle before evaluating the rotation. A tilted or
retrograde spin works on any body. Tidal locking would need its own
orientation law with a matching angular velocity.

Start with Newtonian N-body gravity. The Sun, planets, moons and any
massive asteroids accelerate one another. Even the Sun can move.
Small asteroids and ships can be test particles, accelerated by all
sources without exerting a force back on them. A landable asteroid
that attracts ships should be a source. Either kind can own a surface.
With S point sources and T free test particles the orbital force
calculation costs O(S² + ST) per step. Surface objects stay out of
those two lists.

```text
dij = Xj - Xi
ai  = sum over sources j ≠ i of μj dij / |dij|³

Vhalf = V(t) + a(X(t)) h/2
Xnext = X(t) + Vhalf h
Vnext = Vhalf + a(Xnext) h/2
```

Use a fixed-step leapfrog integrator (kick, drift, kick). Evaluate each
source pair together in stable ID order, with equal and opposite forces.
Drift all bodies before evaluating the second kick. Use the same source
positions for every ship. Start with one shared step for flight, orbits
and local physics. Pick it to resolve the fastest encounter and contact,
then verify it by halving the step. A planet's orbital period alone says
little about the step needed near a small moon.

An author can specify a position and velocity relative to a primary at
the epoch. Resolve those once, then subtract the massive bodies' common
centre-of-mass position and velocity. For an isolated circular pair
separated by `r`, the transverse relative speed is
`sqrt((μ₁ + μ₂) / r)`. Other initial velocities allow eccentric or
escaping trajectories. A circular initial estimate in a system with
other bodies will acquire perturbations.

Keep the tick number and step duration on the simulation clock.
Pause freezes that clock. Render from a common interpolated time for
the camera, surfaces, free objects and lights. Time acceleration runs
more fixed ticks within a budget. Limit the achieved rate when the
budget runs out. Never skip a landing or integrate a contact over a
single long display frame. Detect swept approaches before reaching
the point-mass singularity. Stop and report intersecting celestial
bodies until the engine supports impacts between them.

## Changing frames

Let `X, V, A` be the frame origin's system position, velocity and
acceleration, `R` the rotation from local axes to system axes, and
`Ω` its angular velocity in system axes. For a body's centre of mass
use local position `r`, velocity `u`, orientation `q` and angular
velocity `w`. Both velocities are relative to the local frame.

```text
local → system                         system → local
p = X + R r                            r = Rᵀ (p - X)
v = V + Ω × (R r) + R u                u = Rᵀ (v - V - Ω × (p - X))
Q = rotationQuaternion(R) * q          q = inverse(rotationQuaternion(R)) * Q
W = Ω + R w                            w = Rᵀ (W - Ω)
```

Use source and destination states at exactly the same instant. For
nearby points sharing a frame, cancel the common transform before doing
arithmetic. Adding a centimetre to an astronomical position and then
subtracting that position can lose precision even in doubles.

For example, take a body with a radius of 10 km that spins eastward
once every two hours. A ship landed on its equator has zero local
velocity. At release its system velocity is the centre's orbital
velocity plus **8.727 m/s eastward**. Dropping the cross product
produces a sideways kick at takeoff and again at landing.

### Flight and landing

1. A surface owns the ship while it is landed, taxiing or flying near
   terrain. Waking a body keeps it in the same frame. A dropped crate
   and the floor below it still share a solver.
2. Transfer a departing ship to free flight once it clears the outer
   boundary of the body's contact region and has no external contacts
   or attachments. Keep its system state in doubles. Gravity continues
   to include every source as the nearest body changes.
3. For arrival, sweep the relative trajectory against each candidate's
   bounds, allowing for rotation, ship size, speed and terrain streaming
   latency. Preload the destination colliders. Enter at an inner boundary
   outside possible contact. Separate entry and exit distances prevent
   repeated transfers. Use actual terrain bounds for irregular bodies.
4. Prefer a tick boundary for transfers. If a crossing needs a substep,
   split the ship's step and sample the celestial trajectory at the
   crossing time. Advance the remaining interval once in the destination.
   Hold the simulation at the last safe tick if collision data is missing.
   A fast ship must never skip the surface.

Transfer an entire jointed assembly together. Preserve local anchors,
mass properties and continuous engine IDs. Recreate solver handles and
discard solver-specific cached impulses at the boundary. Keep objects
that can collide in one solver. Two independent Box3D worlds cannot
resolve a contact or a joint between them. Rendezvous in space can use
a shared, translating, non-rotating local world around the assembly.

## Surface physics and sleep

The current [physics bridge](../Sources/CLavaForgePhysics/lava_forge_physics.cpp)
creates static triangle bodies, moves walkers as capsules with casts and a
plane solver, and has loose bodies that fall, float, are carried or flown,
and sleep ([walking and loose things](forge-build-system.md#9-walking)).
One world holds them all, wherever they are, and is stepped once a tick.
A world per surface, frames and movement events are proposed. Keep all
Box3D headers inside `CLavaForgePhysics`.

### What Box3D needs

Box3D can put an island to sleep without a stationary floor. In the
pinned revision (`804557eb`), the [sleep test](../third-party/box3d/src/solver.c#L730)
uses linear speed in solver coordinates, rotational motion at the
body's extent and a term for position correction. A body over threshold
resets its timer. One body can keep the entire connected island awake.
The [default threshold](../third-party/box3d/src/types.c#L74) is 0.05 m/s
at metre scale.

In a solar-system solver, a crate at rest on a moving floor would still
have orbital speed. Driving the floor as a kinematic body leaves that
common velocity in the sleep test. Repeatedly setting static transforms
is also a [teleport](../third-party/box3d/include/box3d/box3d.h#L587).
In the surface solver the floor stays static and the crate can settle
at zero speed. This removes the shared velocity from float calculations.
Measure contact drift and settling time before drawing conclusions
about solver convergence.

### What acts on an awake object

Keep global Box3D gravity zero. For local centre-of-mass motion, with
`ω = Rᵀ Ω`, use

```text
du/dt = Rᵀ (g(p) - A) + f_local / mass
        - 2 ω × u - ω × (ω × r) - dω/dt × r
```

Here `g` is gravitational acceleration from all sources including the
host, and `f_local` covers applied forces such as thrust. Let the solver
handle contacts. The last three terms are Coriolis, centrifugal and
Euler acceleration. The last vanishes for constant spin. For free
rotation of an extended body, also evolve its inertial angular momentum
under torque and express the result in rotating axes. Applying only
the translational terms is insufficient for a tumbling spacecraft.

Evaluate gravity as host gravity plus each external source's difference
between object and centre. The Sun's almost uniform pull cancels with
the acceleration of the ground's frame. The small difference is tidal
acceleration. Use the same source state as the orbit step. A
non-rotating centre frame still needs the subtraction of `A`.
An asteroid modelled as a test particle has no self-gravity. Give it a
mass or provide anchors if equipment must stay on it. Even a massive
fast spinner may shed loose objects.

### Work per tick

- Allocate a physics world per **active** surface, shared by walkers
  and nearby dynamics. Stream collision blocks around all active
  assemblies. Retain support under sleeping bodies or unload a settled
  region together with its support and restore it before interaction.
- Track awake bodies using creation, explicit wakes and movement events. Apply
  continuous forces to the active set without forcing a wake. Consume
  [body events](../third-party/box3d/include/box3d/box3d.h#L75) after each
  step and write the final local pose when a body falls asleep. Keep
  sleep separate from visibility and from the water solver's own sleep.
- Wake on impact, loss of support, local edits, thrust or a meaningful
  change in effective gravity. Track a conservative bound on changes
  in tidal or spin acceleration per occupied region since it settled.
  Recheck affected islands when the bound exceeds the sleep tolerance.
  A revision of the orbital pose alone never wakes a region.
- A stationary factory can still run its PLCs, pumps and gates. A gate
  opening under a crate invalidates that support even on a distant moon.
  Unloaded regions must record such edits for reconciliation on load.

## Integration with Forge

### Scene and storage

Follow the [C++ runtime plan](forge-cpp-rewrite.md). Share frame
conversions through `ForgeModel`. `ForgeSimulation` owns the orbit
solver, integer clock, frame snapshot for each tick, active physics
worlds and transfers between them. The renderer
receives only the transforms and lighting needed by each view.

Extend the C++ scene reader and writer and the Swift
[SceneFile](../Sources/LavaForgeCore/SceneFile.swift) contract with a
versioned system record. Keep the epoch, step duration, body IDs,
primary references, source parameters, physical bounds, initial states,
spin and surface node bindings together. Require finite values, unique
IDs, valid references, positive source masses and acyclic parentage.
Keep [planet assets](forge-planet-assets.md) independent of orbits.
Two bodies can share terrain data while owning separate terrain edits,
water state and machinery.

- Old scenes load with a stationary identity frame and existing gravity.
  Opting a planet into an orbit binds its voxel node to a surface.
  [Construct](../Sources/LavaForgeCore/BuildGrid.swift#L898) already
  stores its origin in double precision relative to `hostNodeId`.
  Preserve it. Leave unhosted content in its original frame unless
  explicitly attached. Bind cameras and spawn points too.
- Save authored initial conditions separately from a running checkpoint.
  At a tick boundary save centre positions and full-step velocities,
  spin phase, tick, frame ownership, local poses, velocities, joints
  and sleep state together with the corresponding terrain and water
  revisions. Restore supports before sleepers. Reset goes to the epoch.
  Recomputing a trajectory from elapsed wall time would lose past burns.
- Keep orbital motion out of undo history, per-node RPC updates and
  script-authored transforms. Existing float matrix queries stay within
  one frame. Add explicit double-precision queries between named frames
  for scripts, editor tools and the agent. Show the frame and units
  beside position and velocity in the inspector.

### Cache ownership

Distinguish a changed **local pose** from a changed **frame pose**. A
moved foundation invalidates local caches. A year passing does not.

| Current path | Change |
|---|---|
| [Scene.worldMatrices](../Sources/LavaForgeCore/Scene.swift#L616) walks all nodes. [Engine.worldMatrix](../Sources/LavaForgeEngine/Engine.swift#L2235) calls it for one lookup. | Cache node transforms up to the owning frame. Invalidate on local edits or reparenting. Look up a single node without walking unrelated nodes. |
| [PlacedParts](../Sources/LavaForgeEngine/PlacedParts.swift#L114) treats host motion as an edit and can drop clusters. | Key groups, cables and lamp positions by frame ID and local host transform. Update the frame pose separately. |
| [PartFinder](../Sources/LavaForgeEngine/PartFinder.swift#L104) checks host matrices before reusing boxes. | Keep one local spatial index per populated frame. Test coarse frame bounds first, then transform the ray or swept shape into candidate frames. Compare hits at a common distance. |
| [SolidWorld](../Sources/LavaForgeEngine/SolidWorld.swift) caches terrain blocks by volume, block and edits, in scene coordinates. | Store colliders in surface coordinates. Choose up, water and support from the frame that owns the walker. |
| [CMS](forge-adaptive-voxels.md) already accepts a volume-local eye. | Transform the eye into the surface before LOD, sculpting and collision queries. Retain local brick keys, shading coordinates and water pages through orbital motion. |

The walker and [hybrid water](../Sources/CLavaForgeCMS/voxel/cms/hybrid_water.cpp)
currently contain Earth-like gravity constants. Pass body-specific
gravity to each consumer. A radial, constant-strength approximation
near a spherical surface can use `μ / radius²`. Document its limits for
rapid spin and low gravity. The spherical ocean and walking controller
cannot assume that an irregular asteroid has a stable sea or a walkable
surface. Flight and contact physics must work there independently.

### A view from the ground or from space

Compute each visible frame relative to the camera in double precision.
For objects and camera on the same surface the orbital translation and
spin cancel. Subtract the local eye before narrowing to float, preserving
the precision of small parts. Do this independently for the editor and
preview cameras.

[Renderer groups](../Sources/CLavaForgeRender/groups.hpp) already have
double origins and local rows. [Frame preparation](../Sources/CLavaForgeRender/frame.cpp#L166)
currently copies selected rows with a translation offset. Add a frame
binding per group. Transform the camera, frustum and shadow queries
into the group's frame once per frame and view. Compose rotation as
well as translation for selected rows, including normals and ray tracing
instances. A later GPU frame table can share that transform across
draws. Visibility, shadow casters and acceleration structure updates
still cost work. An orbit must never rebuild every stored group.

Use a distant pass for bodies beyond the local depth range. Draw their
apparent angular size and direction from the same snapshot, with a
single transition to detailed terrain as the camera approaches. Resolve
occlusion in distance order and let nearby geometry cover the distant
pass. The Sun's position sets the light direction at each body. Test
intervening bodies for eclipses separately from short-range shadow rays.
The [ocean API](../Sources/CLavaForgeRender/include/lava_forge_render.h#L489)
currently accepts one ocean. Select the detailed ocean per view and
represent distant seas in each body's coarse material until multiple
detailed oceans are supported.

## Implementation and acceptance tests

1. **Orbits and conversions.** Add headless C++ tests for a circular
   pair, an eccentric pair, escape, a planet with a moon, and an
   asteroid passing a second planet. Check centre-of-mass drift,
   angular momentum, energy error and phase error over many orbits.
   Changing only the planet's spin must leave the moon's trajectory
   unchanged. Round-trip a landed and a spinning free body through
   frames, including a common translation of 10¹¹ m.
2. **A moving surface.** Bind a copy of
   [ForgePlanet](../Examples/ForgePlanet/scene.json) to an orbit.
   Build a quarter-metre grid, walk, dig, pick a part, and watch the
   same landing site from a second camera. Compare pixels and hit
   points through a full rotation. With a fixed local camera, check
   that orbital movement alone causes no terrain recuts, collider
   moves, part reindexing or cluster uploads.
3. **Sleep and contacts.** Repeat a stack test on a stationary world
   and one with identical local forces and large common orbital speed.
   Compare time to sleep, penetration, drift, awake counts and solver
   time. Once settled, count zero per-sleeper visits, pose writes and
   orbit-induced wakes. Remove one support and verify the affected
   stack wakes. Repeat with a meaningful tidal change. Profile release
   builds with increasing off-camera sleeping populations and a fixed
   active set. Report work counts separately from rendering time.
4. **Travel and persistence.** Launch from the equator, coast past a
   moon, land on a spinning asteroid and return. Check continuity of
   system pose and both velocities at every handoff, including a fast
   crossing and a jointed ship. Save mid-flight and with sleeping
   cargo, reload, and compare with uninterrupted runs at the same tick.
   Verify that legacy scenes still open, play and save.

### Numerical reference for the first test

Use an isolated source with `μ = 981,000,000 m³/s²` and a test particle
at `(100000, 0, 0) m` with velocity `(0, sqrt(μ / 100000), 0) m/s`.
The circular speed is 99.045444 m/s and the period is 6343.739849 s.
For each row set `h = period / steps`. A standalone double-precision
calculation using the update above gives the following reference values.

| Steps per orbit | Maximum absolute radius error | Distance from start after one period |
|---:|---:|---:|
| 1,024 | 1.8825 m | 7.8852 m |
| 2,048 | 0.4706 m | 1.9713 m |
| 4,096 | 0.1177 m | 0.4928 m |

Expect roughly fourfold error reduction each time the step halves.
These step sizes isolate orbital integration error. Contact simulation
requires a much shorter step.
