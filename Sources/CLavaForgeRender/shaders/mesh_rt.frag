#version 460
#extension GL_EXT_ray_query : require
#extension GL_GOOGLE_include_directive : require
// Hardware ray-traced Forward PBR (Cook-Torrance GGX) and Unlit surface shader
// writing linear HDR. Uses VK_KHR_ray_query for soft area-light shadows and
// 8-ray RTAO.

#define RAY_TRACED
#include "lighting.glsl"

// The first kDenoisedLights lights' shadows, traced by shadow_rt.frag and
// accumulated over frames, for the surface `shadowPos` says was there.
layout(set = 0, binding = 4) uniform sampler2D denoisedShadow;
// xyz: world position the shadow pass saw at this pixel; w: its distance
// from the eye, 0 where it saw nothing it denoises.
layout(set = 0, binding = 5) uniform sampler2D shadowPos;

layout(push_constant) uniform Push {
  mat4 viewProj;
  vec4 eye;
  // x: LF_DEBUG_* flags (1 normals, 2 wireframe); y: 1 while drawing edges.
  vec4 debug;
} pc;

layout(location = 0) in vec3 vNormal;
layout(location = 1) in vec3 vLocal;
layout(location = 2) in vec3 vWorld;
layout(location = 3) in vec2 vUv;
layout(location = 4) flat in uint vMaterialIndex;
layout(location = 5) flat in uint vFlags;
layout(location = 6) flat in float vScale;
layout(location = 7) flat in vec4 vWaxParams;
layout(location = 0) out vec4 outColor;

void main() {
  gSkyAt = vWorld;
  if (handleDebugViews(vNormal, pc.debug, outColor)) return;

  Material mat = materials[vMaterialIndex];
  vec3 albedo = toLinear(mat.color.rgb);
  float outAlpha = mat.color.a;
  if (mat.textures.x >= 0) {
    vec4 tex = texture(textures[nonuniformEXT(mat.textures.x)], vUv);
    albedo *= tex.rgb;
    outAlpha *= tex.a;
  }

  float checker = mat.params.w;
  if (checker > 0.0) {
    vec2 cell = floor((vLocal.xz + 0.5) * checker);
    albedo *= mod(cell.x + cell.y, 2.0) < 0.5 ? 1.0 : 0.80;
  }

  vec3 N = normalize(vNormal);
  N = applyNormalMap(N, vWorld, vUv, mat.textures.y, mat.pbr.w);
  vec3 V = normalize(pc.eye.xyz - vWorld);
  float NdotV = max(dot(N, V), 1e-4);

  uint shadingModel = uint(mat.params.x + 0.5);
  vec3 lit;
  if (shadingModel == kShadingUnlit) {
    lit = albedo;
  } else {
    float metallic = clamp(mat.pbr.x, 0.0, 1.0);
    float roughness = clamp(mat.pbr.y, 0.04, 1.0);
    if (mat.textures.z >= 0) {
      vec4 mr = texture(textures[nonuniformEXT(mat.textures.z)], vUv);
      metallic = clamp(metallic * mr.b, 0.0, 1.0);
      roughness = clamp(roughness * mr.g, 0.04, 1.0);
    }
    float alpha = roughness * roughness;
    vec3 F0 = mix(vec3(0.04), albedo, metallic);

    float pixelSeed = ign(gl_FragCoord.xy);
    float shadowSeed = bayer4(gl_FragCoord.xy);

    // The denoised shadows are this fragment's only if the shadow pass saw
    // this surface here: not see-through geometry drawn over it, and not the
    // other side of a silhouette that an MSAA edge sample landed on.
    vec4 seen = texelFetch(shadowPos, ivec2(gl_FragCoord.xy), 0);
    bool useDenoised = seen.w > 0.0 &&
                       distance(seen.xyz, vWorld) < 0.01 * seen.w + 0.002;
    vec4 denoised = useDenoised ? texelFetch(denoisedShadow, ivec2(gl_FragCoord.xy), 0)
                                : vec4(1.0);
    float ao = traceAO(vWorld, N, pixelSeed);

    float ambientScale = max(pc.eye.w, 0.0);
    lit = evalAmbientIBL(albedo, N, V, NdotV, metallic, roughness, F0,
                         ambientScale, ao, 0.65);

    uint count = min(lightCount, 64u);
    for (uint i = 0u; i < count; ++i) {
      Light light = lights[i];
      int kind;
      vec3 L;
      float dist;
      vec3 radiance;
      if (!evalLightVectors(light, vWorld, kind, L, dist, radiance)) continue;

      // Through any bottle between here and the light: a lava lamp's bulb
      // lights the room in its liquid's colour.
      radiance *= lightFilter(vWorld + N * 0.0025, L,
                              kind == 0 ? 80.0 : max(dist - 0.01, 0.005));

      float NdotL = max(dot(N, L), 0.0);
      float shadow = 1.0;
      if (useDenoised && i < kDenoisedLights) {
        shadow = denoised[i];
      } else if (NdotL > 0.0) {
        shadow = traceSoftShadow(vWorld, N, L, dist, max(light.spotRadius.z, 0.05),
                                 kind == 0, fract(shadowSeed + float(i) * 0.37), 28,
                                 kMaskOccluders);
      }

      lit += evalDirectPBR(albedo, N, V, L, dist, light.spotRadius.z,
                           NdotV, NdotL, metallic, roughness, alpha, F0,
                           radiance, shadow, 1.0);
    }

    if (mat.textures.w >= 0) {
      vec3 emTex = texture(textures[nonuniformEXT(mat.textures.w)], vUv).rgb;
      lit += emTex * mat.pbr.z;
    } else {
      lit = mix(lit, albedo * 1.4, mat.pbr.z);
    }
  }

  bool selected = (vFlags & kInstanceSelected) != 0u;
  vec3 orange = toLinear(vec3(1.0, 0.62, 0.18));

  if ((vFlags & kInstanceCubeEdges) != 0u) {
    vec3 d = 0.5 - abs(vLocal);
    vec3 w = fwidth(vLocal) * 1.5;
    vec3 near = 1.0 - smoothstep(vec3(0.0), w, d);
    float edge = clamp(near.x * near.y + near.y * near.z + near.x * near.z, 0.0, 1.0);
    lit = mix(lit, selected ? orange : lit * 0.55, edge);
  }
  if (selected) {
    float rim = pow(1.0 - NdotV, 2.5);
    lit += orange * rim * 1.2 + toLinear(vec3(0.10, 0.06, 0.0));
  }

  outColor = vec4(hdrEncode(lit), outAlpha);
}
