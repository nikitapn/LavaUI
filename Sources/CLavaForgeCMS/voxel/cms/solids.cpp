#include "voxel/cms/solids.hpp"

#include <algorithm>
#include <cmath>

namespace cms {

namespace {
// Boxes grow by this much, so that two that share a face leave no crack for
// a way to slip through: positions 10 km from the origin are rounded to 1 mm.
constexpr double kSkin = 0.005;
constexpr double kJoin = 0.01; // spans this close are one
} // namespace

bool Solids::Box::operator==(const Box& o) const {
  if (centre != o.centre || half != o.half) return false;
  for (int k = 0; k < 3; ++k)
    if (!hlslpp::all(axes[k] == o.axes[k])) return false;
  return true;
}

std::array<double, 6> Solids::bounds(const Box& b) {
  std::array<double, 6> out;
  for (int i = 0; i < 3; ++i) {
    double r = 0;
    for (int k = 0; k < 3; ++k) r += std::abs(double(float(b.axes[k][i]))) * b.half[k];
    out[i] = b.centre[i] - r;
    out[i + 3] = b.centre[i] + r;
  }
  return out;
}

Solids::Solids(std::vector<Box> boxes) : boxes_(std::move(boxes)) {
  order_.resize(boxes_.size());
  for (u32 i = 0; i < order_.size(); ++i) order_[i] = i;
  if (!boxes_.empty()) build(0, u32(boxes_.size()));
}

u32 Solids::build(u32 first, u32 count) {
  const u32 id = u32(nodes_.size());
  Node n{{1e300, 1e300, 1e300}, {-1e300, -1e300, -1e300}};
  for (u32 i = first; i < first + count; ++i) {
    const auto b = bounds(boxes_[order_[i]]);
    for (int k = 0; k < 3; ++k) {
      n.lo[k] = std::min(n.lo[k], b[k] - kSkin);
      n.hi[k] = std::max(n.hi[k], b[k + 3] + kSkin);
    }
  }
  nodes_.push_back(n);
  if (count <= 4) {
    nodes_[id].first = first;
    nodes_[id].count = count;
    return id;
  }
  int axis = 0;
  for (int k = 1; k < 3; ++k)
    if (n.hi[k] - n.lo[k] > n.hi[axis] - n.lo[axis]) axis = k;
  const u32 mid = count / 2;
  std::nth_element(order_.begin() + first, order_.begin() + first + mid, order_.begin() + first + count,
                   [&](u32 a, u32 b) { return boxes_[a].centre[axis] < boxes_[b].centre[axis]; });
  build(first, mid);
  const u32 right = build(first + mid, count - mid);
  nodes_[id].right = right;
  return id;
}

void Solids::spans(const vec3& a, const vec3& b, const vec3& up, double lo, double hi,
                   std::vector<Span>& out) const {
  out.clear();
  if (nodes_.empty() || !(hi > lo)) return;
  std::array<double, 3> pa, way, u;
  for (int i = 0; i < 3; ++i) {
    pa[i] = float(a[i]);
    way[i] = double(float(b[i])) - pa[i];
    u[i] = float(up[i]);
  }

  // The upright strip over the way, against a node: a ray up its middle, with
  // the node grown by half the way.
  const auto meets = [&](const Node& n) {
    double t0 = lo, t1 = hi;
    for (int i = 0; i < 3; ++i) {
      const double grow = 0.5 * std::abs(way[i]), o = pa[i] + 0.5 * way[i];
      const double l = n.lo[i] - grow - o, h = n.hi[i] + grow - o;
      if (std::abs(u[i]) < 1e-9) {
        if (l > 0 || h < 0) return false;
        continue;
      }
      const double x = l / u[i], y = h / u[i];
      t0 = std::max(t0, std::min(x, y));
      t1 = std::min(t1, std::max(x, y));
    }
    return t0 <= t1;
  };

  // The strip in its own two coordinates, s along the way and h up, cut by
  // the six sides of the box: what is left is where the two meet.
  struct Point { double s, h; };
  const auto cut = [&](const Box& box) {
    std::array<Point, 16> poly{{{0, lo}, {1, lo}, {1, hi}, {0, hi}}}, next;
    size_t count = 4;
    for (int k = 0; k < 3 && count; ++k) {
      double at = 0, along = 0, rise = 0;
      for (int i = 0; i < 3; ++i) {
        const double n = float(box.axes[k][i]);
        at += n * (pa[i] - box.centre[i]);
        along += n * way[i];
        rise += n * u[i];
      }
      for (const double sign : {1.0, -1.0}) {
        const double limit = box.half[k] + kSkin;
        const auto outside = [&](const Point& p) { return sign * (at + along * p.s + rise * p.h) - limit; };
        size_t kept = 0;
        for (size_t i = 0; i < count; ++i) {
          const Point &p = poly[i], &q = poly[(i + 1) % count];
          const double dp = outside(p), dq = outside(q);
          if (dp <= 0) next[kept++] = p;
          if ((dp < 0 && dq > 0) || (dp > 0 && dq < 0)) {
            const double t = dp / (dp - dq);
            next[kept++] = {p.s + (q.s - p.s) * t, p.h + (q.h - p.h) * t};
          }
        }
        poly = next;
        count = kept;
        if (!count) return;
      }
    }
    Span span{1e300, -1e300, 0};
    double s0 = 1, s1 = 0;
    for (size_t i = 0; i < count; ++i) {
      span.lo = std::min(span.lo, poly[i].h);
      span.hi = std::max(span.hi, poly[i].h);
      s0 = std::min(s0, poly[i].s);
      s1 = std::max(s1, poly[i].s);
    }
    span.at = 0.5 * (s0 + s1);
    if (span.hi > span.lo) out.push_back(span);
  };

  std::array<u32, 64> stack;
  size_t depth = 0;
  stack[depth++] = 0;
  while (depth) {
    const u32 id = stack[--depth];
    const Node& n = nodes_[id];
    if (!meets(n)) continue;
    if (n.count) {
      for (u32 i = n.first; i < n.first + n.count; ++i) cut(boxes_[order_[i]]);
    } else {
      stack[depth++] = n.right;
      stack[depth++] = id + 1;
    }
  }
  if (out.size() < 2) return;
  std::sort(out.begin(), out.end(), [](const Span& x, const Span& y) { return x.lo < y.lo; });
  size_t kept = 0;
  for (size_t i = 1; i < out.size(); ++i) {
    Span& s = out[kept];
    if (out[i].lo <= s.hi + kJoin) {
      const double had = s.hi - s.lo, adds = out[i].hi - out[i].lo;
      s.at = (s.at * had + out[i].at * adds) / (had + adds);
      s.hi = std::max(s.hi, out[i].hi);
    } else {
      out[++kept] = out[i];
    }
  }
  out.resize(kept + 1);
}

float Solids::distance(const vec3& p, float reach, float thin) const {
  if (nodes_.empty()) return reach;
  double best = reach;
  const double at[3] = {double(float(p.x)), double(float(p.y)), double(float(p.z))};
  std::array<u32, 64> stack;
  size_t depth = 0;
  stack[depth++] = 0;
  while (depth) {
    const u32 id = stack[--depth];
    const Node& n = nodes_[id];
    double d2 = 0;
    for (int i = 0; i < 3; ++i) {
      const double d = std::max({n.lo[i] - thin - at[i], at[i] - n.hi[i] - thin, 0.0});
      d2 += d * d;
    }
    if (d2 > 0 && d2 >= best * best) continue;
    if (!n.count) {
      stack[depth++] = n.right;
      stack[depth++] = id + 1;
      continue;
    }
    for (u32 b = n.first; b < n.first + n.count; ++b) {
      const Box& box = boxes_[order_[b]];
      double out2 = 0, in = -1e300;
      for (int k = 0; k < 3; ++k) {
        double q = 0;
        for (int i = 0; i < 3; ++i) q += double(float(box.axes[k][i])) * (at[i] - box.centre[i]);
        const double d = std::abs(q) - std::max(box.half[k], thin);
        out2 += d > 0 ? d * d : 0;
        in = std::max(in, d);
      }
      best = std::min(best, in > 0 ? std::sqrt(out2) : in);
    }
  }
  return float(best);
}

} // namespace cms
