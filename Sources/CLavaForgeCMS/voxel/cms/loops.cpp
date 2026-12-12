#include "voxel/cms/loops.hpp"

#include <cmath>

#include "tracy/Tracy.hpp"

namespace cms {

std::vector<std::vector<FaceSample>> linkLoops(const std::vector<FaceSample>& samples) {
  std::vector<std::vector<FaceSample>> out;
  HashMap<u64, std::vector<int>> starts;
  starts.reserve(samples.size());
  for (int i = 0; i < static_cast<int>(samples.size()); ++i)
    starts[samples[static_cast<size_t>(i)].p1.edge].push_back(i);

  std::vector<char> unused(samples.size(), 1);

  auto take = [&](u64 key) -> int {
    auto it = starts.find(key);
    if (it == starts.end()) return -1;
    for (int cand : it->second) {
      if (unused[static_cast<size_t>(cand)]) {
        unused[static_cast<size_t>(cand)] = 0;
        return cand;
      }
    }
    return -1;
  };

  for (int seed = 0; seed < static_cast<int>(samples.size()); ++seed) {
    if (!unused[static_cast<size_t>(seed)]) continue;
    unused[static_cast<size_t>(seed)] = 0;
    std::vector<FaceSample> ring;
    ring.push_back(samples[static_cast<size_t>(seed)]);
    for (;;) {
      const int nxt = take(ring.back().p2.edge);
      if (nxt < 0) break;
      ring.push_back(samples[static_cast<size_t>(nxt)]);
    }
    out.push_back(std::move(ring));
  }
  return out;
}

Fan fanTriangles(const vec3& fp, const std::vector<FaceSample>& loop, float creaseDeg) {
  Fan out;
  const int n = static_cast<int>(loop.size());
  if (n == 0) return out;

  const float cosCrease = std::cos(float(hlslpp::radians(hlslpp::float1(creaseDeg))));
  std::vector<int> sharp;
  std::vector<int> rankOf(static_cast<size_t>(n), -1);
  for (int k = 0; k < n; ++k) {
    if (loop[static_cast<size_t>(k)].isMiddle) continue;
    if (float(hlslpp::dot(loop[static_cast<size_t>(k)].p1.n,
                          loop[static_cast<size_t>(k)].p2.n)) < cosCrease) {
      rankOf[static_cast<size_t>(k)] = static_cast<int>(sharp.size());
      sharp.push_back(k);
    }
  }

  std::vector<int> secOfGap(static_cast<size_t>(n), 0);
  if (!sharp.empty()) {
    int cur = 0;
    const int first = sharp[0];
    for (int t = 0; t < n; ++t) {
      const int k = (first + t) % n;
      if (rankOf[static_cast<size_t>(k)] >= 0)
        cur = rankOf[static_cast<size_t>(k)];
      secOfGap[static_cast<size_t>(k)] = cur;
    }
  }

  const int nsec = sharp.empty() ? 1 : static_cast<int>(sharp.size());
  std::vector<vec3> acc(static_cast<size_t>(nsec), vec3(0.0f));
  for (int k = 0; k < n; ++k)
    acc[static_cast<size_t>(secOfGap[static_cast<size_t>(k)])] +=
      loop[static_cast<size_t>(k)].p2.n;

  std::vector<vec3> secN(static_cast<size_t>(nsec));
  for (int i = 0; i < nsec; ++i) {
    const float m = hlslpp::length(acc[static_cast<size_t>(i)]);
    secN[static_cast<size_t>(i)] = m > 1e-12f
      ? acc[static_cast<size_t>(i)] / m
      : acc[static_cast<size_t>(i)];
  }

  out.triangles.reserve(static_cast<size_t>(n) * 2);
  out.normals.reserve(static_cast<size_t>(n) * 6);
  for (int k = 0; k < n; ++k) {
    const FaceSample& s = loop[static_cast<size_t>(k)];
    const vec3 after  = secN[static_cast<size_t>(secOfGap[static_cast<size_t>(k)])];
    const vec3 before = secN[static_cast<size_t>(secOfGap[static_cast<size_t>((k - 1 + n) % n)])];
    if (s.isMiddle) {
      out.triangles.push_back({fp, s.p1.p, s.p2.p});
      out.normals.push_back(after);
      out.normals.push_back(s.p1.n);
      out.normals.push_back(s.p2.n);
    } else {
      vec3 fnA = s.featN, fnB = s.featN;
      if (rankOf[static_cast<size_t>(k)] >= 0) {
        fnA = before;
        fnB = after;
      }
      out.triangles.push_back({fp, s.p1.p, s.featP});
      out.normals.push_back(before);
      out.normals.push_back(s.p1.n);
      out.normals.push_back(fnA);
      out.triangles.push_back({fp, s.featP, s.p2.p});
      out.normals.push_back(after);
      out.normals.push_back(fnB);
      out.normals.push_back(s.p2.n);
    }
  }
  return out;
}

ShadedMesh buildShadedMesh(const std::vector<Triangle>& triangles,
                           float creaseDeg, bool flat,
                           const std::vector<vec3>& shadingNormals) {
  ZoneScopedN("CMS shaded mesh");
  ShadedMesh mesh;
  if (triangles.empty()) return mesh;

  const float cosCrease = std::cos(float(hlslpp::radians(hlslpp::float1(creaseDeg))));
  const int nTri = static_cast<int>(triangles.size());

  std::vector<vec3> raw(static_cast<size_t>(nTri));
  std::vector<vec3> unit(static_cast<size_t>(nTri));
  for (int i = 0; i < nTri; ++i) {
    const Triangle& t = triangles[static_cast<size_t>(i)];
    raw[static_cast<size_t>(i)] = hlslpp::cross(t.v1 - t.v0, t.v2 - t.v0);
    const float m = hlslpp::length(raw[static_cast<size_t>(i)]);
    unit[static_cast<size_t>(i)] = m > 1e-12f ? raw[static_cast<size_t>(i)] / m
                                              : raw[static_cast<size_t>(i)];
  }

  auto emitFlat = [&]() {
    mesh.positions.reserve(static_cast<size_t>(nTri) * 3);
    mesh.normals.reserve(static_cast<size_t>(nTri) * 3);
    mesh.indices.reserve(static_cast<size_t>(nTri) * 3);
    for (int i = 0; i < nTri; ++i) {
      const Triangle& t = triangles[static_cast<size_t>(i)];
      const vec3 n = unit[static_cast<size_t>(i)];
      const u32 base = static_cast<u32>(mesh.positions.size());
      mesh.positions.push_back(t.v0); mesh.normals.push_back(n);
      mesh.positions.push_back(t.v1); mesh.normals.push_back(n);
      mesh.positions.push_back(t.v2); mesh.normals.push_back(n);
      mesh.indices.push_back(base);
      mesh.indices.push_back(base + 1);
      mesh.indices.push_back(base + 2);
    }
  };

  if (flat) {
    emitFlat();
    return mesh;
  }

  if (shadingNormals.size() == static_cast<size_t>(nTri) * 3) {
    mesh.positions.reserve(static_cast<size_t>(nTri) * 3);
    mesh.normals.reserve(static_cast<size_t>(nTri) * 3);
    mesh.indices.reserve(static_cast<size_t>(nTri) * 3);
    for (int i = 0; i < nTri; ++i) {
      const Triangle& t = triangles[static_cast<size_t>(i)];
      const vec3 vs[3] = {t.v0, t.v1, t.v2};
      const vec3 fn = unit[static_cast<size_t>(i)];
      const u32 base = static_cast<u32>(mesh.positions.size());
      for (int k = 0; k < 3; ++k) {
        vec3 n = shadingNormals[static_cast<size_t>(i * 3 + k)];
        const float m = hlslpp::length(n);
        n = m > 1e-12f ? n / m : fn;
        mesh.positions.push_back(vs[k]);
        mesh.normals.push_back(n);
      }
      mesh.indices.push_back(base);
      mesh.indices.push_back(base + 1);
      mesh.indices.push_back(base + 2);
    }
    return mesh;
  }

  struct Key {
    i64 x, y, z;
    bool operator==(const Key& o) const { return x == o.x && y == o.y && z == o.z; }
  };
  struct KeyHash {
    size_t operator()(const Key& k) const {
      size_t h = 1469598103934665603ull;
      auto mix = [&](i64 v) {
        h ^= static_cast<size_t>(v);
        h *= 1099511628211ull;
      };
      mix(k.x); mix(k.y); mix(k.z);
      return h;
    }
    // FNV mixes well enough that unordered_dense can skip its own re-hash.
    using is_avalanching = void;
  };
  auto quant = [](const vec3& p) -> Key {
    return Key{
      static_cast<i64>(std::llround(static_cast<double>(p.x) * 1e9)),
      static_cast<i64>(std::llround(static_cast<double>(p.y) * 1e9)),
      static_cast<i64>(std::llround(static_cast<double>(p.z) * 1e9)),
    };
  };

  HashMap<Key, int, KeyHash> weld;
  std::vector<int> inv(static_cast<size_t>(nTri) * 3);
  std::vector<vec3> acc;
  acc.reserve(static_cast<size_t>(nTri));
  int next = 0;
  for (int i = 0; i < nTri; ++i) {
    const Triangle& t = triangles[static_cast<size_t>(i)];
    const vec3 vs[3] = {t.v0, t.v1, t.v2};
    for (int k = 0; k < 3; ++k) {
      const Key key = quant(vs[k]);
      auto [it, inserted] = weld.emplace(key, next);
      if (inserted) {
        acc.emplace_back(0.0f);
        ++next;
      }
      inv[static_cast<size_t>(i * 3 + k)] = it->second;
      acc[static_cast<size_t>(it->second)] += raw[static_cast<size_t>(i)];
    }
  }

  std::vector<vec3> vn(acc.size());
  for (size_t i = 0; i < acc.size(); ++i) {
    const float m = hlslpp::length(acc[i]);
    vn[i] = m > 1e-12f ? acc[i] / m : acc[i];
  }

  mesh.positions.reserve(static_cast<size_t>(nTri) * 3);
  mesh.normals.reserve(static_cast<size_t>(nTri) * 3);
  mesh.indices.reserve(static_cast<size_t>(nTri) * 3);
  for (int i = 0; i < nTri; ++i) {
    const Triangle& t = triangles[static_cast<size_t>(i)];
    const vec3 vs[3] = {t.v0, t.v1, t.v2};
    const vec3 fn = unit[static_cast<size_t>(i)];
    const u32 base = static_cast<u32>(mesh.positions.size());
    for (int k = 0; k < 3; ++k) {
      const vec3 averaged = vn[static_cast<size_t>(inv[static_cast<size_t>(i * 3 + k)])];
      const vec3 n = (float(hlslpp::dot(averaged, fn)) >= cosCrease) ? averaged : fn;
      mesh.positions.push_back(vs[k]);
      mesh.normals.push_back(n);
    }
    mesh.indices.push_back(base);
    mesh.indices.push_back(base + 1);
    mesh.indices.push_back(base + 2);
  }
  return mesh;
}

} // namespace cms
