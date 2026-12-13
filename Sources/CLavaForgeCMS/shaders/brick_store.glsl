// The stored Hermite field (BrickField) on the GPU, shared by the brick mesher
// passes. Mirrors cornerValue / crossing / crossingAtStride / sample /
// regionHasSurface in field.cpp; any change there has to land here too.
//
// One 3x3x3 window per job at the job's scale. Only a strided lookup
// may need to descend further to reach a stored brick.

const uint kBrickCells = 8u;
const uint kBrickVol   = 512u;
const uint kOccSide    = 4u; // 2^3-cell blocks per brick side
const uint kNoSlot     = 0xffffffffu;

struct Entry {
    uint  slot;  // brick-pool slot, kNoSlot if homogeneous
    float value; // the homogeneous leaf's value
    uint child;  // first of eight descendants, or kNoSlot for a leaf
    uint level;  // cut level on the touching face or edge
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
    ivec4 grid;    // cellDepth, generated, fixed-point feature slope, unused
    uvec4 counts;  // jobCount, cellCapacity, triCapacity, mixed cut
};

layout(std430, binding = 1) readonly buffer Neighbours { Entry neighbours[]; };
layout(std430, binding = 2) readonly buffer Bricks { Brick bricks[]; };

layout(std430, binding = 3) readonly buffer Jobs { i64vec4 jobs[]; };
layout(std430, binding = 7) readonly buffer Children { Entry children[]; };

uint curJob;
i64vec4 job; // base fine cell, stride
bool generated() { return grid.y != 0; }
int64_t cellsPerSide() { return 1L << grid.x; }

Entry neighbour(i64vec3 cell) {
    ivec3 d = ivec3(lessThan(cell, job.xyz)) * -1
            + ivec3(greaterThanEqual(cell, job.xyz + 8L * job.w));
    return neighbours[curJob * 27u + uint(13 + d.x + 3 * d.y + 9 * d.z)];
}

Entry lookup(i64vec3 cell, int64_t stopSpan, out int64_t span) {
    Entry e = neighbour(cell);
    span = 8L * job.w;
    while (e.child != kNoSlot && span > stopSpan) {
        span >>= 1;
        uvec3 b = uvec3(notEqual(cell & span, i64vec3(0)));
        e = children[e.child + b.x + 2u * b.y + 4u * b.z];
    }
    return e;
}

int sext8(uint word, uint byteIdx) {
    return int(word << (24u - 8u * byteIdx)) >> 24;
}

uint cornerAt(ivec3 l) {
    return uint((l.z * int(kBrickCells) + l.y) * int(kBrickCells) + l.x);
}

vec3 cornerPoint(i64vec3 g) {
    return latticePoint(domain.x, domain.y, grid.x, g);
}

float cornerValue(i64vec3 g, int64_t stride) {
    i64vec3 c = clamp(g, i64vec3(0), i64vec3(cellsPerSide() - stride));
    int64_t span;
    Entry pg = lookup(c, 8 * stride, span);
    if (pg.slot == kNoSlot) return pg.value;
    uint idx = cornerAt(ivec3((c / stride) & 7L));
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

bool crossing(uint axis, i64vec3 g, int64_t stride, out vec3 p, out vec3 n, out int64_t advance) {
    advance = 1;
    p = vec3(0.0);
    n = vec3(0.0);
    int64_t span;
    Entry pg = lookup(g, 8 * stride, span);
    if (pg.slot == kNoSlot) {
        advance = span - (g[axis] & (span - 1));
        return false;
    }
    i64vec3 g1 = g;
    g1[axis] += stride;
    if ((cornerValue(g, stride) < 0.0) == (cornerValue(g1, stride) < 0.0)) return false;
    uint e = bricks[pg.slot].edge[axis * kBrickVol + cornerAt(ivec3((g / stride) & 7L))];
    p = mix(cornerPoint(g), cornerPoint(g1), float(e & 0xffffu) / 65535.0);
    n = unpackNormal(e);
    return true;
}

// First fine sub-crossing of a coarse edge, if the span changes sign. `sub`
// is the sub-edge it came from, so keys match between levels.
bool crossingAtStride(uint axis, i64vec3 g, int64_t stride, out vec3 p, out vec3 n, out int64_t sub) {
    sub = 0;
    if (any(lessThan(g, i64vec3(0))) || any(greaterThanEqual(g, i64vec3(cellsPerSide())))) return false;
    int64_t advance;
    if (generated() || stride <= 1) return crossing(axis, g, stride, p, n, advance);
    p = vec3(0.0);
    n = vec3(0.0);
    i64vec3 far = g;
    far[axis] += stride;
    // The GPU only needs the first crossing. Skip entire homogeneous
    // spans, which have no outgoing edges of their own.
    if ((cornerValue(g, 1) < 0.0) == (cornerValue(far, 1) < 0.0)) return false;
    for (int64_t k = 0; k < stride; k += advance) {
        i64vec3 fine = g;
        fine[axis] += k;
        if (crossing(axis, fine, 1, p, n, advance)) {
            sub = k;
            return true;
        }
    }
    return false;
}

// Trilinear over stored corners; only ever asked inside the domain.
float sampleField(vec3 p, int64_t stride) {
    if (!generated()) stride = 1;
    int64_t total = cellsPerSide() / stride;
    float span = domain.y - domain.x;
    vec3 u = (p - vec3(domain.x)) / span * float(total);
    vec3 f = floor(u);
    i64vec3 c = clamp(i64vec3(f), i64vec3(0), i64vec3(total - 1));
    vec3 w = clamp(u - vec3(c), vec3(0.0), vec3(1.0));
    float v[8];
    for (int k = 0; k < 8; ++k)
        v[k] = cornerValue((c + ivec3(k & 1, (k >> 1) & 1, (k >> 2) & 1)) * stride, stride);
    float x00 = mix(v[0], v[1], w.x);
    float x10 = mix(v[2], v[3], w.x);
    float x01 = mix(v[4], v[5], w.x);
    float x11 = mix(v[6], v[7], w.x);
    return mix(mix(x00, x10, w.y), mix(x01, x11, w.y), w.z);
}

// The cell is aligned to its stride. At and above brick size, one
// subtree answers the query. Below it, read the brick's occupancy mask.
bool regionHasSurface(i64vec3 g, int64_t stride) {
    int64_t span;
    Entry pg = lookup(g, stride, span);
    if (pg.slot == kNoSlot) return false;
    if (pg.child != kNoSlot) return true;
    uvec2 occ = bricks[pg.slot].occupied;
    if (stride >= 8) return occ != uvec2(0u);
    ivec3 lo = ivec3(g & 7L) >> 1;
    ivec3 hi = lo + (int(stride) >> 1);
    for (int z = lo.z; z < hi.z; ++z)
    for (int y = lo.y; y < hi.y; ++y)
    for (int x = lo.x; x < hi.x; ++x) {
        uint bit = uint((z * int(kOccSide) + y) * int(kOccSide) + x);
        uint word = bit < 32u ? occ.x : occ.y;
        if (((word >> (bit & 31u)) & 1u) != 0u) return true;
    }
    return false;
}
