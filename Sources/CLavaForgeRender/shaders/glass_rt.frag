#version 460
#extension GL_EXT_ray_query : require
#extension GL_GOOGLE_include_directive : require
// The bottle on RT GPUs: the wax shadows the liquid's glow and ends it.
#define RAY_TRACED 1
#include "glass_body.glsl"
