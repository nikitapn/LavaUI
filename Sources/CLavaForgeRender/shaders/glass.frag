#version 450
// Glass bottle with clear dark-tinted liquid, operating in linear HDR:
// - Refracts the HDR opaque scene (wax blobs)
// - Adds soft internal back-wall reflection of the glowing blobs
// - Pipes warm bulb light up the grazing glass walls (internal reflection rim)
// - Adds sparse liquid micro-sparkles and crisp GGX highlights from all lights

const float PI = 3.14159265359;

struct Light {
  vec4 posKind;
  vec4 dirRange;
  vec4 colorInt;
  vec4 spotRadius;
};

layout(std430, set = 0, binding = 1) readonly buffer Lights {
  uint lightCount;
  uint _pad0;
  uint _pad1;
  uint _pad2;
  Light lights[];
};

layout(push_constant) uniform Push {
  mat4 viewProj;
  vec4 eye;
} pc;

layout(set = 1, binding = 0) uniform sampler2D scene;

layout(location = 0) in vec3 vNormal;
layout(location = 1) in vec3 vLocal;
layout(location = 2) in vec3 vWorld;
layout(location = 3) flat in vec4 vColor;
layout(location = 4) flat in vec4 vParams;
layout(location = 5) flat in vec4 vMaterial;
layout(location = 0) out vec4 outColor;

vec3 toLinear(vec3 c) {
  return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(0.04045, c));
}

float hash31(vec3 p) {
  p = fract(p * vec3(0.1031, 0.1030, 0.0973));
  p += dot(p, p.yxz + 33.33);
  return fract((p.x + p.y) * p.z);
}

// Sparse round micro-specks suspended in the liquid (jittered point inside
// each cell, never touching cell walls so there are no square voxel edges).
float liquidSpeck(vec3 p) {
  vec3 cell = floor(p);
  vec3 f = fract(p);
  vec3 rnd = vec3(hash31(cell), hash31(cell + 17.3), hash31(cell + 31.7));
  vec3 center = 0.25 + 0.5 * rnd;
  float keep = step(0.978, hash31(cell + 53.1));
  float d = length(f - center);
  return keep * smoothstep(0.12, 0.02, d);
}

float D_GGX(float NdotH, float alpha) {
  float a2 = alpha * alpha;
  float d = (NdotH * NdotH) * (a2 - 1.0) + 1.0;
  return a2 / max(PI * d * d, 1e-6);
}

vec3 environment(vec3 r) {
  vec3 room = mix(vec3(0.012, 0.012, 0.016), vec3(0.10, 0.11, 0.14), 0.5 + 0.5 * r.y);
  // Subtle vertical studio specular reflection along the curved glass bottle.
  float strip = pow(max(r.y, 0.0), 28.0);
  return room + vec3(0.45, 0.48, 0.54) * strip;
}

void main() {
  vec3 n = normalize(vNormal);
  vec3 toEye = normalize(pc.eye.xyz - vWorld);
  vec3 incoming = -toEye;
  float cosine = max(dot(n, toEye), 0.0);

  // Screen-space refraction of the linear HDR opaque scene (wax blobs inside).
  float ior = max(vMaterial.y, 1.0);
  vec3 bent = refract(incoming, n, 1.0 / ior);
  if (dot(bent, bent) < 1e-6) bent = incoming;
  vec4 clip = pc.viewProj * vec4(vWorld + bent * vMaterial.z, 1.0);
  vec2 uv = clamp(clip.xy / clip.w * 0.5 + 0.5, vec2(0.001), vec2(0.999));
  vec3 behind = texture(scene, uv).rgb;

  // Soft internal reflection of the glowing wax off the back curved glass wall:
  // sample along a reflected offset inside the bottle for that subtle ghost halo.
  vec3 innerReflDir = normalize(reflect(incoming, -n));
  vec4 ghostClip = pc.viewProj * vec4(vWorld + innerReflDir * (vMaterial.z * 0.85), 1.0);
  vec2 ghostUv = clamp(ghostClip.xy / ghostClip.w * 0.5 + 0.5, vec2(0.001), vec2(0.999));
  vec3 ghost = texture(scene, ghostUv).rgb;

  // Keep the liquid rich, clear, and dark so the glowing wax pops with contrast.
  vec3 tint = toLinear(vColor.rgb);
  vec3 deepLiquid = mix(vec3(1.0), tint, 0.35);
  vec3 transmitted = behind * deepLiquid
                   + ghost * tint * 0.14
                   + tint * (0.006 + 0.055 * vParams.w * (0.3 + 0.7 * cosine));

  // Schlick Fresnel (glass F0 ~= 0.04). Scale room reflection by pc.eye.w
  // (1.0 in Studio mode, ~0.04 in dark Scene mode).
  float fresnel = 0.04 + 0.96 * pow(1.0 - cosine, 5.0);
  vec3 reflected = environment(reflect(incoming, n)) * max(pc.eye.w, 0.0);
  vec3 color = mix(transmitted, reflected, fresnel);

  // Crisp glowing rim where bulb light pipes up the glass wall by total
  // internal reflection (the bright orange-gold left/right glass edges).
  float wallRim = pow(1.0 - cosine, 3.6);
  // Sparse round micro-specks suspended in the liquid.
  float speck = liquidSpeck(vLocal * 42.0);

  uint count = min(lightCount, 64u);
  for (uint i = 0u; i < count; ++i) {
    Light light = lights[i];
    int kind = int(light.posKind.w + 0.5);
    vec3 L;
    float attenuation = 1.0;
    float dist = 1e6;
    if (kind == 0) {
      L = normalize(-light.dirRange.xyz);
    } else {
      vec3 toLight = light.posKind.xyz - vWorld;
      float d2 = dot(toLight, toLight);
      dist = sqrt(max(d2, 1e-6));
      L = toLight / dist;
      float radius = max(light.spotRadius.z, 0.05);
      attenuation = 1.0 / (d2 + radius * radius);
      float range = light.dirRange.w;
      if (range > 0.0) {
        float ratio = clamp(dist / range, 0.0, 1.0);
        float window = 1.0 - ratio * ratio * ratio * ratio;
        attenuation *= max(window * window, 0.0);
      }
    }
    vec3 radiance = light.colorInt.rgb * light.colorInt.w * attenuation;
    if (dot(radiance, radiance) < 1e-8) continue;

    // Crisp GGX specular reflection on the glass surface.
    vec3 H = normalize(toEye + L);
    float NdotH = max(dot(n, H), 0.0);
    float NdotL = max(dot(n, L), 0.0);
    if (NdotL > 0.0) {
      float alpha = clamp(0.045 * 0.045 + light.spotRadius.z / max(2.0 * dist, 0.1),
                          0.0016, 0.4);
      float spec = D_GGX(NdotH, alpha) * (0.04 + 0.96 * pow(1.0 - max(dot(H, toEye), 0.0), 5.0));
      color += radiance * spec * 0.22 * NdotL;
    }

    if (kind == 1) {
      // Warm glass-wall light piping + bottom meniscus glow + subtle liquid scatter.
      vec3 warmWall = mix(radiance, radiance * vec3(1.15, 0.48, 0.16), 0.55);
      color += warmWall * wallRim * 0.42;
      color += tint * radiance * (0.045 + 0.055 * cosine);
      color += radiance * speck * 0.16;
    }
  }

  if (vParams.y > 0.5) {
    float rim = pow(1.0 - cosine, 2.5);
    color += toLinear(vec3(1.0, 0.62, 0.18)) * rim * 1.2;
  }

  outColor = vec4(max(color, vec3(0.0)), 1.0);
}
