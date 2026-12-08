#version 450
// Lit in linear light, written sRGB-encoded: the target is UNORM and the
// compositor treats its bytes as sRGB already (docs/colour-and-blending.md).

layout(push_constant) uniform Push {
  mat4 mvp;
  vec4 normalRows[3];
  vec4 color;
} pc;

layout(location = 0) in vec3 vNormal;
layout(location = 1) in vec3 vLocal;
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
  vec3 base = toLinear(pc.color.rgb);

  float checker = pc.normalRows[0].w;
  if (checker > 0.0) {
    vec2 cell = floor((vLocal.xz + 0.5) * checker);
    base *= mod(cell.x + cell.y, 2.0) < 0.5 ? 1.0 : 0.82;
  }

  vec3 n = normalize(vNormal);
  const vec3 light = normalize(vec3(0.45, 0.85, 0.35));
  float diffuse = max(dot(n, light), 0.0);
  float sky = 0.5 + 0.5 * n.y;
  vec3 lit = base * (0.18 + 0.12 * sky + 0.8 * diffuse);

  // Edges: where two of the local coordinates sit on the cube's surface.
  // fwidth keeps the line a pixel or so wide at any distance or scale.
  vec3 d = 0.5 - abs(vLocal);
  vec3 w = fwidth(vLocal) * 1.5;
  vec3 near = 1.0 - smoothstep(vec3(0.0), w, d);
  float edge = clamp(near.x * near.y + near.y * near.z + near.x * near.z, 0.0, 1.0);

  bool selected = pc.color.a > 1.5;
  if (checker <= 0.0) {
    vec3 edgeColor = selected ? toLinear(vec3(1.0, 0.62, 0.18)) : lit * 0.55;
    lit = mix(lit, edgeColor, edge);
  }
  if (selected) lit += toLinear(vec3(0.10, 0.06, 0.0));

  outColor = vec4(toSrgb(lit), 1.0);
}
