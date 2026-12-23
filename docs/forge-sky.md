# Forge: sky, day and night

A scene with a planet can have a sky: a sun, moons and other planets on fixed
orbits, the planet's turning, its air and the stars. Voxel properties → Day and
Night turns it on; the sliders set the hour, the length of the day, the lean of
the axis and how fast the sky goes. It is saved with the scene, with the time it
has got to.

## What moves

`SkySystem` (`Sources/LavaForgeCore/SkySystem.swift`) is a formula of time, not
a simulation: Kepler orbits around parents, so nothing drifts and any time can
be asked for. The home planet stands still, as its terrain, water and buildings
need, and the sky is turned around it instead. Bodies are seen from the camera
and not from the planet's centre: the moon is only eight radii away.

A planet of 10 km is not the Earth scaled down, so distances and sizes are
chosen to look right from the ground. The bodies are only lights and discs for
now: nothing pulls on anything, and there is nowhere to land.

`Engine.skyTime` is the clock. It runs with the scene (pausing stops it) and is
not part of undo; changing the length of the day keeps the hour.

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
  moonlight (`drawnSky`), so that there is something to see by.

Studio light replaces the sky, which is handy for building at night: the
viewport's shading menu has both, Studio and Sky.

## Not done

- No haze over distant land; it keeps its colours up to the horizon.
- Mountains throw no shadows further than ray-traced shadows reach, so a valley
  is lit until the sun is under the level horizon.
- Without ray tracing the sun and moon cast no shadows.
- Moons raise no tides, and the turning of the planet is not felt.

## Trying it

The agent's `set_sky` takes `enabled`, `day_minutes`, `tilt_degrees`, `speed` and
`hour`; `get_settings` says where every body is.
