#version 450
// Glass with a liquid behind it: the scene as the opaque pass drew it, seen
// along the view ray bent at the surface, tinted by the liquid, plus what
// the surface reflects — more of it the more grazing the angle.
//
// Screen-space: what refraction would show from outside the screen, or from
// behind something in front, it cannot know, and the lookup is clamped to
// the picture. For a bottle in the middle of a view that is not seen.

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

vec3 toSrgb(vec3 c) {
  c = clamp(c, 0.0, 1.0);
  return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055,
             step(0.0031308, c));
}

// The room the glass reflects: dark below, a dim ceiling, and one soft
// window-sized light where the scene's light comes from.
vec3 environment(vec3 r) {
  vec3 room = mix(vec3(0.03, 0.03, 0.035), vec3(0.20, 0.21, 0.24), 0.5 + 0.5 * r.y);
  const vec3 light = normalize(vec3(0.45, 0.85, 0.35));
  return room + vec3(1.4) * pow(max(dot(r, light), 0.0), 64.0);
}

void main() {
  vec3 n = normalize(vNormal);
  vec3 toEye = normalize(pc.eye.xyz - vWorld);
  vec3 incoming = -toEye;
  float cosine = max(dot(n, toEye), 0.0);

  // Where the bent ray has got to after passing through `thickness`, put
  // back on the screen. Past the critical angle there is no refracted ray:
  // the view reflects instead, and the straight line stands in.
  float ior = max(vMaterial.y, 1.0);
  vec3 bent = refract(incoming, n, 1.0 / ior);
  if (dot(bent, bent) < 1e-6) bent = incoming;
  vec4 clip = pc.viewProj * vec4(vWorld + bent * vMaterial.z, 1.0);
  vec2 uv = clamp(clip.xy / clip.w * 0.5 + 0.5, vec2(0.001), vec2(0.999));
  vec3 behind = toLinear(texture(scene, uv).rgb);

  // The liquid takes its colour out of what passes through it, and adds
  // its own glow: light from the lamp scattered inside it (the material's
  // emissive share), more where the view crosses more of it, at the middle.
  vec3 tint = toLinear(vColor.rgb);
  // Not all of it: a thin liquid leaves what is behind it recognisably its
  // own colour — orange wax stays orange in purple liquid, only deeper.
  vec3 transmitted = behind * mix(vec3(1.0), tint, 0.6)
                   + tint * (0.02 + 0.45 * vParams.w * (0.4 + 0.6 * cosine));

  // Schlick's Fresnel, for glass's 4% straight on.
  float fresnel = 0.04 + 0.96 * pow(1.0 - cosine, 5.0);
  vec3 reflected = environment(reflect(incoming, n));
  vec3 color = mix(transmitted, reflected, fresnel);

  const vec3 light = normalize(vec3(0.45, 0.85, 0.35));
  color += vec3(0.6) * pow(max(dot(n, normalize(light + toEye)), 0.0), 120.0);

  if (vParams.y > 0.5) {
    float rim = pow(1.0 - cosine, 2.5);
    color += toLinear(vec3(1.0, 0.62, 0.18)) * rim * 0.9;
  }
  outColor = vec4(toSrgb(color), 1.0);
}
