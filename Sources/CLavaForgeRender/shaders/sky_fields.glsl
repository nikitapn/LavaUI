  // The sky (lf_renderer_set_sky), as GpuSky in renderer_internal.hpp; read
  // by sky.glsl. World space, directions unit.
  vec4 skyFrame;       // xyz: the planet's centre, w: its radius (0: no sky)
  vec4 skyAir;         // x: the air's scale height, y: the sun's strength, z: how many bodies
  vec4 skySun;         // xyz: towards the sun, w: its angular radius
  vec4 skyColor;       // rgb: sunlight's colour, linear, w: how much of the sun shows (eclipses)
  vec4 skySystem[3];   // rows of the turn from the world's axes to the stars'
  // What the air sends down, by how high the sun stands (skyRow): straight
  // up, and along the horizon towards the sun and away from it.
  vec4 skyZenith[16];
  vec4 skyToward[16];
  vec4 skyAway[16];
  // Three per body, farthest first: xyz towards it and its angular radius;
  // its colour and how much sunlight reaches it; from it towards the sun.
  vec4 skyBodies[24];
