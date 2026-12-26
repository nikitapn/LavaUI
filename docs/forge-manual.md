# LavaForge Field Manual

> *Nothing in this world runs on magic. Water seeks the lowest ground, copper heats up when you push too many amps through it, heavy motors yank your grid off 50 Hz, and pressurized oil will blow your rig sky-high if you forget the mud.*

LavaForge is a civil, electrical, and process engineering game set on a living planet. Everything works by hand at first—turn a valve, flip a breaker, watch a gauge. When your site grows to multiple turbines, dewatering pumps, and an oilfield, you wire up **PLCs** and **3D touchscreen HMIs** so the plant runs itself.

---

## 1. Water, Dams & Hydroelectric Power

Water flows across the terrain according to real elevation, volume, and head.

- **Building a dam:** Place structural blocks (`struct.foundation`, `struct.cement.1/2/4`) across a river valley to hold water back and build up **head** (the height difference between upstream water and downstream tailrace).
- **Sluice gates (`struct.gate.sluice`):** Control how much water passes through your dam wall (`0%` shut to `100%` open). Use them as spillways during high flow or to regulate reservoir level.
- **Hydro turbines (`power.turbine`):** Build turbines into your dam wall where water flows from `-Z` to `+Z`. Mechanical power scales directly with **flow × head × efficiency** (up to `50 kW` at `400 V` per turbine).
- **Piping (`pipe.*`):** Pipes carry one fluid per network—**water**, **refined oil**, or **raw wellhead mixture**. The builder refuses connections that would mix two fluids (a closed valve does not separate fluids).

---

## 2. Electricity, 50 Hz Grids & Cables

Electricity is not a flat MW pool. Every wire has resistance, every generator has rotational inertia, and every electrical island runs at its own frequency.

### Voltage Tiers & Cable Grades

| Cable | Material | Cross-section | Rated V | Max Amps | Best Use |
|---|---|---:|---:|---:|---|
| **Light Copper** | Copper | `6 mm²` | `500 V` | `35 A` | Lamps, PLCs, HMIs, float sensors |
| **Heavy Copper** | Copper | `50 mm²` | `1.2 kV` | `180 A` | 400 V motor feeders, local power buses |
| **Aluminum HV (ACSR)** | Aluminum | `50 mm²` | `35 kV` | `200 A` | Long-distance 10 kV transmission on pylons |
| **Heavy Bus** | Copper | `150 mm²` | `1.2 kV` | `400 A` | Main hydro switchyards |

- **Thermal overload ($I^2 R$):** Brief motor startup spikes are absorbed by the cable's thermal mass, but running sustained current above `Max Amps` heats the conductor until it **melts open**, isolating everything downstream.
- **Insulation breakdown:** Connecting a `400 V`-rated cable to the `10 kV` high side of a step-up transformer causes an immediate **arc fault** and destroys the cable.
- **Long runs:** Pushing `20 kW` at `400 V` (`50 A`) over 300 m wastes huge power and sags voltage. Step up with a **Transformer (`power.transformer`, 400 V → 10 kV)**, string cheap **Aluminum HV** cable across **Pylons (`power.pylon`)**, and step back down at your mine or oilfield (`25×` less current, `625×` less line loss).

### 50 Hz Frequency, Motor Inrush & VFDs

- **Grid frequency:** Your generators' governors open and close to hold `50.0 Hz`. If frequency stays below **`47.5 Hz`** or above **`52.5 Hz`** for more than `0.2 s`, protection relays **trip the breakers** and the island goes dark.
- **Induction motor inrush:** Heavy pumps and drills draw **~5× rated power** for a second or two when started Direct-On-Line (DOL). Starting two large pumps on the same tick on a small hydro turbine will drag frequency under `47.5 Hz` and trip the grid.
- **Three ways to solve motor starts:**
  1. **Stagger starts in a PLC:** Wait a few seconds between starting pump #1 and pump #2 so the governor recovers `50 Hz`.
  2. **Use a VFD (Variable Frequency Drive):** Ramps speed smoothly over several seconds, eliminating the 5× inrush spike (at the cost of a small ~4% conversion loss).
  3. **Add spinning reserve:** Keep a second turbine online to add rotational inertia.

### Batteries & Solar Panels

- **Solar panel (`power.solar`, 2 kW / 400 V):** turns with the sun by itself. A low sun gives less, and night, a hill or a wall in the way gives nothing. When its line wants more than it has, it stays off instead of flickering, and comes back without anybody going there.
- **Battery (`power.battery`, 1 kWh / 400 V, 10 kW in and out):** has two sides that are not one line.
  - **Blue** charges it, only with what the grid there has to spare, so it never trips a turbine.
  - **Amber** feeds what goes on when the blue side is dark: a beacon, a PLC, the lights of your control room.
  - A tenth is lost on the way through. The bar on its front, or a touchscreen tied to it, shows how full it is.
- **The rest of the grid still goes dark** when its only turbine stops. Tie the amber side to it as well if you want the battery to step in there.
- An empty battery starts again once it could feed what is behind it for half a minute. One that is asked for more than 10 kW trips, and has to be switched on again.
- **In a program:** `TANK_LEVEL(id)` is how full a battery is, and `SET_TURBINE(id, on)` switches a battery's output or a panel.

A beacon of 25 W needs one of each and no cable. A lamp of 1 kW takes about a fifth of a battery in a night.

### Black Start Procedure
If your grid trips and goes dead, motorized gates, pumps, and PLCs lose power:
1. Shed heavy loads (turn off pumps and rigs).
2. Start a **Diesel Generator (`power.generator`, 50 kW / 400 V)**—it cranks from its own battery in 3 seconds with zero grid power.
3. Energize your control room / PLCs, reset tripped breakers, bring your hydro turbines back online, and re-engage loads one by one.

---

## 3. Automation: PLCs & 3D Touchscreens (HMIs)

Once manual switches get hectic, automate your plant with industrial controllers.

### PLC Controllers (`logic.plc`)
- Requires `400 V / 50 W` power. Its cabinet LED shows live status: **green** (running), **amber** (stopped), **red** (fault), **off** (unpowered).
- Press **`L`** (or click a PLC in Operate mode) to open your **Laptop** and write **IEC 61131-3 Structured Text (ST)**.
- Programs compile to optimized register bytecode and scan at **10 Hz** (with a per-tick instruction limit so an infinite loop faults the PLC instead of freezing the game).

#### Common Hardware Functions
| Function | Description |
|---|---|
| `POWER_MADE()` / `POWER_USED()` | Grid generation and load in watts |
| `TURBINE_FLOW(id)` / `TURBINE_HEAD(id)` | Live flow (`m³/s`) and head (`m`) |
| `GATE_OPEN(id)` / `SET_GATE(id, 0..1)` | Read or command a sluice gate |
| `SET_TURBINE(id, on)` | Enable or disable a turbine or diesel generator |
| `SET_PUMP(id, on)` | Start or stop a water pump |
| `TANK_LEVEL(id)` | Tank fill fraction (`0.0` to `1.0`) |
| `WATER_DEPTH(id)` | Water depth (`m`) at a float sensor (`logic.float`) |
| `TICKS_MS()` | Elapsed simulation time in milliseconds |
| `PRINT_REAL(x)` / `PRINT_INT(n)` | Write to the PLC console log |

#### Example: Auto-Dewatering Sump Pump
```iecst
PROGRAM SumpController
VAR
    depth : REAL;
END_VAR
    depth := WATER_DEPTH(100004);
    IF depth > 1.2 THEN
        SET_PUMP(100005, TRUE);
    ELSIF depth < 0.3 THEN
        SET_PUMP(100005, FALSE);
    END_IF;
END_PROGRAM
```

#### Remote Signals & Quality
PLCs and HMIs talk over named channels with **OPC UA-style quality** (`GOOD` vs `BAD`):
```iecst
VAR_EXTERNAL
    start_btn : BOOL QUALIFIED := REMOTE('5:4.ch1');
END_VAR
```
If the remote PLC or HMI loses power, the signal turns `BAD`. Always handle faults safely with `IS_BAD(sig)` or `VALUE_OR(sig, default)`.

### 3D HMI Touchscreens (`logic.hmi`)
- Requires `400 V / 40 W` power. Renders crisp live gauges, readouts, strata logs, and clickable 3D buttons right on the panel surface.
- Click buttons directly on the 3D screen in Operate mode, or open the **HMI Builder** to lay out custom control-room dashboards.

---

## 4. Geology & Prospecting (Finding Oil & Ore)

Finding oil and gas is deliberately hard—there is no magic ore radar, and the world's geology seed is hidden on the server.

### How Underground Rock Works
Below the surface lie stacked sedimentary and basement layers: **Soil, Clay, Sandstone, Shale, Limestone, and Granite**. These layers follow elevation (bent by gentle folding), not the surface terrain.

Oil gathers where layers are pushed up into an **anticline dome**—specifically **porous sandstone sealed underneath impermeable shale**, `60–130 m` below the surface:

```text
   surface ───────────────────────────────────
   sandstone           ___-------___
   shale (seal)     ___-------------___        <-- higher here than all around
   sandstone          (     gas     )
     (reservoir)      (     oil     )
                   ~~~~~  water  ~~~~~~~
```

### How to Find an Oil Trap
1. **Place an Exploration Drill (`drill.core`, 1.5 kW):** Supply it with power. It cuts a real 1 m hole straight down at `1 m/s` (up to `150 m`) and logs every rock layer it crosses. Because it has no drilling mud, it automatically stops `1 m` into oil if it hits a reservoir.
2. **Connect an HMI Touchscreen (`logic.hmi`):** Tie a screen to your drill. It displays a **strata graph** of the **6 nearest exploration drills side-by-side, aligned by elevation**.
3. **Walk up the dome:** Compare the elevation of the **shale** layer across two or three spaced cores:
   - If the shale sits **higher** in Core B than in Core A, the dome rises toward Core B.
   - Drill further in that direction to triangulate the crest until a core logs **`OIL`**.

### Finding Ore Veins (`Iron` & `Copper`)
- Ore forms in thin, tilted sheets (**veins**) cutting through the rock layers.
- Roughly half break through to the surface as visible outcrops; the rest lie `8–38 m` underground and can be spotted in core logs (`IRON ORE` / `COPPER ORE`) or while excavating.
- Digging into a vein drops loose ore lumps you can carry. Filling a dug hole back in never regenerates ore.

---

## 5. Drilling & Well Control

Once an exploration drill confirms oil beneath your feet, bring in heavy equipment. **Do not rush—a careless drill string will blow out.**

### Required Wellsite Setup
1. **Oil Rig (`drill.oil`, 8 kW):** Place over the target spot. Drills down to `200 m` (stopping `5 m` into the oil layer). It logs no rock, so find the oil first.
2. **Mud Tank (`drill.mud`):** Place within **`15 m`** of the rig and pipe water into it so it can mix fresh drilling mud.
   - Without mud, rock cuttings jam the bit after **3 m**.
   - Excavated cuttings are dumped in a growing cone off the end of the mud tank's conveyor.
3. **Blowout Preventer (`well.preventer`):** Place within **`15 m`** of the well.
   - **Critical safety feature:** Its manual lever operates on stored hydraulic pressure and **does not need electricity**. (An HMI button wired to it *does* need power.)

### Managing Mud Weight (`1.0` to `2.0 kg/l`)
The rig's opening control sets the density of the mud column holding reservoir pressure down:

| Mud Weight | What Happens |
|---|---|
| **Too light** | Reservoir pressure pushes oil up into the hole (**a kick**—watch the flow gauge jump). You have seconds to shut the **Blowout Preventer**. If you're too late (or didn't build one), the well erupts into a **gusher**, spraying black oil and permanently staining the surrounding terrain until pressure bleeds off or you close it. |
| **Just right** | Holds back reservoir pressure (~`1.15–1.45×` hydrostatic water pressure) cleanly while carrying rock cuttings to the surface. |
| **Too heavy** | Mud fractures into the porous sandstone and **permanently damages the well**, crippling its future production rate. |

---

## 6. Production, Separation & Waterflooding

When the Oil Rig finishes drilling into the reservoir, dismantle the rig—the cased **well** stays behind in the ground.

### Primary Production Chain
```text
Wellhead (well.head) ──► Oil Separator (oil.separator) ──► Storage Tank (pipe.tank.large) ──► Diesel Generator (power.generator)
                                 │
                                 ▼ (side port)
                           Produced Water
```

1. **Wellhead (`well.head`):** Snaps directly onto the hole that an Oil Rig drilled, and fits nowhere else. Use its **choke** to regulate flow—opening it too wide can still trigger a blowout, and if downstream tanks are full the well holds its pressure safely.
2. **Oil Separator (`oil.separator`):** Raw well fluid is a mix of crude oil, gas, and water. The separator vents/flares gas out the top, sends clean oil out the end (up to `10 l/s`), and drains **produced water** out the side port. *If the water outlet backs up, separation stops.*
3. **Storage Tank (`pipe.tank.large`, 70 m³):** Buffers oil (or water, never both in the same pipe network).
4. **Diesel Generator (`power.generator`, 50 kW / 400 V):** Burns refined oil for reliable remote power or dam black-starts.

### Secondary Recovery (Waterflooding)
Natural reservoir pressure only pushes out about **1/7 of the oil** before the well goes quiet. To recover the rest:
1. Drill a **second hole** into the same oil field—place it **at least 80 m away** from your producer well. (If it's too close, injected water takes a shortcut straight to the producer and sweeps almost no oil.)
2. Install an **Injection Wellhead (`well.injector`)** on the second hole.
3. Pipe pressurized **river water** into the injector using water pumps.
4. Reservoir pressure climbs back up and your producer flows again—more than doubling total oil recovery. Over time, the water share ("water cut") in the produced fluid rises until the field is depleted.

---

## 7. Quick Troubleshooting

| Symptom | Cause & Fix |
|---|---|
| **Grid suddenly drops to 0 V / 0 Hz** | Under-frequency trip (`< 47.5 Hz`). Shed motor loads, black-start with a Diesel Generator or reset breakers, and stagger pump startups or add VFDs. |
| **Downstream site lost power, generator still running** | A cable melted from sustained overcurrent or arced from over-voltage (`10 kV` on a `400 V` wire). Replace with heavier copper or `Aluminum HV` behind transformers. |
| **Oil Rig stopped after 3 m** | No `Mud Tank` within `15 m`, or it ran out of mud/water. |
| **Oil spraying out of the ground** | Uncontrolled kick/blowout. Pull the manual lever on the `Blowout Preventer` within `15 m` (works without power) and increase mud weight. |
| **Exploration Drill stopped before 150 m** | It hit oil! Check the attached HMI strata graph—you found the reservoir. |
| **HMI shows `NO POWER`** | Wire `400 V` power to the panel (check upstream transformers and cables). |
| **Separator stopped flowing** | Either the oil storage tank is full, or the **produced water** side port has nowhere to drain. |
