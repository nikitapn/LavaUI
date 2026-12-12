#version 460
#extension GL_EXT_ray_query : require
#extension GL_GOOGLE_include_directive : require
// The shadow visibility pass: the opaque scene once more, before it is lit,
// tracing the soft shadow of the first kDenoisedLights lights into a buffer
// of their own, with the surface each pixel saw. shadow_temporal.frag
// accumulates it over frames and shadow_filter.frag blurs what that leaves;
// mesh_rt.frag reads the result back where it draws the same surface.

#include "rt_shadow.glsl"
#include "material.glsl"

layout(push_constant) uniform Push {
  mat4 viewProj;
  vec4 eye;
} pc;

layout(location = 0) in vec3 vNormal;
layout(location = 2) in vec3 vWorld;
layout(location = 4) flat in uint vMaterialIndex;

// One light per channel: the fraction of its emitter this point sees.
layout(location = 0) out vec4 outShadow;
// xyz: world position; w: distance from the eye, 0 for "not denoised here".
layout(location = 1) out vec4 outPos;
// The shading normal, for the spatial filter's edge test.
layout(location = 2) out vec4 outNormal;

// Fixed rays per light per frame: temporal accumulation (up to 32 frames) +
// 5x5 bilateral filtering converge soft penumbras without warp divergence.
const int kDenoisedRays = 2;

void main() {
  vec3 N = normalize(vNormal);
  outNormal = vec4(N, 0.0);
  outShadow = vec4(1.0);

  // Wax is remeshed every frame, so no history would survive on it; the
  // forward pass traces its shadows itself, as it always did.
  uint shadingModel = uint(materials[vMaterialIndex].params.x + 0.5);
  if (shadingModel == kShadingWax) {
    outPos = vec4(vWorld, 0.0);
    return;
  }
  outPos = vec4(vWorld, max(distance(pc.eye.xyz, vWorld), 1e-4));

  // A golden-ratio step per frame on top of the 4x4 pattern: the rotations a
  // pixel goes through stay evenly spread however many frames are averaged.
  float base = fract(bayer4(gl_FragCoord.xy) + float(frameIndex % 4096u) * 0.61803399);
  uint count = min(lightCount, kDenoisedLights);
  for (uint i = 0u; i < count; ++i) {
    Light light = lights[i];
    if (light.colorInt.w <= 1e-6) {
      outShadow[i] = 1.0;
      continue;
    }
    vec3 L;
    float dist;
    lightDirection(light, vWorld, L, dist);
    int kind = int(light.posKind.w + 0.5);
    float range = light.dirRange.w;
    if (kind != 0 && range > 0.0 && dist >= range) {
      outShadow[i] = 0.0;
      continue;
    }
    // Facing away: no light reaches it, and the forward pass multiplies by
    // N.L anyway, so a dark value here only keeps the filter honest.
    float shadow = 0.0;
    if (dot(N, L) > 0.0) {
      shadow = traceDenoisedShadow(vWorld, N, L, dist, max(light.spotRadius.z, 0.05),
                                   kind == 0, fract(base + float(i) * 0.37),
                                   kDenoisedRays, kMaskOccluders);
    }
    outShadow[i] = shadow;
  }
}
