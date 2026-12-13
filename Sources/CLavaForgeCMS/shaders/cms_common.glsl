// Shared GLSL for the brick mesher passes: lattice keys, the QEF solve, and
// GPU copies of the face-feature and feature-point helpers in qef.hpp. Include
// with
//   #include "cms_common.glsl"
// and compile with -I src/shaders/cms. Angles arrive as cosines in Params.

const float kQefRcond = 0.1;
const float kFaceFeatureSlack = 1e-4; // see faceFeature in qef.hpp
const float kFaceFeatureMinInPlane = 0.5; // ditto

float lattice(float lo, float hi, int depth, int64_t i) {
    int64_t n = 1L << depth;
    if (i == 0) return lo;
    if (i == n) return hi;
    return lo + (hi - lo) * (float(i) / float(n));
}

vec3 latticePoint(float lo, float hi, int depth, i64vec3 idx) {
    return vec3(
        lattice(lo, hi, depth, idx.x),
        lattice(lo, hi, depth, idx.y),
        lattice(lo, hi, depth, idx.z));
}

void otherAxes(uint axis, out uint b, out uint c) {
    if (axis == 0u) { b = 1u; c = 2u; }
    else if (axis == 1u) { b = 0u; c = 2u; }
    else { b = 0u; c = 1u; }
}

bool reverses(uint axis, uint side) {
    return (axis != 1u) ? (side == 0u) : (side == 1u);
}

bool faceFeature(uint axis, vec3 p1, vec3 n1, vec3 p2, vec3 n2,
                 vec3 lo, vec3 hi, float cosLo, int slope, out vec3 outp) {
    uint b, c;
    otherAxes(axis, b, c);
    vec2 u1 = vec2(n1[b], n1[c]);
    vec2 u2 = vec2(n2[b], n2[c]);
    float m1 = length(u1);
    float m2 = length(u2);
    outp = vec3(0.0);
    if (m1 < 1e-9 || m2 < 1e-9 || max(m1, m2) < kFaceFeatureMinInPlane) return false;
    u1 /= m1;
    u2 /= m2;
    float d = clamp(dot(u1, u2), -1.0, 1.0);
    if (slope != 0) {
        // Match sharpProjected in qef.hpp using the integer octahedral normals.
        ivec2 a = ivec2(round(127.0 * vec2(n1[b], n1[c]) / dot(abs(n1), vec3(1.0))));
        ivec2 e = ivec2(round(127.0 * vec2(n2[b], n2[c]) / dot(abs(n2), vec3(1.0))));
        if (int64_t(abs(a.x*e.y - a.y*e.x)) * 10000000L <=
            int64_t(abs(a.x*e.x + a.y*e.y)) * slope) return false;
    } else if (abs(d) >= cosLo) return false;
    vec2 q1 = vec2(p1[b], p1[c]);
    vec2 q2 = vec2(p2[b], p2[c]);
    vec2 rhs = vec2(dot(u1, q1), dot(u2, q2));
    float det = u1.x * u2.y - u1.y * u2.x;
    if (abs(det) < 1e-12) return false;
    vec2 x = vec2(
        (rhs.x * u2.y - u1.y * rhs.y) / det,
        (u1.x * rhs.y - rhs.x * u2.x) / det);
    float sb = kFaceFeatureSlack * (hi[b] - lo[b]);
    float sc = kFaceFeatureSlack * (hi[c] - lo[c]);
    if (x.x < lo[b] - sb || x.y < lo[c] - sc || x.x > hi[b] + sb || x.y > hi[c] + sc) return false;
    float s = max(sb, sc);
    if (length(x - q1) <= s || length(x - q2) <= s) return false;
    outp[axis] = lo[axis];
    outp[b] = clamp(x.x, lo[b], hi[b]);
    outp[c] = clamp(x.y, lo[c], hi[c]);
    return true;
}

void jacobi3(inout mat3 a, out vec3 d, out mat3 v) {
    v = mat3(1.0);
    d = vec3(a[0][0], a[1][1], a[2][2]);
    for (int sweep = 0; sweep < 32; ++sweep) {
        float off = abs(a[1][0]) + abs(a[2][0]) + abs(a[2][1]);
        if (off < 1e-20) break;
        for (int p = 0; p < 3; ++p) {
            for (int q = p + 1; q < 3; ++q) {
                float apq = a[q][p];
                if (abs(apq) < 1e-20) continue;
                float theta = 0.5 * (d[q] - d[p]) / apq;
                float t = 1.0 / (abs(theta) + sqrt(1.0 + theta * theta));
                if (theta < 0.0) t = -t;
                float c = 1.0 / sqrt(1.0 + t * t);
                float s = t * c;
                float tau = s / (1.0 + c);
                d[p] -= t * apq;
                d[q] += t * apq;
                a[q][p] = 0.0;
                a[p][q] = 0.0;
                for (int r = 0; r < 3; ++r) {
                    if (r == p || r == q) continue;
                    float arp = a[p][r];
                    float arq = a[q][r];
                    a[p][r] = a[r][p] = arp - s * (arq + tau * arp);
                    a[q][r] = a[r][q] = arq + s * (arp - tau * arq);
                }
                for (int r = 0; r < 3; ++r) {
                    float vrp = v[p][r];
                    float vrq = v[q][r];
                    v[p][r] = vrp - s * (vrq + tau * vrp);
                    v[q][r] = vrq + s * (vrp - tau * vrq);
                }
            }
        }
    }
}

void solveQefAta(mat3 ATA, vec3 ATb, out vec3 x, out vec3 S, out mat3 V) {
    vec3 eval;
    mat3 evec;
    jacobi3(ATA, eval, evec);
    int ord[3] = int[](0, 1, 2);
    if (abs(eval[ord[0]]) < abs(eval[ord[1]])) { int t = ord[0]; ord[0] = ord[1]; ord[1] = t; }
    if (abs(eval[ord[1]]) < abs(eval[ord[2]])) { int t = ord[1]; ord[1] = ord[2]; ord[2] = t; }
    if (abs(eval[ord[0]]) < abs(eval[ord[1]])) { int t = ord[0]; ord[0] = ord[1]; ord[1] = t; }
    float cutoff = kQefRcond * sqrt(max(eval[ord[0]], 0.0));
    vec3 tmp = vec3(0.0);
    V = mat3(0.0);
    for (int c = 0; c < 3; ++c) {
        int k = ord[c];
        S[c] = sqrt(max(eval[k], 0.0));
        V[c] = evec[k];
        if (S[c] > cutoff && S[c] > 1e-12) {
            tmp[c] = dot(V[c], ATb) / (S[c] * S[c]);
        }
    }
    x = V * tmp;
}

// clipLine / nearestInSpan in qef.hpp.
bool clipLine(vec3 o, vec3 v, vec3 lo, vec3 hi, float eps, out float t0, out float t1) {
    t0 = -1e30;
    t1 = 1e30;
    for (int a = 0; a < 3; ++a) {
        if (abs(v[a]) < 1e-9) {
            if (o[a] < lo[a] - eps || o[a] > hi[a] + eps) return false;
            continue;
        }
        float ta = (lo[a] - eps - o[a]) / v[a];
        float tb = (hi[a] + eps - o[a]) / v[a];
        t0 = max(t0, min(ta, tb));
        t1 = min(t1, max(ta, tb));
    }
    return t0 <= t1;
}

void nearestOnLine(vec3 pt, vec3 o, vec3 v, vec3 lo, vec3 hi, float eps,
                   inout float best, inout vec3 q) {
    float t0, t1;
    if (!clipLine(o, v, lo, hi, eps, t0, t1)) return;
    vec3 c = clamp(o + v * clamp(0.0, t0, t1), lo, hi);
    float d = length(c - pt);
    if (d < best) {
        best = d;
        q = c;
    }
}

bool nearestInSpan(vec3 pt, vec3 nullv[3], int nnull, vec3 lo, vec3 hi, float eps,
                   out vec3 q) {
    q = pt;
    float best = 1e30;
    if (nnull == 1) {
        nearestOnLine(pt, pt, nullv[0], lo, hi, eps, best, q);
    } else if (nnull == 2) {
        for (int a = 0; a < 3; ++a) {
            float w0 = nullv[0][a];
            float w1 = nullv[1][a];
            float m = w0 * w0 + w1 * w1;
            if (m < 1e-12) continue;
            for (int side = 0; side < 2; ++side) {
                float s = side == 0 ? lo[a] : hi[a];
                float k = (s - pt[a]) / m;
                nearestOnLine(pt, pt + nullv[0] * (k * w0) + nullv[1] * (k * w1),
                              nullv[1] * w0 - nullv[0] * w1, lo, hi, eps, best, q);
            }
        }
    }
    return best < 1e30;
}

vec3 pullOntoSpan(vec3 pt, vec3 centre, vec3 lo, vec3 hi) {
    vec3 d = pt - centre;
    float t = 1.0;
    for (int a = 0; a < 3; ++a) {
        if (d[a] > 1e-15) t = min(t, (hi[a] - centre[a]) / d[a]);
        else if (d[a] < -1e-15) t = min(t, (lo[a] - centre[a]) / d[a]);
    }
    return centre + clamp(t, 0.0, 1.0) * d;
}
