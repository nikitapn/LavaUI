# Forge geology: rock, ore, oil and groundwater

**Status: agreed. Steps 0 to 7 are built, the rest is not.** Numbers marked
*guess* are to be tuned by playing. What was [decided](#decisions) is at the end.

**Recommendation.** Compute what the ground was made like from a seed, and save
only what players changed. Treat an oil field as one tank with a pressure, not as
fluid in voxels. Begin with rock layers and a core drill, then one oil field with
one well.

The loop to reach first: drill cores, read the layers, find the trap, tap it, and
keep it under control.

## Three kinds of data

| What | Where it lives | Size |
|---|---|---|
| Rock, ore veins, oil traps as they were at first | A function of place and seed | None |
| Deposits somebody placed by hand | The scene file, next to `constructs` | A line each |
| Fields that were tapped, wells, core logs | The world's save | Some hundred bytes each |

`world.json` is written last and moved into place, so a save is always whole.
Geology goes into it as one more optional part, like `turning` and `motors` for
the grid. It needs a file of its own only if core logs grow to megabytes.

**Ore needs no saved layer.** The [few numbers of a vein](#ore) give it for every
place, and the ground's edits keep where somebody filled something in.

### The seed is a secret

Guests load the same planet files as the server, which only sends hashes of them.
A guest who knew the geology seed could compute every oil field. So:

- The server draws the seed when a world is first started and keeps it in the save
  alone. It is not the seed of the terrain, which guests need.
- Guests are told what instruments found: core logs, gauge readings, ore that is
  laid bare. Never the seed, nor a field's true size.
- A scene file that has a drill in it keeps the seed too, or its cores would show
  other rock when it is opened again. Who starts a server for others from a scene
  should give them the scene without its `geology`.
- Deposits written into a scene file can be read by whoever has the file. That is
  fine for a tutorial, and not for a competition.

## Rock layers

One function, `Geology::at` ([geology.cpp](../forge/simulation/geology.cpp)), gives the kind of rock at any point: topsoil, clay,
sandstone, shale, limestone, granite. Layers go by height over the planet's
middle, bent by slow noise. They do not follow the surface, so a valley or a pit
cuts through them. The walls of a pit do not show them, for the
[reason given under ore](#ore).

An oil trap bends the layers over it into a dome:

```text
   surface ────────────────────────────
   sandstone       ___-------___
   shale (seal) ___-------------___      <- higher here than all around
   sandstone       (  gas        )
     (reservoir)   (  oil        )
                ~~~~~ water ~~~~~~~
```

This is what makes prospecting a skill. Someone who finds the shale 20 m higher in
one core than in another knows which way to go, with nothing drawn on a map.

Traps come from the seed too: the planet is cut into areas of two kilometres
(*guess*), and an area has one trap or none. Finding the traps near a place is
then a look at a few areas, not a search.

### The core drill

A part (`drill.core`) that stands on the ground, needs power, and drills straight down at 0.5 m/s
(*guess*), to 150 m at most. The hole is real, a metre wide, and no undo of the
brush fills it in. The drill has no mud, so it stops a metre into any oil. It leaves a core log: from where to where, and which
rock. How deep it is is saved, and the log worked out from that. A touchscreen that is
tied to a drill draws the cores of the six nearest ones side by side, by height:
the strata graph.

## Oil fields

A field is one tank of pore space with an even pressure `p`, whatever its shape.
Wells take out or put in, and

```text
dp/dt = (put in - taken out) / (c · V)      c: how springy it is, V: pore volume
flow of a well = J · (p - pressure at its bottom) · opening of the choke
```

That is a few additions for each field and tick. All fields can run always,
however far away the players are, as everything else on the server does.

A first field, with numbers that fit each other (*guess*):

| | |
|---|---|
| Depth | 120 m |
| Pore volume, of it oil | 1000 m³, 700 m³ |
| Pressure at first | 1.5 MPa |
| Weight of a full column of oil / of water | 1.0 / 1.2 MPa |
| `J`, `c` | 10⁻⁸ m³/s per Pa, 2.1 · 10⁻⁷ per Pa |

What follows from them:

- It flows by itself at 5 litres a second, because 1.5 is more than 1.0 MPa.
- That gets slower, and ends after about 105 m³: a seventh of the oil.
- The rest needs injected water. One of today's pumps lifts 30 m, which is
  0.3 MPa, and the water in the well adds 1.2: just enough to push 4.7 litres
  a second into a tired field. The river does the rest of the work.

The share of water in what comes up grows with how much of the field was swept,
`x³ / (x³ + (1 - x)³)`: little for long, then nearly all. `x` is the water in the
field over 55 % of the oil it had, and less than that when the injection well is
nearer than 80 m to one that gives: then the water takes the short way. The field
above gives 105 m³ by itself, 299 with water pressed in from far enough, and next to
nothing more from 20 m.

### What is built

| Part | What it does |
|---|---|
| Oil Rig (`drill.oil`, 8 kW) | Drills to 5 m into the oil, or to 200 m. How far it is `open` is how heavy its mud is: 1 to 2 kg/l, 1.1 at first |
| Mud Tank (`drill.mud`) | 12 m³ of mud for a rig within 15 m. Comes full, and makes more from water by its pipe. The rock it carried up is piled at the end of its belt |
| Blowout Preventer (`well.preventer`) | Its lever shuts the well within 15 m, without power |
| Wellhead (`well.head`) | Goes on the hole when the rig is gone, exactly and by itself. Its choke lets out as much as is wanted, and as there is room for at the other end of its pipe |
| Injection Wellhead (`well.injector`) | Goes on a hole as a wellhead does, and presses the water of its pipe into the field, as hard as that is pumped |
| Oil Separator (`oil.separator`) | What comes from the well in at one end, oil out at the other, up to 10 l/s. Water runs out at the side, and when that is full nothing more comes. The gas burns at the top of its pipe |
| Storage Tank (`pipe.tank.large`) | 70 m³, for water or for oil |
| Diesel Generator (`power.generator`) | 50 kW at 400 V, with 20 l of its own. Starts in 3 s by its battery, whatever the grid does |

A touchscreen tied to a rig or a wellhead shows what belongs to it. The **well**
is a thing of its own ([wells.cpp](../forge/simulation/wells.cpp)): it stays when
the rig is taken down, and pours out oil if nothing holds it. The field and the
hole are in [oil.cpp](../forge/simulation/oil.cpp), which knows nothing of the
world and is tested alone.

A trap has oil when there is sandstone under shale 60 to 130 m below the ground
over its middle. A field holds 600 to 3000 m³ of pore space and presses 1.15 to
1.45 times as hard as water of that depth. Rock cracks at 1.35 times that.

Still open: oil that runs into a river soils its bed and does not float, a kick is
told by the flow alone, and programs cannot work wells yet.

### Drilling, kicks and blowouts

While drilling, the hole is full of mud whose weight holds the pressure back. The
player picks how heavy it is.

- **None:** mud also carries the rock up. Without a mud tank the bit is stuck after
  3 m. A metre of hole takes 0.06 m³ of mud, and the rock of it lies on the heap.
- **Too light:** at the reservoir oil pushes the mud up. The gauge shows it some
  seconds before it arrives. That is a kick.
- **Shut the blowout preventer** in that time, and it is a scare. It works from
  stored pressure, without electricity. The button on a touchscreen does need
  power, so there is a lever on the thing itself.
- **Too late, or none was built:** a gusher, at full flow, until somebody closes
  it or the pressure is gone.
- **Too heavy:** the mud goes into the rock and that well is poorer for good.

Later, open the choke too far and the same thing can happen from a finished well.

A gusher is drawn as the jets of a pipe's outlet are, in black. What it spills runs
over the ground to the lowest place it can reach, with a pool round the well, and
soaks in: 50 litres for each place of some two square metres, up to 3000 places for
a well. That is a material of the ground like rock or snow (5), so it stays, others
see it, and only digging it away cleans it. **It does not go into the water
simulation**, which knows one fluid and accounts for every drop of it.

### Oil in pipes

One line of pipes, one fluid: water, oil, or what comes from a well. Building
something that would join two of them is refused, as cables of different volts are.
What a tank holds decides too, and a valve that is shut does not part two fluids.
What comes from a well is mixed, so a **separator** stands between it and
everything else. It hands on oil, burns the gas, and gives water at an end of its
own. That one, the injection wellhead and the mud tank are tanks to `PipeNetwork`,
which the machine takes water out of or puts it into (`lf_cms_flood_trade_tank`), and
the water's books are told of both. The one on an injection wellhead is a pipe 60 m
high: how far a pump fills it is the pressure there.

Lines of oil are not in `PipeNetwork`, which is a part of the water and counts all
that is in it as water. They are in `forge/simulation/oil_lines.cpp`, by the same
pipes, valves and tanks. There is no pressure in them: a few litres a second hardly
need a push in pipes this wide. Ten times a second:

1. Generators fill up from the tanks on their line, and tanks level out.
2. The room that is left, through each separator, is the most the wellheads may
   let out. With no room or no pipe a wellhead gives nothing, and keeps its pressure.
3. What they gave goes to the generators first, then to the tanks.

Not there yet: pumps do nothing in a line of oil, height does not matter to it, and
oil in a tank that is taken away is gone (put up again by undo it is as it was).

### What the oil is for

A **diesel generator**. It starts in a dark grid, without a river: a dead dam is
started by a small generator that runs on what the dam's pumps brought up. It burns
what it gives, by 35 % of what is in the oil, and 3 kW more to turn at all. Programs
switch it with `SET_TURBINE`, as they do a turbine.

**Why fields are small.** A litre of oil holds about 36 MJ. A 50 kW generator
burns some 4 millilitres a second, so 5 litres a second would feed over a thousand
of them. So the fields in the game are about a hundred times smaller than the one
above, which is there to show how the numbers fit.

## Ore

Veins are thin sheets that follow a crack through the layers, so one that shows on
a hillside can be followed down. A vein is a few numbers: its middle, two
directions, how long (64 to 154 m), high (48 to 100 m) and thick (1.4 to 3 m) it is, a
seed for how it bends, and iron or copper. From those anybody works out alike how
much of a place is ore ([vein.hpp](../Sources/CLavaForgeCMS/voxel/cms/vein.hpp)).

**Where they are.** The server rolls them from the geology's seed, about one for
each two areas of 220 m, and also on worlds without air. Half of them come out of the ground,
in patches where the soil is worn off. The others are 8 to 38 m down, for cores or
luck. The height goes by the ground when somebody first comes near, so a vein is
saved with the world from then on.

**Who knows.** Guests never have the seed. They are told of a vein that comes out
of the ground once somebody is within 250 m, and of any other once a cut or a
drill touches it. A core log names the ore, `IRON ORE` or `COPPER ORE`.

**Drawing.** The ore is worked out for each vertex while the ground is meshed. A
vertex had no number left, so it goes into the length of the normal: 2 is all iron
and 3 all copper. The walls of a dug hole show it as natural ground does.

**Filled ground has none.** It gets material bytes of its own, which look as rock
and soil do but never show or give ore, also when painted or dug into again. So
nobody can fill a hole and mine it twice.

**Digging it** leaves lumps, one for each half cubic metre, which can be carried.
A cut leaves at most 12 of a kind and a world holds at most 400 loose things that
way; the rest is dust. Such a cut cannot be undone, or its ore would be there
twice. A drill grinds what it goes through and leaves no lumps.

Nothing uses the lumps yet. Layers of rock are not drawn in a pit's wall either: that would give a
guest the shape of a dome, so they wait until that is thought through.

## Groundwater

Real flow through soil in 3D is far too much work. Instead
([groundwater.cpp](../forge/simulation/groundwater.cpp)):

1. **A level.** At every place the groundwater stands as high as the open water
   within 160 m, less 4 cm for each metre to it, and never over the ground.
   Farther away it is 35 m down, on worlds with air. Rivers, lakes, dammed water
   and flooded pits all count, if they are over 30 cm deep.
2. **Seeping.** Where somebody dug below that level water comes in, by how far
   below it is and by the rock:

   | Rock | Litres a second for each metre |
   |---|---:|
   | Sandstone | 48 |
   | Soil | 36 |
   | Limestone | 30 |
   | Clay | 9 |
   | Granite | 4 |
   | Shale | 2.5 |

   A pit takes in 150 l/s at most, and less the fuller it is.
3. **Drawdown.** 12 m³ taken out lower the level there by a metre, and with a third
   of that 25 m away. Most of it is back after five minutes.

What was dug within 5 m is one pit, known by its deepest place, and a world has 200
at most. One place a second looks round for open water, a few rays each tick.
A pit that is filled is none any more. Holes of drills are cased and stay dry. The water
counts as added, so the books still balance: no river has less for it.

Pumps lift 50 litres a second, so a pit in clay needs one, and one in
sandstone two or three, started one after the other or the grid trips.

### The water well

A part (`well.water`, 400 V, 8 kW) that drills by itself at 0.5 m/s until it is 10 m in
the water, 60 m down at most, and pumps from then on: up to 50 l/s, into a
tank that presses it 12 m high into its pipe. In tight rock it gives less. It lowers
the level around it as a pit does, so a few of them round a pit keep much of
the water out. With its pipe shut it waits. `SET_PUMP` switches it, and a
touchscreen tied to it shows what it gives and how deep the water stands.

### Float switches

Programs switch pumps with `SET_PUMP(n, on)`, and read `TANK_LEVEL(n)` and
`WATER_DEPTH(n)`: the water where a float sensor (`logic.float`) stands. See the
[PLC functions](forge-plc-programming.md#4-vm-execution-model--hardware-syscall-abi).

## Steps

Each one can be played before the next is begun.

| | Built | Done when |
|---|---|---|
| 0, built | `SET_PUMP`, `TANK_LEVEL`, float sensor | A program keeps a tank full through a night |
| 1, built | `rockAt`, traps, core drill, log on a screen | Two people find a dome with cores alone, in a world neither knows |
| 2, built | One field, well, mud, preventer, choke, gusher | A careless well blows out, and a careful one flows until the pressure is gone |
| 3, built | Separator, oil in pipes, diesel generator | A dark grid is started without its dam |
| 4, built | Injection well, share of water | A tired field gives at least twice as much as it did by itself |
| 5, built | Ore veins | One vein is followed 30 m into a hill |
| 6, built | Groundwater, drawdown, water well | A pit by the river drowns without pumps, and not with them |
| 7, built | Seismic thumper, fire | A dome is seen on a line of 480 m, and a gusher that nobody stops burns |

### The thumper

A part (`seismic.thumper`, 400 V, 5 kW) in
[seismic.cpp](../forge/simulation/seismic.cpp). Sixteen times, every four seconds,
it drops a weight, and the ground gives way under it by up to 60 cm. Ears lie on
a line of 480 m along its X, red to one side and green to the other, and light
up as the blow goes by.

- The rock is looked up once for 60 places, every 2 m down to 150 m, one place a
  tick. That takes no digging and is kept nowhere: a save has only how many blows
  there were.
- A blow gives a picture in which each cell is what most of seven guesses round
  it say. The guesses are off by up to 27 m to the side and 15 m up and down after
  one blow, and by 8 m and 4.5 m after sixteen. So a thin layer is never clear.
- It never says where oil is, or ore. It shows domes, and sandstone under shale: then a
  core drill has to look.

Two lines across each other find the middle of a dome.

### Fire

In [fire.cpp](../forge/simulation/fire.cpp). What burns is oil on the ground, by
the places a well has soiled, and a gusher itself.

| | |
|---|---|
| Sets it on fire | The flame of a separator within 12 m, a generator that runs within some 4 m, or a rig that runs for 30 s in what gushes up round it |
| Goes on | To the places beside it after 3 s; each burns for 45 s and then has no oil any more |
| A gusher | Burns as long as it flows, and soils nothing more meanwhile |
| Puts it out | Water over 10 cm deep, a jet from a pipe within 5 m, earth on it, or digging it away. A gusher only by water, or by shutting it: preventer or wellhead |
| Does | Stops every motor and engine within 3 m, and 9 m of a gusher, for as long as it burns. Nothing is lost |

At most 256 places burn in a world at once. Guests are sent all of them when any
changes, twice a second at most.

Not there yet: oil in tanks and pipes does not burn, nor do people or what is
built, and there is no wind.

## Tests

- `rockAt` gives the same for a place on every machine and in every order.
- A field's oil: what is in the ground, the tanks, the spill and the generator is
  always what there was at first.
- A field that nobody is near loses pressure as one that somebody watches.
- Saved and opened again, a field goes on to the last bit.
- What the server sends a guest never has the seed, nor a field that no instrument
  has found.
- Injecting never gives more energy than its pumps took and the oil held.

## Decisions

1. **Small fields.** They give some tens of millilitres a second, enough for a few
   generators, so that each find matters. The first field above shrinks by about a
   hundred, and its ratios stay. The injection well then takes a small part of
   what a pump gives.
2. The core drill costs time and power, and nothing else at first.
3. A field can be emptied for good.
4. Core logs are for all players of a world.
5. Spilled oil is only seen at first, and burns since step 7.
6. Step 0 comes first.
