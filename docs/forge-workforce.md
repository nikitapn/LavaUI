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

### What has to exist first

None of this is in the game yet, and later phases lean on it:

| Missing | Needed for | Built in |
|---|---|---|
| **Materials & storage** — nothing to deliver to a blueprint; dug ore has no use | Blueprints, hauling, trade | Phase 1 |
| **Companies** — no player, part or worker has an owner | Trust, tech, prestige, exchange workers | Phase 6 |
| **Buildable VFD / soft starter** — only the math is there, in [power.hpp](../forge/simulation/power.hpp) | A clean `50 Hz` supply for HR and the lab, first tech unlock | Phase 4 |
| **Breaker** as a part one can switch | Dedicated HR/R&D bus, HR sabotage | Phase 4 |
| **Doors, locks and PLC access** — anyone can change any program | Every defense against a spy | Phase 8 |

---

## 1. Blueprints & Construction Lifecycle

- **Editor / Creative mode:** Instant build stays available as today.
- **Career / Survival mode:** `Build` places an unwelded **Blueprint** (`progress = 0.0`,
  `materialsDelivered = 0`).
  - **Materials:** a part costs a few units of concrete, steel or copper. They lie
    in a **storage yard** (`struct.storage`) as crates that workers and players
    carry. Dug iron and copper ore become steel and copper there at first; a
    smelter can come later.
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

## 5. Emergent Culture & R&D Department

There is no "choose government" screen. A company's management culture emerges
organically as a single continuous **`trust`** metric (`0..100`) driven by the
same events that move worker morale and HR standing:

- **Drifts Autocratic (`trust → 0`):** forced overtime, using HR favoritism to
  bury grievances, sending crews into blackouts or oil spills, hand-welding
  over your crew's heads.
- **Drifts High-Trust / Lab-First (`trust → 100`):** uninterrupted `50 Hz`
  power, lit/dry sites, honoring safety notices, investing in crew quarters and
  an R&D Lab.

### The Production vs. Innovation Tradeoff

| Culture | Construction & Raw Output | R&D Speed | Prestige Ceiling |
|---|---|---|---|
| **Autocratic / Crunch** (`trust < 30`) | **`+35%` welding & hauling during a crunch**, paid back afterwards (see below) | **`0.3×`** (exhausted/fearful engineers don't innovate; late-game tech stalls) | Low (*"Sweatshop Baron"*) |
| **Balanced** (`30–70`) | `1.0×` | `1.0×` | Medium (*"Reliable Contractor"*) |
| **High-Trust / Lab-First** (`trust > 70`) | `0.85×` (strict shifts, safety pauses) | **`1.6×`** (fast path to VFDs, Space Suit HUDs, Satellites) | High (*"Frontier Pioneer"*) |

**Crunch is a loan, not a bonus.** Otherwise it would contradict section 3, where
overtime and blackouts lower morale and low morale slows welding to `0.6×`:

- An autocratic Chief can call a **crunch**: `+35%` for one shift (*guess*), whatever
  morale says. Without one, their crew works at the speed of its morale.
- It adds fatigue and takes morale. For the two shifts after it (*guess*) the crew
  works at `0.75×`, and calling another one meanwhile gives less and costs more.
- So a crunch wins a deadline (a gusher to cap, a dam before the flood), and a
  company that never stops ends up slower than a balanced one.
- Speeds multiply in one place: `morale × culture × crunch × HR sanctions`, held
  between `0.3×` and `1.6×`.

This naturally drives **multiplayer specialization and trade**: an
industrial empire that times its crunches well pumps out megawatts, concrete, and
crude oil, while a clean
high-trust lab unlocks VFDs, VOR/DME, Space Suits, and orbital launches first—
giving both sides strong reasons to trade.

### Physical R&D Lab (`struct.rd_lab`) & Tech Tree (`tech.json`)
- **R&D Lab (`400 V / 5 kW`):** A physical building staffed by 1–2 research
  engineers. Like HR's trailer, a **grid trip or `< 48.5 Hz` sag** resets the
  active experiment cycle—so clean `50 Hz` power directly gates high-tier tech.
- **Small, physical tech tree (`Sources/LavaForgeCore/Resources/tech.json`):**
  ~15–20 major engineering milestones (no filler "+5% speed" nodes, no magic
  colored science flasks). Each unlock requires **Lab Hours** (scaled by
  `trust`) **plus a real physical field prerequisite**:
  - *VFDs & Soft Starters* (free to build until the lab exists in phase 7) ← heavy motor operation (or recording a grid trip)
  - *VOR/DME Distance Beacons* ← 2+ active `nav.vor` beacons
  - *Secondary Recovery (`well.injector`)* ← first producing oil well
  - *Space Suit Helmet (Visor HUD)* ← refined oil + copper + pressurized lab
  - *Navigation Satellites (Live GPS)* ← orbital launch capability
- `Simulation::build` gates locked parts with a single `company.hasTech(...)`
  check (bypassed in Creative/Editor mode).

---

## 6. Multiplayer Prestige

A transparent **Company Standing** board (viewed on the Laptop and in the
server lobby) computed deterministically at `1 Hz` from four observable pillars:

1. **Engineering Firsts:** First company on the server to bring up 50 kW hydro,
   tap oil, unlock a tech tier, or launch a navigation satellite.
2. **Grid Reliability:** Energy delivered at a clean `50 Hz`, as a share of what
   was asked for, weighted by how much that was. An empty grid scores nothing, so
   running a turbine with no load gains no standing.
3. **Tech Leadership:** Total unlocked R&D milestones.
4. **Workforce Reputation:** Blend of worker morale, `trust`, and HR standing
   (plus heavy penalties if caught running industrial espionage).

---

## 7. Foreign Exchange Workers, Espionage & Sabotage

In multiplayer, two companies can agree to a **Foreign Exchange Worker**
placement—designed so **both sides benefit**, while carrying a real covert risk:

### Mutual Benefit (Why Players Accept Exchange Workers)
- **Autocratic → High-Trust:** Sends a toughened **Master Welder** (`+40%`
  build speed for the host). In return, the sender gains passive **R&D
  spillover** on a tech the host already unlocked.
- **High-Trust → Autocratic:** Sends a **Visiting Researcher** (unblocks the
  host's stalled R&D). In return, the sender receives a contracted share of raw
  materials or **geology intel** (copied core logs).

### Covert Spy Role & Plausibly Deniable Sabotage
Either sender can secretly flag an exchange worker as a **Spy**. Sabotage
never uses magic "destroy building" buttons—it exploits the simulation's **real
physics** so every incident is diagnosable:
- **Intel Theft:** Quietly copies pins from the host's **Survey Board
  (`MapSheet`)** or siphons R&D progress.
- **PLC Tampering:** Injects a subtle change into an unlocked `logic.plc`
  (e.g., removing a pump start delay so two induction motors start on the same
  tick and **trip the 50 Hz grid**).
- **Wellhead / Mud Sabotage:** Nudges mud weight down on an active `drill.oil`
  to provoke a **kick** if the host isn't watching gauges.
- **HR Sabotage:** Trips the breaker feeding `struct.hr_trailer` to wreck the
  host's HR standing.

### Rules of Fair Play
- **Only while the host is playing.** A spy does nothing covert while nobody of the
  host's company is on the server, nor in the first `10 min` (*guess*) after they
  return. Work goes on as normal.
- **Only within reach.** A spy walks there and needs the time a player would. A
  locked door, a locked PLC or a watching guard stops them.
- **One act at a time**, with a pause of at least a shift between two, and never one
  that destroys a building outright.
- **Always a trace:** each act leaves something to find: a PLC diff with a time, a
  breaker that is off, a mud log, a footprint in the HR memo.
- A server can switch espionage off and keep exchange workers.

### Counterplay (HR Vetting & Physical Security)
- **HR Background Checks:** A happy HR department notices suspicious behavior
  and warns the Chief via Laptop memo (*"Chief — the visiting welder from
  RivalCo spent 20 minutes photographing our Survey Board and poking around
  PLC #3"*).
- **Catching a Spy:** Expelling a caught spy inflicts a **severe Prestige
  penalty** on the sending company and forfeits their exchange deposit.
- **Physical Defenses:** Locking control-room doors (`struct.door`), locking a
  `logic.plc` to your own company, isolating HR/R&D on a dedicated bus behind its
  own breaker (`power.breaker`), and auditing PLC diffs on your Laptop all counter
  sabotage. These come **before** the spies do.

---

## 8. Data Model & Persistence

Stored cleanly in `ForgeModel` and `world.json` (a few hundred bytes per
company, updated at `1 Hz`):

```cpp
struct Materials {
  uint16_t concrete = 0, steel = 0, copper = 0;  ///< units
};

struct BlueprintState {
  PartRef part;
  float progress = 0.0f;       ///< 0..1
  Materials delivered, required;
};

struct WorkerState {
  EntityId id;
  uint32_t owner = 0;          ///< home company id
  uint32_t host = 0;           ///< host company id (differs if exchange worker)
  uint8_t task = 0;            ///< Idle, Fetch, Walk, Weld, Break, Blocked
  PartRef target{};            ///< assigned blueprint
  float morale = 75.0f;        ///< 0..100
  float fatigue = 0.0f;        ///< 0..100
  bool overtime = false;
  float crunchDebt = 0.0f;     ///< shifts still to be worked slowly after a crunch
  bool covert = false;         ///< server-only: true if designated as spy
  float suspicion = 0.0f;      ///< 0..1, rises when HR observes covert actions
};

struct HrState {
  float relation = 60.0f;      ///< 0..100
  uint32_t trailerTrips = 0;   ///< count of blackouts/sags suffered by HR trailer
  bool overtimeFrozen = false;
  float standDownSeconds = 0.0f;
  std::vector<std::string> memos;  ///< recent ring buffer (<= 16)
};

struct CompanyState {
  uint32_t id = 0;
  float trust = 60.0f;                 ///< 0 = autocratic, 100 = high-trust
  std::string activeTech;
  float researchProgress = 0.0f;       ///< 0..1
  std::vector<std::string> unlocked;   ///< tech IDs from tech.json
  double cleanJoules = 0.0;            ///< delivered at 50 Hz, fading over days
  double askedJoules = 0.0;            ///< what loads asked for in that time
  uint32_t prestige = 0;
};
```

Every construct, worker and player also carries a `uint32_t company` (`0` = nobody's,
as in the editor and in worlds saved before). The server checks it for building,
taking down, programs and locks; members of one company may do all of these.

*(Note: `WorkerState::covert` is kept strictly server-side, like the geology
seed, and is never replicated to the host client.)*

---

## 9. Phased Implementation Plan

| Phase | Deliverable | Verification |
|---|---|---|
| **1. Materials & Blueprints** | Add `Materials`, `struct.storage` and carried crates, then `BlueprintState` (`progress`, `delivered/required`), scaffold rendering, and non-operational gating until `progress >= 1.0`. | Placed turbine generates `0 W` at `progress < 1.0` and `50 kW` once its materials arrived and it is welded to `1.0`; units are never made or lost. |
| **2. Worker Bot + Local 2D A\*** | Spawn a worker driven by `stepWalker` + `64×64` tangent-plane A\* with `0.5×` concrete preference; haul crate → weld blueprint. | Worker walks across a player-built bridge over a trench and welds a blueprint from `0 → 1`; sleeps cleanly when off-screen. |
| **3. Morale & Site Hazards** | Wire lighting, water depth, oil spills, overtime, and excessive player hand-welding into `WorkerState::morale` and welding speed. | Worker slows down in a flooded/dark pit and recovers once lamps and dewatering pumps run. |
| **4. Clean Power, Admin Trailer & HR Logic** | Add `power.vfd` and `power.breaker` as parts, then `struct.hr_trailer` (`400 V / 1.5 kW`), hook `AcGrid` frequency sag / trip events into `HrState::relation`, implement dispute matrix & Laptop memos. | Tripping the grid twice drops `hrRelation` and triggers an overtime freeze; maintaining clean `50 Hz` keeps HR siding with the player against a low-morale complaint. |
| **5. NPC Presentation & Chatter** | Two HR character meshes in trailer, worker welding sparks/carrying animations, ambient chatter lines. | Live playtest in `ForgeWorld` building an oil wellsite with a 3-worker crew and an energized HR trailer. |
| **6. Companies** | `company` on players, constructs and workers; founding, joining and leaving one; the server checks who may build, take down and program. | Two guests of different companies cannot change each other's PLCs or take down each other's walls; an old save opens with everything nobody's. |
| **7. Emergent Culture, R&D Lab & Prestige** | Add `struct.rd_lab`, `tech.json`, `CompanyState` (`trust`, `researchProgress`, `prestige`), crunch with its debt, and clean-`50 Hz` experiment gating. | One crunch beats a balanced crew over a shift, and constant crunch loses to it over ten; High-Trust unlocks VFDs first; a grid trip resets the active lab cycle; a grid without loads gains no standing. |
| **8. Doors, Locks & Exchange Workers** | Add `struct.door`, locks on doors and PLCs, PLC diffs on the Laptop, and honest exchange agreements. | A locked PLC refuses a stranger's program, and its diff names who changed what and when; both companies gain from an exchange. |
| **9. Espionage** | Server-only `covert` spy actions (PLC/mud/HR/map) under the rules of fair play, HR vetting memos, and spy-expulsion Prestige penalty. | Two-player test: a spy copies a `MapSheet` pin and tampers with an unlocked PLC, is stopped by a locked one, and does nothing while the host is away; a high-HR host detects and expels them, docking sender Prestige. |
