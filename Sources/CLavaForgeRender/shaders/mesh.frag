#version 450
// Lit in linear light, written sRGB-encoded: the target is UNORM and the
// compositor treats its bytes as sRGB already (docs/colour-and-blending.md).

layout(push_constant) uniform Push {
  mat4 viewProj;
  vec4 eye;
} pc;

layout(location = 0) in vec3 vNormal;
layout(location = 1) in vec3 vLocal;
layout(location = 2) in vec3 vWorld;
layout(location = 3) flat in vec4 vColor;
layout(location = 4) flat in vec4 vParams;
layout(location = 5) flat in vec4 vMaterial;
layout(location = 6) in vec2 vUv;
layout(location = 0) out vec4 outColor;

vec3 toLinear(vec3 c) {
  return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(0.04045, c));
}

vec3 toSrgb(vec3 c) {
  c = clamp(c, 0.0, 1.0);
  return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055,
             step(0.0031308, c));
}

void main() {
  vec3 base = toLinear(vColor.rgb);

  float checker = vParams.x;
  if (checker > 0.0) {
    vec2 cell = floor((vLocal.xz + 0.5) * checker);
    base *= mod(cell.x + cell.y, 2.0) < 0.5 ? 1.0 : 0.82;
  }

  vec3 n = normalize(vNormal);
  vec3 view = normalize(pc.eye.xyz - vWorld);
  const vec3 light = normalize(vec3(0.45, 0.85, 0.35));
  float diffuse = max(dot(n, light), 0.0);
  float sky = 0.5 + 0.5 * n.y;
  vec3 lit = base * (0.18 + 0.12 * sky + 0.8 * diffuse);
  // A highlight from the same light, which is most of what tells glass and
  // wax from paint.
  float specular = pow(max(dot(n, normalize(light + view)), 0.0), 48.0);
  lit += vec3(0.35 * specular);
  // Emissive: that share of the colour shows whatever the light does.
  lit = mix(lit, base, vParams.w);

  // Wax, lit by the bulb under it and glowing with its simulated temperature
  // (carried in vUv.x): hot rising wax glows bright yellow-orange, while cool
  // sinking wax deepens toward rich orange-red.
  if (vMaterial.x > 1.5) {
    float heightHeat = 1.0 - clamp((vLocal.y - vMaterial.y) / max(vMaterial.z - vMaterial.y, 1e-3), 0.0, 1.0);
    float heat = clamp(mix(heightHeat, vUv.x, 0.72), 0.0, 1.0);
    vec3 hot = mix(base, toLinear(vec3(1.0, 0.88, 0.42)), 0.75 * heat * heat);
    float bulb = max(-n.y, 0.0);
    float edge = pow(1.0 - max(dot(n, view), 0.0), 2.0);
    vec3 glow = hot * (0.3 + 0.9 * heat) + hot * edge * (0.35 + 0.6 * heat);
    lit = mix(lit, glow, vParams.w) + hot * bulb * 0.35 * heightHeat;
  }

  bool selected = vParams.y > 0.5;
  vec3 orange = toLinear(vec3(1.0, 0.62, 0.18));

  // The unit cube's edges: where two of the local coordinates sit on its
  // surface. fwidth keeps the line a pixel or so wide at any distance.
  if (vParams.z > 0.5) {
    vec3 d = 0.5 - abs(vLocal);
    vec3 w = fwidth(vLocal) * 1.5;
    vec3 near = 1.0 - smoothstep(vec3(0.0), w, d);
    float edge = clamp(near.x * near.y + near.y * near.z + near.x * near.z, 0.0, 1.0);
    lit = mix(lit, selected ? orange : lit * 0.55, edge);
  }
  // Any other mesh shows it is selected by its silhouette: a rim that is
  // brightest where the surface turns away from the eye.
  if (selected) {
    float rim = pow(1.0 - max(dot(n, view), 0.0), 2.5);
    lit += orange * rim * 0.9 + toLinear(vec3(0.10, 0.06, 0.0));
  }

  // Blended, when alpha is below one, in sRGB as the rest of Lava blends.
  outColor = vec4(toSrgb(lit), vColor.a);
}
