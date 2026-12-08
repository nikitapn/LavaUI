#version 450
// A unit cube centred on the origin, generated from the vertex index: the
// prototype has one mesh, and a vertex buffer for 36 constants is a buffer
// to allocate, upload and free for nothing.

layout(push_constant) uniform Push {
  mat4 mvp;
  // Rows of the model matrix's upper 3x3, for the normal. A uniform scale is
  // all the scene uses, so the model matrix stands in for its inverse
  // transpose once normalised. `.w` of the first row is the checker count
  // (0 = none) — the ground plane is the only user.
  vec4 normalRows[3];
  // `.a` above 1.5 marks the selected node.
  vec4 color;
} pc;

layout(location = 0) out vec3 vNormal;
layout(location = 1) out vec3 vLocal;

const vec3 kCorners[8] = vec3[](
  vec3(-0.5, -0.5, -0.5), vec3( 0.5, -0.5, -0.5),
  vec3( 0.5,  0.5, -0.5), vec3(-0.5,  0.5, -0.5),
  vec3(-0.5, -0.5,  0.5), vec3( 0.5, -0.5,  0.5),
  vec3( 0.5,  0.5,  0.5), vec3(-0.5,  0.5,  0.5)
);

// Two triangles per face, counter-clockwise seen from outside.
const int kIndices[36] = int[](
  4, 5, 6, 4, 6, 7,   // +z
  1, 0, 3, 1, 3, 2,   // -z
  5, 1, 2, 5, 2, 6,   // +x
  0, 4, 7, 0, 7, 3,   // -x
  7, 6, 2, 7, 2, 3,   // +y
  0, 1, 5, 0, 5, 4    // -y
);

const vec3 kNormals[6] = vec3[](
  vec3(0, 0, 1), vec3(0, 0, -1), vec3(1, 0, 0),
  vec3(-1, 0, 0), vec3(0, 1, 0), vec3(0, -1, 0)
);

void main() {
  vec3 p = kCorners[kIndices[gl_VertexIndex]];
  vec3 n = kNormals[gl_VertexIndex / 6];
  vNormal = vec3(dot(pc.normalRows[0].xyz, n), dot(pc.normalRows[1].xyz, n),
                 dot(pc.normalRows[2].xyz, n));
  vLocal = p;
  gl_Position = pc.mvp * vec4(p, 1.0);
}
