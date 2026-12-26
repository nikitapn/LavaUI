# Forge navigation, surveying and diegetic maps

**Status: phases 1 (radio beacons), 2 (survey board), 3 (two drills) 
and 4 (compass and map in the hand) are built, the rest is proposed.** Builds 
on [geology](forge-geology.md) and the C++ runtime in [forge-cpp-rewrite.md](forge-cpp-rewrite.md).
Numbers marked *guess* are to be tuned by playing.

**Design rule — earn your HUD.** The game has **no screen-space HUD** (no
minimap, no compass bar, no GPS coordinates, no floating waypoints) in the
early and mid game. All navigation is **diegetic**: physical 3D instruments held
in the player's hands or mounted in the world. A visor HUD is unlocked only
later by crafting a **Space Suit Helmet**, and live GPS only after launching
**Navigation Satellites** fueled by the oil industry you built.

---

## The prospecting loop

```text
  1. Build 2–3 VOR radio beacons on high ground (DAM, PK1, RVR)
  2. Walk out with 3D Compass + VOR receiver + Paper Clipboard
  3. Read bearings to 2 beacons -> draw two protractor rays on the map
     -> where the rays cross is your position
  4. Place a cheap Exploration Well (with downhole strata sensor)
     -> pin your position and write down the shale/sandstone elevation
  5. Repeat 3–5 times -> walk up the anticline dome on your paper map
  6. Once an Exploration Well hits OIL, haul out the heavy Production Rig
     (no strata sensor) + Mud Tank + Blowout Preventer to tap the field
```

---

## 1. Exploration Well vs. Production Rig

Split prospecting from extraction so finding oil is affordable and drilling a
production well feels like a major expedition:

| Part | Cost / Power | Strata Sensor | Role |
|---|---:|---|---|
| **Exploration Drill (`drill.core`)** | Cheap, `1.5 kW` @ `400 V` | **Yes** (logs rock beds + ore + oil; ties to `logic.hmi` 6-core strata graph) | Survey drill (`1 m/s`, max `150 m`). Stops `1 m` into oil. Its hole has no casing: no `well.head` or `well.injector` fits on it. |
| **Production Oil Rig (`drill.oil`)** | `8 kW` @ `400 V` | **No** (no core logs, no strata graph) | Rotary rig (`0.5 m/s`, max `200 m`). Needs `drill.mud`, and `well.preventer` to be safe. Only reports depth, mud weight and mud left, pressure, and kick flow. |

**As built:** both holes are 1 m wide. What keeps them apart is the casing,
which only the rig leaves. The drill kept its name `drill.core` in files, so that
scenes from before still open. The game has no prices yet, so cheap means power
and time. A rig without a preventer drills, and its screen warns.

*Rule:* Removing an Exploration Drill leaves an empty hole (never produces oil).
Removing a Production Rig leaves the cased production `Well`
entity ready for `well.head` or `well.injector`. The game refuses both anywhere
else, and shows them in red.

---

## 2. Handheld 3D Compass & VOR Receiver

A single physical 3D tool (Blender mesh held in first-person view, no 2D HUD):

- **Magnetic / True Compass:** Physical needle damped with spring physics,
  pointing to planet North (the tangent projection of the planet's spin axis
  `+Y` at the player's position).
- **VOR Receiver Dial:**
  - Cycles through active `nav.vor` beacons in range (scroll wheel or button).
  - Displays the station's **3-letter callsign** (e.g. `DAM`), **bearing
    (`000°–359°`)** from the station (radial) or to the station, and a physical
    **signal strength needle (`0–100%`)**.
  - Optional mid-game **VOR/DME** upgrade adds a slant-range distance readout
    (`km`), allowing a position fix from a single hilltop beacon.

**As built** ([held.cpp](../forge/client/held.cpp), [make_held.py](../tools/forge-parts/make_held.py)): `N` takes the compass with its
receiver out, and puts it away again. The card swings to north like a heavy one,
the white mark at the top is where one looks, and the amber needle points on the card
at the bearing one is at from the beacon, which the display says in degrees. The
wheel or a click goes on to the next beacon. `M` does the same with the map: a
click holds it up to be drawn on, the wheel looks closer, and a right click lowers
it. While something is in the hands one sees with one's own eyes.

- The map is the sheet of the boards near there. Where there is none yet, a blank
  one is begun, with a pin where that was. It is chosen as it is taken out.
- The server works out what each receiver hears, four times a second, and tells
  nobody else: a guest does not know the hills in between.
- Two beacons 140 m apart, heard from 240 m away and read to a whole degree, put
  one 9 m from where one stood.
- While the mouse looks about, the statistics and the shading are hidden. `Tab`
  brings them back. DME is for later.
- Others see what one holds, and that a map is a map, but not what the receiver says.
- A map takes letters and digits from the keyboard, too, held up or on a board. Enter
  draws the bearing that was typed.

---

## 3. VOR Radio Beacons (`nav.vor`)

A buildable hilltop radio mast (`Power › Navigation`):

- **Power:** `400 V / 25 W`. On a remote peak, a solar panel and a battery next to
  it do without a cable.
- **Identity:** Player-editable 3-letter callsign (`DAM`, `PK1`, `NTH`, …),
  defaulting to a generated 3-letter code.
- **Range, as built** ([radio.cpp](../forge/simulation/radio.cpp)): the signal
  falls evenly to nothing at `8000 m`, and to a third for every `120 m` that
  something between reaches over the straight line to the mast. The planet's
  own curve counts as well as a ridge, so there is no separate horizon. A
  receiver needs 5 %.

  On River Planet (R = 10 km), over bare ground and by somebody who stands:

  | Away | Mast on flat land | Mast on a hill of 150 m |
  |---:|---:|---:|
  | 1 km | 83 % | 87 % |
  | 2 km | 52 % | 75 % |
  | 3 km | 26 % | 43 % |
  | 4 km | 10 % | 17 % |
  | 5 km | 3 % | 5 % |

  By the horizon formula alone a mast of 12 m would end at some 700 m.
- **Bearings** are from the beacon to who hears it, with 0 for the planet's north
  and 90 for east *at the beacon*. Two of them cross where one stands, to less
  than a metre; read to a whole degree, to some 30 m. On a flat sheet the
  lines have to start from each beacon's own north: at 45° latitude it turns by
  17° for 3 km to the east.
- **On a touchscreen** tied to a beacon its call sign is changed letter by
  letter, and up to four other beacons are shown with their bearing and signal.
- **Server authority:** Beacons are ordinary world entities synced to clients;
  bearing and attenuation are computed purely from world positions and terrain,
  with zero hidden seed exposure.

---

## 4. Modifiable Diegetic Map (`MapSheet`)

The map exists as **two physical 3D objects** sharing the exact same underlying
data, rendered onto a `1024×1024` `Canvas` GPU texture (using the same
`CLavaForgeRender` Canvas bridge as `logic.hmi`):

1. **Field Clipboard / Folding Map:** Held in the player's hands while walking.
   Starts as a **blank blueprint grid** with a compass rose and scale bar—**no
   live player dot**.
2. **Wall Survey Board (`prop.map_board`, `2.0 × 1.5 m`):** Buildable drafting
   board for your control room or shack. In multiplayer, players standing at
   the same board see each other's pins, bearing lines, and sketches update
   live.

### Survey Tools on the Map
Focused, tactile tools designed for triangulation—not a bloated paint program:

| Tool | How it works |
|---|---|
| **Pin** | Click on the sheet to drop a symbol (`Base`, `VOR`, `Core`, `Oil`, `Ore`, `Mark`) with a short text label (e.g. `VOR-DAM`, `C4 +28m`). |
| **Protractor / Bearing Ray** | Click any existing pin (such as a `VOR` beacon), dial in the angle (`000°–359°`) from your 3D compass/VOR receiver, and snap a straight pencil ray across the sheet. Two rays from two beacons intersect at your exact position. |
| **Pencil** | Short freehand polylines to sketch rivers, coastlines, ridges, or dome contours. |
| **Ruler / Dividers** | Measure ground distance (m) between any two points on the sheet (useful for planning 160 m pylon spans or >80 m waterflood well spacing). |
| **Eraser** | Remove old construction rays or mistakes. |

**As built** ([map.hpp](../forge/include/forge/map.hpp),
[map_sheet.cpp](../forge/client/map_sheet.cpp)), all of these tools are on the
survey board, and a zoom of up to 16 times. The clipboard is for phase 4.

- Whoever works at a board is brought right before it, and needs light to read by.
- Names are typed on the board's own keys.
- What one holds (a tool, half a name, a zoom) is one's own. What is on the
  paper is everybody's.
- A board that is put up within 2.4 km of a sheet's middle shows that sheet,
  and so do all others there. Farther off a new one is begun, with one pin
  where the board stands. A sheet stays when its board is taken away.

### Optional "Surveyed Contours" Layer
To keep large continents navigable without giving away the planet:
- The map starts completely blank except for the coordinate grid and scale bar.
- As the player walks (or places beacons), faint topographic contour lines can
  optionally be penciled in within a small radius (`~150 m`, *guess*) of where
  they have physically been—never showing a live player arrow.

### Vector Data Model (Saves & Multiplayer)
Do **not** store a raster bitmap. Store a compact vector `MapSheet` (a few KB
in `world.json` / `scene.json`) and rasterize on demand when edited:

```cpp
struct MapPin {
  uint32_t id = 0;
  float x = 0, y = 0;         ///< metres in sheet tangent plane
  uint8_t kind = 0;           ///< Base, Vor, Core, Oil, Ore, Mark
  std::string label;          ///< <= 24 chars
};

struct MapRay {
  uint32_t id = 0;
  float x = 0, y = 0;         ///< origin in sheet metres
  float bearingDeg = 0;       ///< 0 = North, 90 = East
  float length = 4000;        ///< metres
  uint32_t color = 0;
};

struct MapStroke {
  uint32_t id = 0;
  std::vector<Vec2> points;   ///< sheet metres, simplified
  uint32_t color = 0;
};

struct MapSheet {
  uint32_t id = 0;
  WorldId world = 0;
  DVec3 origin;               ///< tangent-plane anchor on the planet
  float spanMetres = 6000;    ///< width of the sheet, m
  std::vector<MapPin> pins;
  std::vector<MapRay> rays;
  std::vector<MapStroke> strokes;
};
```

- **Multiplayer:** Map edits (`AddPin`, `AddRay`, `AddStroke`, `RemoveMark`) go
  through the same reliable `Request` channel as building and HMI edits, with
  bounded counts per sheet (`<= 256` pins, `<= 128` rays, `<= 256` strokes).
- **Projection, as built:** the planet is seen from its own middle. Then every
  bearing and every shortest way is a straight line on paper, so two rays cross
  within a metre of where one is, also at the edge. A line from the middle to an edge
  is 3 % too long on paper, but the ruler measures along the ground.
- **Planet projection:** A sheet is anchored at `origin` (e.g. the first
  Survey Board or landing site) with local tangent axes `(EAST, NORTH)`. At
  `6 km` span on a `10 km` radius planet, tangent distortion is small enough
  for field triangulation; players exploring another continent simply start a
  new `MapSheet` anchored there.

---

## 5. Late-Game Progression: Space Suit HUD & Orbital GPS

Once the player has found oil, refined fuel, and reached spaceflight:

1. **Space Suit Helmet:** Unlocks the first true **screen-space HUD** (visor
   compass tape, suit power/oxygen, tuned VOR readouts without pulling out the
   handheld tool).
2. **Navigation Satellites:** Launching a constellation of satellites into
   orbit upgrades the helmet visor and Survey Boards with:
   - Live **GPS position dot** on the map.
   - **Orbital topographic elevation layer** across the planet.
   - Automatic beacon & wellhead registration.

---

## 6. Phased Implementation Plan

| Phase | Deliverable | Verification |
|---|---|---|
| **1. VOR beacons (`nav.vor`)**, built | Add `nav.vor` to `parts.json`, bearing + horizon/terrain attenuation math in `forge/simulation`, unit tests on a `10 km` sphere. | Two beacons at known hilltop positions yield bearings whose intersection recovers the player's position within `< 10 m`. |
| **2. `MapSheet` data & `Canvas` renderer**, built | Add `MapSheet` to `ForgeModel` + `checkpoint.cpp` + `net/wire.hpp`; render grid, pins, protractor rays, and strokes via `Canvas` onto `prop.map_board`. | Place two pins + two bearing rays on a Survey Board, reload save, verify exact intersection and multiplayer sync. |
| **3. Exploration vs. Production split**, built | Separate `drill.core` (cheap, with strata sensor) from `drill.oil` (no strata sensor, full-bore). | Core logs appear only on `drill.core`; `well.head` snaps only to `drill.oil` holes. |
| **4. Handheld 3D Compass + Clipboard**, built | Blender models for compass (animated needle + VOR dial) and folding clipboard; remove default debug HUD overlays in survival/play mode. | Triangulate an oil dome in `ForgeWorld` with zero HUD overlays using only compass, 2 VOR beacons, clipboard, and exploration wells. |
| **5. Space Suit Helmet & Nav Satellites** | Visor HUD gated on equipped helmet; GPS dot gated on orbital satellites. | Helmet without satellites shows compass/VOR visor only; launching satellites unlocks live GPS dot. |
