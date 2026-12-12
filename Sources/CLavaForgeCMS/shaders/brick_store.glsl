// The stored Hermite field (BrickField) on the GPU, shared by the brick mesher
// passes. Mirrors cornerValue / crossing / crossingAtStride / sample /
// regionHasSurface in field.cpp; any change there has to land here too.
//
// The octree is not uploaded. A dense page table over the finest brick grid
// stands in for findLeaf: each entry is a brick-pool slot, or ~0u with the
// homogeneous leaf's value. The pool is the C++ Brick array copied byte for
// byte, so its layout is pinned by static_asserts in gpu_brick_mesh.cpp.
//
// Expects, before inclusion: binding 0 = Params, 1 = Pages, 2 = Bricks.

const uint kBrickCells = 8u;
const uint kBrickVol   = 512u;
const uint kOccSide    = 4u; // 2^3-cell blocks per brick side
const uint kNoSlot     = 0xffffffffu;

struct Page {
    uint  slot;  // brick-pool slot, kNoSlot if homogeneous
    float value; // the homogeneous leaf's value
};

struct Brick {
    float scale;
    uint  flags;      // low byte only; the rest is C++ padding
    uvec2 occupied;   // kOccSide^3 block mask, lo then hi
    uint  corner[128];  // i8[512], little-endian
    uint  edge[1536];   // HermiteEdge: u16 t | i8 nx << 16 | i8 ny << 24
};

layout(std140, binding = 0) uniform Params {
    vec4  domain;  // lo, hi, cosFeatureLo, cosCrease
    ivec4 grid;    // cellDepth, cellsPerSide, bricksPerSide, 0
    uvec4 counts;  // jobCount, cellCapacity, triCapacity, mixed cut
};

layout(std430, binding = 1) readonly buffer Pages  { Page  pages[];  };
layout(std430, binding = 2) readonly buffer Bricks { Brick bricks[]; };

int sext8(uint word, uint byteIdx) {
    return int(word << (24u - 8u * byteIdx)) >> 24;
}

uint pageIndex(ivec3 page) {
    int bps = grid.z;
    return uint((page.z * bps + page.y) * bps + page.x);
}

uint cornerAt(ivec3 l) {
    return uint((l.z * int(kBrickCells) + l.y) * int(kBrickCells) + l.x);
}

vec3 cornerPoint(ivec3 g) {
    return latticePoint(domain.x, domain.y, grid.x, g);
}

float cornerValue(ivec3 g) {
    ivec3 c = clamp(g, ivec3(0), ivec3(grid.y - 1));
    Page pg = pages[pageIndex(c >> 3)];
    if (pg.slot == kNoSlot) return pg.value;
    uint idx = cornerAt(c & 7);
    int q = sext8(bricks[pg.slot].corner[idx >> 2], idx & 3u);
    return float(q) / 127.0 * bricks[pg.slot].scale;
}

vec3 unpackNormal(uint e) {
    vec3 v = vec3(float(sext8(e, 2u)) / 127.0, float(sext8(e, 3u)) / 127.0, 0.0);
    v.z = 1.0 - abs(v.x) - abs(v.y);
    if (v.z < 0.0) {
        float ax = (1.0 - abs(v.y)) * (v.x >= 0.0 ? 1.0 : -1.0);
        float ay = (1.0 - abs(v.x)) * (v.y >= 0.0 ? 1.0 : -1.0);
        v.x = ax;
        v.y = ay;
    }
    float m = length(v);
    return m > 1e-20 ? v / m : vec3(0.0, 1.0, 0.0);
}

bool crossing(uint axis, ivec3 g, out vec3 p, out vec3 n) {
    p = vec3(0.0);
    n = vec3(0.0);
    if (any(lessThan(g, ivec3(0))) || any(greaterThanEqual(g, ivec3(grid.y)))) return false;
    ivec3 g1 = g;
    g1[axis] += 1;
    if ((cornerValue(g) < 0.0) == (cornerValue(g1) < 0.0)) return false;
    Page pg = pages[pageIndex(g >> 3)];
    if (pg.slot == kNoSlot) return false;
    uint e = bricks[pg.slot].edge[axis * kBrickVol + cornerAt(g & 7)];
    p = mix(cornerPoint(g), cornerPoint(g1), float(e & 0xffffu) / 65535.0);
    n = unpackNormal(e);
    return true;
}

// First fine sub-crossing of a coarse edge, if the span changes sign. `sub`
// is the sub-edge it came from, so keys match between levels.
bool crossingAtStride(uint axis, ivec3 g, int stride, out vec3 p, out vec3 n, out int sub) {
    sub = 0;
    if (stride <= 1) return crossing(axis, g, p, n);
    p = vec3(0.0);
    n = vec3(0.0);
    ivec3 far = g;
    far[axis] += stride;
    bool straddles = (cornerValue(g) < 0.0) != (cornerValue(far) < 0.0);
    bool found = false;
    for (int k = 0; k < stride; ++k) {
        ivec3 fine = g;
        fine[axis] += k;
        vec3 sp, sn;
        if (!crossing(axis, fine, sp, sn)) continue;
        if (!found) {
            p = sp;
            n = sn;
            sub = k;
            found = true;
        }
    }
    return straddles && found;
}

// Trilinear over stored corners; only ever asked inside the domain.
float sampleField(vec3 p) {
    int total = grid.y;
    float span = domain.y - domain.x;
    vec3 u = (p - vec3(domain.x)) / span * float(total);
    vec3 f = floor(u);
    ivec3 c = clamp(ivec3(f), ivec3(0), ivec3(total - 1));
    vec3 w = clamp(u - vec3(c), vec3(0.0), vec3(1.0));
    float v[8];
    for (int k = 0; k < 8; ++k)
        v[k] = cornerValue(c + ivec3(k & 1, (k >> 1) & 1, (k >> 2) & 1));
    float x00 = mix(v[0], v[1], w.x);
    float x10 = mix(v[2], v[3], w.x);
    float x01 = mix(v[4], v[5], w.x);
    float x11 = mix(v[6], v[7], w.x);
    return mix(mix(x00, x10, w.y), mix(x01, x11, w.y), w.z);
}

// Does any occupancy block overlapping [g, g + stride) change sign? Exact for
// spans aligned to a stride >= 2, like BrickField::regionHasSurface.
bool regionHasSurface(ivec3 g, int stride) {
    ivec3 end = g + ivec3(stride);
    ivec3 plo = g >> 3;
    ivec3 phi = (end - 1) >> 3;
    for (int pz = plo.z; pz <= phi.z; ++pz)
    for (int py = plo.y; py <= phi.y; ++py)
    for (int px = plo.x; px <= phi.x; ++px) {
        ivec3 page = ivec3(px, py, pz);
        Page pg = pages[pageIndex(page)];
        if (pg.slot == kNoSlot) continue;
        uvec2 occ = bricks[pg.slot].occupied;
        if (occ == uvec2(0u)) continue;
        ivec3 base = page * int(kBrickCells);
        ivec3 lo = (max(g, base) - base) >> 1;
        ivec3 hi = (min(end, base + ivec3(kBrickCells)) - base - 1) >> 1;
        for (int z = lo.z; z <= hi.z; ++z)
        for (int y = lo.y; y <= hi.y; ++y)
        for (int x = lo.x; x <= hi.x; ++x) {
            uint bit = uint((z * int(kOccSide) + y) * int(kOccSide) + x);
            uint word = bit < 32u ? occ.x : occ.y;
            if (((word >> (bit & 31u)) & 1u) != 0u) return true;
        }
    }
    return false;
}
