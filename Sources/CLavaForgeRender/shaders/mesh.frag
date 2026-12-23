#version 450
#extension GL_GOOGLE_include_directive : require
// Forward PBR (Cook-Torrance GGX) and Unlit surface shader writing linear HDR.
// Tonemapping (AgX), bloom, and sRGB encoding run in the final composite pass.

#include "lighting.glsl"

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

    float ambientScale = max(pc.eye.w, 0.0);
    lit = evalAmbientIBL(albedo, N, V, NdotV, metallic, roughness, F0,
                         ambientScale, 1.0, 0.65);

    uint count = min(lightCount, 64u);
    for (uint i = 0u; i < count; ++i) {
      Light light = lights[i];
      int kind;
      vec3 L;
      float dist;
      vec3 radiance;
      if (!evalLightVectors(light, vWorld, kind, L, dist, radiance)) continue;

      float shadow = 1.0;
      int shadowSlot = int(floor(light.spotRadius.w + 0.5));
      if (kind == 1 && shadowSlot >= 0 && shadowSlot < 4) {
        shadow = samplePointShadow(vWorld, N, light.posKind.xyz,
                                   shadowRanges[shadowSlot], light.spotRadius.z,
                                   float(shadowSlot));
      }

      float NdotL = max(dot(N, L), 0.0);
      lit += evalDirectPBR(albedo, N, V, L, dist, light.spotRadius.z,
                           NdotV, NdotL, metallic, roughness, alpha, F0,
                           radiance, shadow, 1.0);
    }

    // Emissive contribution (HDR-capable so bright emissives bloom).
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
