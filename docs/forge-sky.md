# Forge: sky, day and night

A scene with a planet can have a sky: a sun, moons and other planets on fixed
orbits, the planet's turning, its air and the stars. Voxel properties → Day and
Night turns it on; the sliders set the hour, the length of the day, the lean of
the axis and how fast the sky goes. It is saved with the scene, with the time it
has got to.

## What moves

`SkySystem` (`Sources/LavaForgeCore/SkySystem.swift`) is a formula of time, not
a simulation: Kepler orbits around parents, so nothing drifts and any time can
be asked for. No world of the scene is moved, as its terrain, water and buildings
need, and the sky is turned around the one the camera is at instead. Bodies are seen from the camera
and not from the planet's centre: the moon is only eight radii away.

A planet of 10 km is not the Earth scaled down, so distances and sizes are
chosen to look right from the ground. Bodies pull on nothing but
what is on them.

`Engine.skyTime` is the clock. It runs with the scene (pausing stops it) and is
not part of undo; changing the length of the day keeps the hour.

## Other worlds

+ Add ▸ Moon makes a small world of craters and dust without air
(`VoxelConfig.moon`, `LF_CMS_SCENE_MOON`, `planet::moonHeight`). To go there,
select it, press G to see it whole, and Walk: that lands where the camera looks.
Digging, building, water, crates and walking are the same as at home, with its
gravity.

- **A world is a body of the sky** by `CelestialBody.node`. A new one takes the
  first moon of home that is only a disc, and that moon gets its size and pull
  (`settleMoons`). With both moons taken, another is just a planet of the scene.
- **Where the scene has a world is not where it is.** Worlds lie 60 km apart
  along X and stay there. Which one a place belongs to is `Engine.world(at:)`: the
  one it is fewest radii from. Under a sky the others are not drawn there but
  as bodies, where their orbits have them. Under Studio light they are drawn
  where the scene has them.
- **The camera belongs to a world** (`OrbitCamera.world`): the one whose surface is
  nearest where they are in the sky, never where the scene has them. When another
  is nearer by a fifth, `followCamera` carries it over into that one's space,
  with the same view of the same sky. So one can fly from a moon home. Setting
  `target`, as framing does, is a jump: the planet nearest there takes it.
- **The scene's other worlds are seen as they are.** Each of the three widest in
  view is drawn first into a picture of its own (`WorldPictures.swift`,
  `lf_renderer_allocate_picture`), from where the camera is in that world's
  space, by the same shaders and with its own light, sea and air. The sky shows
  the picture where the world is (`skyPictured`), behind the air here. So being
  carried over changes nothing in view. Its detail is chosen for that distance
  (`detailEye`). A small one is drawn larger and averaged, and is shown up to
  twice as bright, which has worn off by the time one is carried over.
- **What is selected on another world** has no arrows, for it is not where the
  scene has it. A ring marks its world in the sky.
- **The sky from a moon** is `SkySystem.state(at:from:on:)`. A moon always turns
  the same side to home (its -X), so home hangs in one place, swaying a
  little, and a day there is about as long as the moon takes round. The hour
  slider sets the hour where the camera is.
- **Without air** (`LFSky.airless`) the sky is black by day with all its stars, and
  light is not coloured. Shadows keep some light to see by.
- The water of the worlds one is not at goes on running, and keeps its lakes.

## Ships

+ Add ▸ Ship puts one where the camera looks, or before the walker. Walk up the
ramp to the helm and click. Space takes off; WASD, Space and C fly, the mouse
turns, Q and E roll, Shift is faster. A click has it land by itself, and once it
stands a click leaves the helm. The wheel goes to the view from the helm. Let go
of everything and it stays where it is.

- **A ship is a loose node** with the ship's mesh (`ShipModel`,
  `PrimitiveKind.ship`): it is saved, moved and undone like a crate. Only its
  engines are its own (`ShipController.swift`).
- **It is flown by velocity**, not by forces (`LFPull.driven`): slower the
  nearer the ground and what is ahead, up to 1 km/s, and 2.5 km/s with Shift.
  Near the ground it comes level.
- **Cargo.** Loose things in the cabin when it takes off keep their place in it,
  without bodies, and are loose again once it has landed.
- **Between worlds** it goes over where the camera would, when another surface is
  nearer by a fifth (`crossOver`). Place, attitude, spin and velocity are carried
  (`SkySystem.carried`), so that nothing jumps.
- Whoever leaves in mid-air (Esc), or loads a scene saved in flight, finds
  it on the ground: a ship nobody flies lands. In water it stops at the
  surface and floats. One that fell over turns itself up again.
- There is no fuel, damage or docking, nobody can walk about in one that flies,
  and the game player shows only its painted hull.

## How it is drawn

`lf_renderer_set_sky` fills the sky block of the lights buffer
(`shaders/sky_fields.glsl`, `GpuSky`). `shaders/sky.glsl` has the rest:

- **Air** scatters sunlight along each sky pixel's ray: 14 steps, with
  Chapman's function for the way to the sun, so it is right from the ground
  and from orbit. The scale height is 2.5 % of the radius. A little ozone keeps
  dusk from going green, and low sunlight is dimmed as if it crossed more air
  than a small planet has.
- **Surfaces** take ambient light and reflections from tables of the sky by the
  sun's height (`skies.cpp`, the same air on the CPU). The tables are used at the
  place being lit, so the night side is dark while the day side is lit. Keep
  the constants in the two files the same.
- **Sun and moon** are directional lights with position (1, 0, 0). That marks
  them as the sky's: the air colours them and they set. They come first in the
  list, as only the first few lights have denoised shadows.
- **Nights** are far brighter than real ones, both starlight (`kNightGlow`) and
  moonlight (`skyLook`), so that there is something to see by.

Studio light replaces the sky, which is handy for building at night: the
viewport's shading menu has both, Studio and Sky.

## Not done

- No haze over distant land; it keeps its colours up to the horizon.
- Mountains throw no shadows further than ray-traced shadows reach, so a valley
  is lit until the sun is under the level horizon.
- Without ray tracing the sun and moon cast no shadows.
- Only the camera and ships travel between worlds. What is thrown up falls back.
- No world has clouds. Only the painted planets that are no place in the scene do.
- Moons raise no tides, and the turning of the planet is not felt.

## Trying it

The agent's `set_sky` takes `enabled`, `day_minutes`, `tilt_degrees`, `speed` and
`hour`; `get_settings` says where every body is.
