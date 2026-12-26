# Forge rockets and satellites

**Design, nothing of it is built.** Players put a rocket together from parts, fuel it
with what their oil field and their dam give, write the program that flies it, and
leave a satellite in orbit that they built as well. It is on hold until the user
says to begin.

What is there already:

- The [ship](../forge/simulation/ships.cpp) is one ready-made body, flown by
  velocity. It uses no fuel and no part of it can be changed.
- Moons and planets go round on [ellipses](../forge/include/forge/sky.hpp), and
  places, turns and speeds are carried from the space of one world to another's.
- Constructs are grids of 25 cm cells that stand still for good.
- [Orbits](forge-orbits.md) has the plan for frames and contacts.

## How large the numbers are

The home planet has a radius of 10 km and 9.81 m/s² on its ground, and a day of 24
minutes. One of 30 km is being thought about. Both make space near:

| | 10 km | 30 km |
|---|---|---|
| Orbits begin, where the air is thin enough | 2 km up | 6 km up |
| Low orbit | 1.5 to 3 km: 299 m/s at 1 km | 6 km: about 500 m/s |
| Once round, low | 4 min | 7 min |
| Stays over one place of the equator | 27 km up | 47 km up |
| The ground at the equator goes east at | 44 m/s | 131 m/s |
| **Speed a launch takes in all** | **460 to 520 m/s** | **830 to 920 m/s** |

The last line comes from launches worked out in small steps, with air, and with the
pull that lessens with height. It hardly depends on the engines. A launch to the
east gets the ground's own speed for nothing, which is not taken off there.

**Real engines would be too good here.** Kerosene and LOX leave a real one at about
3000 m/s. Then a small part of the rocket is fuel, one stage always does, and nobody
needs to think. How much of the mass has to be fuel:

| Exhaust speed | 10 km | 30 km |
|---|---|---|
| 3000 m/s | 15 % | 25 % |
| 1500 m/s | | 43 % |
| 1000 m/s | 38 % | 57 % |
| 600 m/s | 55 % | |

Around 40 %, one light stage does it and a careless one does not. Over 55 % it takes
two. Proposed: **1500 m/s** for kerosene on a planet of 30 km, or 1000 m/s on one of
10 km. Methane gives 15 % more, and all give 15 % less at the ground than in space.
A rocket of 1.2 t then burns about 150 kg of kerosene and 370 kg of LOX at 30 km,
or 130 kg and 330 kg at 10 km.

### A planet of 30 km

Tried on 2026-12-26 with a planet eroded for that size (`extent` 32768, `brickDepth`
14, so cells stay 0.5 m): it opens, has its sea and air, can be walked on, and takes as
much memory and time as one of 10 km. That was without buildings or rivers.

- `planet_bake` has 10 km written in it, and needs the radius as an option.
- Its samples are three times as far apart for the same file: 23 m instead of 7.7 m
  at level 5. Nine times the file gives the old detail. Fine shapes come from
  noise near the eye either way.
- Heights grow, but snow begins at the same metres, so more of it is white.
- Nine times the ground: what is worth finding is farther apart, and roads, ships and
  beacons matter more. A beacon reaches 1.7 times as far before the ground hides it.
- Worlds that people saved stay at 10 km. They cannot be made larger.

## 1. Grids that move

The base of everything, and the hardest.

**Coming loose.** A launch clamp holds a construct to the ground. When it opens, all
that hangs together by parts becomes one body, a *craft*. Pipes and cables to
other constructs are pulled off there. A craft that rests on a clamp again can
be built on; one that flies cannot.

**One body.** Its mass, middle and resistance to turning come from its parts and
what is in the tanks. The solver gets few convex boxes, neighbours merged, and
not one for every cell. Parts keep their entities, cells and programs: what is
on a grid is worked out in the grid's own space, as now, and only the grid moves.

What has to change:

| Now | Then |
|---|---|
| A construct's place is fixed, and searches, meshes and lamps are kept in the world's space | Kept in the construct's own space, with its pose applied once. [Cache ownership](forge-orbits.md#cache-ownership) lists the places |
| Parts have no mass | Each has one, in `parts.json` |
| [Physics](../Sources/CLavaForgePhysics/include/lava_forge_physics.h) knows a body by its density | Mass, middle and turning are given, and changed as fuel burns |
| It only takes a pull, or flies to a velocity | Also forces at places |
| Pull is the same at every height | It lessens with the square of the distance |
| Nothing says that the ground turns | At 300 m/s on a planet with this day that bends a path by 2.6 m/s², whatever its size, which must be added in the planet's space |
| Pipes have water levels against the world's up | On a craft, only tanks and engines count, by what flows between them in a second |

**Limits**, for the server's sake: 2000 parts and 64 boxes a craft, and 8 craft
under thrust at once. To be measured before they are promised.

People aboard stay in their seat at first, as in the ship. Walking about in a
craft that speeds up comes later.

## 2. Batteries

| Part | Numbers proposed |
|---|---|
| Battery (`power.battery`), 1×1×0.5 m | 5 kWh, 10 kW in or out, 60 kg |
| Solar panel (`power.solar`), 2×1 m | 400 W facing the sun, 20 kg, none in shade |

They come first of the parts, since they are of use on the ground at once: a
beacon on a hill without a cable, and a dam that starts by itself. A battery is
a generator whose power depends on what is left, and a load when there is more
than others need, so it fits the [power grid](../forge/simulation/power.hpp) as it is.
On a craft they feed the controller, the radio and the valves.

A grid with a battery does not go dark at once when its only turbine stops. That
blackout is liked, so batteries give only to what is wired behind them, by a
switch that a program can set, and the main grid works as now.

## 3. Fuel

```text
Wellhead ──► Separator ──► Still ──┬─► Kerosene ──► Tank ──► rocket
                 │                 └─► Heavy oil ──► Diesel generator
                 └─ gas ──► Methane chiller (later)

Air ──► Air separator (50 kW) ──► LOX ──► Cold tank ──► rocket
```

| Part | What it does |
|---|---|
| Still (`oil.still`) | A tall column. 40 % of the oil becomes kerosene, and the rest still runs generators |
| Air separator (`gas.air`) | 0.3 kWh for each kg of LOX: 165 kg in an hour from a whole turbine. Frost on its pipes |
| Cold tank | Loses 1 % of its LOX an hour, as white vapour |
| Methane chiller | Instead of the separator's flame. Later |

Pipes carry one thing each. A pipe that had oil in it does not take LOX: oil and LOX
together burn, by the [fire](forge-geology.md#fire) there is.

**Time is the open question.** A field gives some tens of millilitres a second. At
40 ml/s the kerosene for the rocket of 1.2 t takes about 3 hours, and its LOX 2 hours
of a turbine. Tanks fill while people do other things, but a failed launch
costs an evening. See the decisions.

## 4. Engines and tanks

| Part | Mass | Thrust | |
|---|---|---|---|
| Engine, small, kerosene | 40 kg | 20 kN | Burns 13 kg/s at 1500 m/s. Lifts 1.3 t well |
| Engine, large, kerosene | 150 kg | 90 kN | For a first stage |
| Engine, vacuum, methane | 50 kg | 15 kN | With the methane chiller |
| Tank, 1×1×1 m | 40 kg | | 1 m³ of kerosene, LOX or methane |
| Nitrogen thruster | 5 kg | 200 N | Turns a satellite |
| Fin | 10 kg | | Keeps the tail behind in air |

- **Thrust pushes where the engine is.** An engine off the middle turns the rocket
  over, and so does one that quits. The nozzle swings by 6° to steer.
- An engine starts by battery, takes a second for it, and throttles from 40 to 100 %.
- A tank that runs dry on one side shifts the middle. Pipes between tanks even
  that out, or make it worse.
- The flame digs into soft ground and throws up dust. Rock and concrete stand it,
  so a launch pad is worth building. It also lights spilled oil.
- Air pushes back by how wide a craft is towards it. Heating is left out.

**When it goes wrong.** A hit of over 8 m/s breaks the parts that touch, and what
hung on them is a craft of its own. Tanks burst, and burn if there was fuel and
LOX. That leaves a crater in the voxels and wreckage to pick up.

## 5. The flight controller

A part with a processor (`flight.computer`), programmed like the
[PLC](forge-plc-programming.md) and with the same editor. It keeps a direction and
limits the acceleration by itself; when to do what is the player's program.

| Function | |
|---|---|
| `ALTITUDE()`, `CLIMB()`, `SPEED()` | From its own instruments, m and m/s |
| `APOAPSIS()`, `PERIAPSIS()` | Height of the orbit it would have with engines off |
| `POINT(bearing, pitch)` | Which way the nose goes, held by nozzles, fins and thrusters |
| `THROTTLE(engine, share)` | 0 switches it off |
| `LIMIT_G(g)` | Never more than this |
| `SEPARATE(id)`, `CLAMP(id, on)` | Lets go |
| `FUEL(tank)` | 0 to 1 |

Without anything between them, a person at the controls can fly it by hand. Then it
is hard, and a first program of twenty lines does it better. That is the game.

It keeps to the rule of [navigation](forge-navigation.md): nothing gives a place
on the planet until satellites do.

## 6. Stages and orbits

**Separation.** A separator ring holds two halves of a craft. When it goes, they are
two craft, pushed apart at 1 m/s, and each keeps its own entities, tanks, programs
and batteries. No mass, fuel or charge is made or lost in it.

**In orbit, at rest.** A craft over 2 km up with its engines off, and touching nothing,
leaves the solver (6 km on a planet of 30) and gets an [`Orbit`](../forge/include/forge/sky.hpp) round its body, as
the moons have. Then it costs almost nothing however many there are, is where it
should be after a load, and cannot drift by rounding. It is a body again when an engine
starts, it comes down to 2 km, or somebody comes within 500 m of it.

This departs from the bodies that all pull at each other in
[Orbits](forge-orbits.md#orbital-motion). Moons already go on ellipses, and a satellite
that stays where it was put is better to play with than one that a moon slowly
throws out. The world whose pull is strongest counts, and going over from one to
the next is there for the ship.

Satellites go by the world's ticks, never by the sky's speed: at a sky a thousand
times faster, moons race and satellites do not. The ground then turns faster under
them too, which breaks the orbit that stays over one place. The game runs at 1.

## 7. What a satellite does

It is a craft like any other, built on a grid: a frame, a battery, panels, a
processor, thrusters, and something that makes it worth it:

| Payload | What it gives | Needs |
|---|---|---|
| Relay | Beacons are heard past the hills, by way of it | 1 in sight |
| Camera | Pictures of the ground on a screen, for the survey board | Light below |
| Radar | Domes and wet ground, roughly, along its path | 2 kW |
| Clock | A place on the receiver and the map | 4 in sight at once |

Four clocks in sight everywhere take about 24 of them, so they are worked out for
one region first, with 4 to 6 in orbits that stay near it. Until then the first
relay is a reward in itself, after one good launch.

## Multiplayer

- The server works out all craft, however far players are, as it does with ships.
- A craft under thrust is sent as a body, 20 times a second to those near and
  less often to others. One in orbit is sent once, as its orbit.
- What moves in a craft's own space stays the same while it flies, so parts are
  not sent again.
- Whoever leaves while flying leaves the program in charge.

## Steps

Each one can be played before the next is begun.

| | Built | Done when |
|---|---|---|
| 1 | Batteries, solar panel | A beacon with no cable is heard through a night |
| 2 | Moving grids: clamp, mass, one body | A platform with 500 parts is let go on a slope, slides, rests, sleeps, and is the same after a load |
| 3 | Engines, tanks, forces, fuel from a tap | A test stand measures thrust, and a badly balanced craft falls over |
| 4 | Flight controller | A hop to 300 m and back, by a program |
| 5 | Still, air separator, cold tank | That hop, with fuel from one's own oil and dam |
| 6 | Breaking and burning | A failed launch leaves a crater and wreckage |
| 7 | Separation, orbits | A craft goes round for a day with nobody there, and the tick does not notice |
| 8 | Relay, then clocks | A beacon behind a hill is heard, then a place is shown to 10 m |

Fuel comes after the first hop, so that flying is known to be fun before the
factory for it is built. Methane, seats for more, docking and walking aboard come
after step 8.

## Tests

- A craft with 500 parts has the mass and the middle that its parts and fuel add up to.
- With engines off in space, energy and spin stay the same to 0.1 % for an hour.
- A craft put on its orbit and taken off it again is within 1 cm and 1 mm/s.
- Coming apart keeps mass, momentum, fuel and charge.
- An engine under the middle climbs straight, and one 10 cm aside turns the craft as
  worked out by hand.
- A launch in small steps and the game's own agree on the fuel to 5 %.
- 100 satellites and 8 craft under thrust: the tick stays under 8 ms.

## To decide

1. **The planet**: 10 km or 30 km? It comes first, since every number here follows from
   it. Proposed: 30 km. Then also the exhaust speed: about 40 % fuel, so that weight
   matters and stages help, or over 55 %, so that nobody gets there without two?
2. **How long fuel takes**: hours for each launch as worked out above, or a still and
   an air separator five times faster than they would be?
3. **Is a wreck lost?** Proposed: parts that broke are gone, and whole ones can be
   picked up and used again.
4. **The ready-made ship**: does it stay as it is, for getting about, or go once
   players can build their own?
5. **Satellites above one place** of the equator, at 27 or 47 km: allowed for all, or only for relays?
   They make navigation easy for whoever gets there.
