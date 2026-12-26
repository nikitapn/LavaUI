# Forge workforce, blueprints and HR department

**Status: proposed.** Builds on [forge-cpp-rewrite.md](forge-cpp-rewrite.md),
[power.hpp](../forge/simulation/power.hpp) (`AcGrid`), and
[walking.hpp](../forge/simulation/walking.hpp). Numbers marked *guess* are to
be tuned by playing.

**Design rule — you are the Chief Engineer.** Placing a part in career/survival
mode lays down a **blueprint scaffold**, not a finished machine. Instead of
forcing the player to hold a hand welder for 45 seconds per block, **blue-collar
worker bots** haul materials from storage and weld blueprints to completion. An
**HR Department** (two chatty office staff in an Admin Trailer) limits player
power abuse—and ties workplace politics directly to your actual civil and
electrical engineering.

---

## 1. Blueprints & Construction Lifecycle

- **Editor / Creative mode:** Instant build stays available as today.
- **Career / Survival mode:** `Build` places an unwelded **Blueprint** (`progress = 0.0`,
  `materialsDelivered = 0`).
  - A blueprint has no electrical load, no hydraulic flow, and no machine logic
    until `progress >= 1.0`.
  - Visuals progress through three cheap stages: **wireframe/scaffold**
    (`0–33%`), **framed structure** (`33–99%`), and **operational part**
    (`100%`).
  - The player can still hand-weld small emergency fixes (e.g. repairing a blown
    cable or closing a BOP), while heavy builds (turbines, pylons, rigs,
    concrete walls) are meant for the crew. Routinely hand-welding blueprints
    yourself ("taking the crew's hours") hurts your standing with the workers.

---

## 2. Worker Bots & Lightweight Planet Pathfinding

Avoid a heavyweight global 3D navmesh over mutable voxels. Reuse the engine's
existing planet physics and keep pathfinding local and flat in cost:

### Locomotion: Reuse `stepWalker`
A worker bot is an entity driven by `stepWalker`
([walking.hpp](../forge/simulation/walking.hpp)), which already handles
spherical planet gravity, slopes, stepping over curbs, swimming, and Box3D
collisions. Instead of a player's keyboard, a small steering controller emits
synthetic `Input` (`keys`, `heading`).

### Local 2D Tangent-Plane A\*
When a worker picks up a job (`Storage → Blueprint`):
1. Build a local 2D grid (`2 m` cells, `64 × 64` covering `128 m × 128 m`) in
   the planet's tangent plane around the active site.
2. Sample `Ground` elevation and `SolidBox` / `Structure` occupancy:
   - Walkable if `elev > sea`, slope `< 35°`, and clear overhead.
   - **Road/bridge preference:** Player-built concrete (`struct.foundation`,
     `struct.cement.*`) gets a **`0.5×` traversal cost**, so workers
     automatically prefer walking over roads, stairs, and bridges you build.
   - A\* on `64 × 64` runs in `< 0.2 ms` in C++ with zero persistent navmesh
     memory.
3. **Graceful Unstuck → Gameplay:** If a blueprint is unreachable (e.g. on a
   cliff, across a river without a bridge, or behind a trench the player dug),
   the worker stops, waves, and files an **HR Unsafe Access Notice** (*"No safe
   route to Wellhead #2 — build a bridge or stairs"*). Edge-case pathfinding
   failures become a real civil-engineering task instead of bots spinning in
   place.

### Sleeper Scaling (Zero Idle Cost)
Consistent with [forge-cpp-rewrite.md](forge-cpp-rewrite.md):
- Workers within `150 m` (*guess*) of any player run full `stepWalker` physics,
  carrying props and welding sparks.
- Off-screen workers sleep their physics bodies and advance their assigned
  blueprint's `progress` at a deterministic rate on a coarse tick (`1 Hz`), so
  20+ workers across a planet add negligible CPU cost.

---

## 3. Worker Morale & Site Conditions

Each worker tracks `morale` (`0..100`) and `fatigue` (`0..100`), driven by
observable physical world state:

| Condition | Effect on Morale | Physical Cause in Simulation |
|---|---|---|
| **Lit job site** | `+` steady | Powered `power.lamp` within `20 m` at night |
| **Dry, paved footing** | `+` steady | Standing on concrete/dry ground (`waterOver <= 0`) |
| **Normal shift** | neutral / `+` | Daytime shift with rest break at crew quarters |
| **Blackout / Dark site** | `−` fast | Nearby lamps dead (`level < 0.5`) at night |
| **Flooded pit / Oil spill** | `−` fast | Standing in water or oil-soiled terrain (`Well::soiled`) |
| **Safety incident** | `−` sharp | Nearby cable arc fault, cable meltdown, or oil gusher |
| **Forced overtime** | `−` steady | Chief orders crew to keep welding past shift end |
| **Chief doing crew work** | `−` per build | Player hand-welds too many blocks/machines themselves instead of letting the crew work (emergency repairs exempt) |

**Effects of Morale:**
- High morale (`> 70`): faster welding (`1.15×`), willingly accepts occasional
  overtime.
- Low morale (`< 35`): slower welding (`0.6×`), frequent coffee breaks, and
  files **Grievances** with HR (or refuses overtime).

---

## 4. The HR Department (Two Chatty Staff & Admin Trailer)

### The Admin Trailer (`struct.hr_trailer`)
- A buildable/starting office trailer (`400 V / 1.5 kW` electrical load +
  water pipe intake for plumbing/coffee).
- Staffed by **two chatty HR specialists** (ambient overheard workplace chatter
  when you walk past; no unskippable dialogue menus).

### HR Relationship (`0..100`) — Driven by Your Engineering
HR does not care how big your dam is—they care that their office works:

1. **Stable 50 Hz Power (Signature Rule):**
   - HR's computers, printers, and coffee machine run on your grid.
   - Every time an un-staggered pump start or overload **trips the grid** or
     sags frequency below `48.5 Hz` (`AcGrid`), their unsaved spreadsheets
     crash → **sharp HR relationship drop** and an annoyed memo on your Laptop.
   - Keeping `struct.hr_trailer` on a clean, uninterrupted `50 Hz` circuit
     (e.g. behind VFDs, properly staggered PLCs, or a dedicated backup diesel
     generator) builds steady HR goodwill.
2. **Running Water & Lighting:** Piped water and lit trailer interior give a
   steady positive trickle.
3. **Check-ins:** Brief optional interactions (delivering a supply crate,
   acknowledging a memo) nudge relationship up.

### The Political Power Balance (HR vs. Workers)
When a worker refuses overtime or files a safety/morale grievance, **HR decides
the outcome** based on your `hrRelation` vs. `workerMorale`:

| HR Relationship | Worker Grievance Outcome |
|---|---|
| **High (`>= 65`)** | **HR sides with the Chief Engineer.** Complaints are "filed for quarterly review"; overtime stays approved and reluctant workers are told to get back to work. |
| **Neutral (`35–64`)** | **Compromise.** Minor slowdown or mandatory short break; real hazards (oil spill, blackout) still require fixing. |
| **Low (`< 35`)** | **HR sides with the Workers.** HR issues binding sanctions: **Safety Stand-Down** (all welding halted until the cited hazard is fixed), **Overtime Freeze** (crew clocks off strictly at shift end), or **Paperwork Delay** (`0.5×` build speed). |

### Diegetic Feedback (Zero Clutter)
- HR memos appear in an **Inbox tab on your Laptop** (next to PLC scripts) and
  can be pinned to your **Survey Board** (`prop.map_board`).
- Example memos:
  - *"Chief — the 14:12 power trip wiped Brenda's entire Q3 timesheet. Please put your pumps on a VFD before we freeze overtime."*
  - *"Work order #14 paused: crew reports ankle-deep crude oil around Wellhead #1."*
  - *"Regarding Dave's complaint about night shift: we've noted his feedback. Carry on, Chief."*
  - *"Chief — the welders noticed you finished 6 concrete walls by hand today. Please put down the torch before they file a jurisdictional grievance."*

---

## 5. Data Model & Persistence

Stored cleanly in `ForgeModel` and `world.json` (only a few hundred bytes):

```cpp
struct BlueprintState {
  PartRef part;
  float progress = 0.0f;       ///< 0..1
  uint16_t delivered = 0;      ///< resource units delivered
  uint16_t required = 0;       ///< resource units needed
};

struct WorkerState {
  EntityId id;
  uint8_t task = 0;            ///< Idle, Fetch, Walk, Weld, Break, Blocked
  PartRef target{};            ///< assigned blueprint
  float morale = 75.0f;        ///< 0..100
  float fatigue = 0.0f;        ///< 0..100
  bool overtime = false;
};

struct HrState {
  float relation = 60.0f;      ///< 0..100
  uint32_t trailerTrips = 0;   ///< count of blackouts/sags suffered by HR trailer
  bool overtimeFrozen = false;
  float standDownSeconds = 0.0f;
  std::vector<std::string> memos;  ///< recent ring buffer (<= 16)
};
```

---

## 6. Phased Implementation Plan

| Phase | Deliverable | Verification |
|---|---|---|
| **1. Blueprints** | Add `BlueprintState` (`progress`, `delivered/required`), scaffold rendering, and non-operational gating until `progress >= 1.0`. | Placed turbine generates `0 W` at `progress < 1.0` and `50 kW` once welded to `1.0`. |
| **2. Worker Bot + Local 2D A\*** | Spawn a worker driven by `stepWalker` + `64×64` tangent-plane A\* with `0.5×` concrete preference; haul crate → weld blueprint. | Worker walks across a player-built bridge over a trench and welds a blueprint from `0 → 1`; sleeps cleanly when off-screen. |
| **3. Morale & Site Hazards** | Wire lighting, water depth, oil spills, and overtime into `WorkerState::morale` and welding speed. | Worker slows down in a flooded/dark pit and recovers once lamps and dewatering pumps run. |
| **4. Admin Trailer & HR Logic** | Add `struct.hr_trailer` (`400 V / 1.5 kW`), hook `AcGrid` frequency sag / trip events into `HrState::relation`, implement dispute matrix & Laptop memos. | Tripping the grid twice drops `hrRelation` and triggers an overtime freeze; maintaining clean `50 Hz` keeps HR siding with the player against a low-morale complaint. |
| **5. NPC Presentation & Chatter** | Two HR character meshes in trailer, worker welding sparks/carrying animations, ambient chatter lines. | Live playtest in `ForgeRivers` building an oil wellsite with a 3-worker crew and an energized HR trailer. |
