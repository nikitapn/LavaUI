#include "voxel/cms/rivers.hpp"

#include "voxel/cms/parallel.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <numbers>
#include <queue>

namespace cms {
namespace {
using Direction = PlanetAsset::Direction;

double dot(const Direction& a, const Direction& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
Direction cross(const Direction& a, const Direction& b) {
  return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}
Direction unit(Direction d) {
  const double l = std::sqrt(dot(d, d));
  if (l > 0)
    for (double& c : d) c /= l;
  return d;
}
Direction along(const Direction& a, double s, const Direction& b) {
  return {a[0] + s * b[0], a[1] + s * b[1], a[2] + s * b[2]};
}
double metres(const Direction& a, const Direction& b, double radius) {
  return radius * std::sqrt(std::max(0.0, dot(along(a, -1, b), along(a, -1, b))));
}

// The finest lattice in integer cube coordinates: a vertex on a seam has one
// key whichever face it is reached from.
struct Cube {
  int n;
  struct At { u32 face; int i, j; };
  std::array<int, 3> point(const At& a) const {
    std::array<int, 3> p;
    const u32 axis = a.face / 2;
    p[axis] = a.face % 2 ? 0 : n;
    p[(axis + 1) % 3] = a.i;
    p[(axis + 2) % 3] = a.j;
    return p;
  }
  u64 key(const At& a) const {
    const auto p = point(a);
    return u64(p[0]) << 42 | u64(p[1]) << 21 | u64(p[2]);
  }
  double coordinate(int i) const { return 2.0 * i / n - 1; }
  // Every other vertex that shares a face quad with `a`.
  template <class F> void neighbours(const At& a, const F& visit) const {
    const auto p = point(a);
    u64 seen[27];
    u32 count = 0;
    seen[count++] = key(a);
    for (u32 face = 0; face < 6; ++face) {
      const u32 axis = face / 2;
      if (p[axis] != (face % 2 ? 0 : n)) continue;
      const int i = p[(axis + 1) % 3], j = p[(axis + 2) % 3];
      for (int dj = -1; dj <= 1; ++dj)
        for (int di = -1; di <= 1; ++di) {
          const At b{face, i + di, j + dj};
          if (b.i < 0 || b.j < 0 || b.i > n || b.j > n) continue;
          const u64 k = key(b);
          if (std::find(seen, seen + count, k) != seen + count) continue;
          seen[count++] = k;
          visit(b, k);
        }
    }
  }
};

double elevation(const PlanetAsset& asset, const Direction& d, u32 level) {
  u32 axis = std::abs(d[1]) > std::abs(d[0]) ? 1 : 0;
  if (std::abs(d[2]) > std::abs(d[axis])) axis = 2;
  const double m = std::abs(d[axis]);
  return asset.elevation(2 * axis + (d[axis] < 0), std::clamp(d[(axis + 1) % 3] / m, -1.0, 1.0),
                         std::clamp(d[(axis + 2) % 3] / m, -1.0, 1.0), level);
}
} // namespace

float RiverNetwork::halfWidth(float area) { return 1.0f + 2.2f * std::sqrt(area * 1e-6f); }
float RiverNetwork::depth(float area) { return 0.2f + 0.35f * std::sqrt(area * 1e-6f); }

RiverNetwork::RiverNetwork(const PlanetAsset& asset, double seaLevel, double minArea) : radius_(asset.radius()) {
  if (!asset.hasChannels()) return;
  const u32 level = asset.levels() - 1;
  const Cube cube{int(PlanetAsset::cells << level)};

  // The river vertices, tile by tile. A coarse vertex holds the largest area
  // of its footprint, so a coarse tile without rivers rules out its children.
  // Level by level, each in the order of its parents: saves name rivers by
  // their place in this order.
  struct Found { Cube::At at; float area; };
  struct TileAt { u32 face, i, j; };
  std::vector<TileAt> tiles;
  for (u32 face = 0; face < 6; ++face) tiles.push_back({face, 0, 0});
  std::vector<std::vector<Found>> perTile;
  for (u32 l = 0; l <= level; ++l) {
    std::vector<std::array<bool, 4>> wet(tiles.size());
    if (l == level) perTile.resize(tiles.size());
    parallelFor(tiles.size(), [&](size_t t) {
      const u32 cells = PlanetAsset::cells;
      const auto [face, ti, tj] = tiles[t];
      const auto tile = asset.flowTile(face, l, ti, tj);
      for (u32 b = 0; b <= cells; ++b)
        for (u32 a = 0; a <= cells; ++a) {
          const float area = (*tile)[b * (cells + 1) + a].decode().area;
          if (area < minArea) continue;
          if (l == level) {
            const u32 i = ti * cells + a, j = tj * cells + b;
            // The tile that starts at a shared edge owns it.
            const bool ownsI = a < cells || i == cells << l, ownsJ = b < cells || j == cells << l;
            if (ownsI && ownsJ) perTile[t].push_back({{face, int(i), int(j)}, area});
            continue;
          }
          for (u32 q = 0; q < 4; ++q)
            wet[t][q] |= (q & 1 ? a >= cells / 2 : a <= cells / 2) && (q & 2 ? b >= cells / 2 : b <= cells / 2);
        }
    });
    if (l == level) break;
    std::vector<TileAt> next;
    for (size_t t = 0; t < tiles.size(); ++t)
      for (u32 q = 0; q < 4; ++q)
        if (wet[t][q]) next.push_back({tiles[t].face, 2 * tiles[t].i + (q & 1), 2 * tiles[t].j + (q >> 1)});
    tiles = std::move(next);
  }
  std::vector<std::vector<Found>> perFace(6);
  for (size_t t = 0; t < tiles.size(); ++t) perFace[tiles[t].face].insert(perFace[tiles[t].face].end(), perTile[t].begin(), perTile[t].end());

  const auto direction = [&](const Cube::At& a) {
    return PlanetAsset::direction(a.face, cube.coordinate(a.i), cube.coordinate(a.j));
  };
  const auto height = [&](const Cube::At& a) {
    return float(asset.elevation(a.face, cube.coordinate(a.i), cube.coordinate(a.j), level));
  };
  // Those at or below the sea are its floor. The bake left them none, but
  // the file rounds elevations, and this sea may stand higher than its own.
  std::vector<Found> found;
  std::vector<float> bed;
  HashMap<u64, u32> index;
  for (const auto& list : perFace) {
    std::vector<float> heights(list.size());
    parallelForRange(list.size(), 1024, [&](size_t begin, size_t end) {
      for (size_t v = begin; v < end; ++v) heights[v] = height(list[v].at);
    });
    for (size_t v = 0; v < list.size(); ++v)
      if (heights[v] > seaLevel && index.emplace(cube.key(list[v].at), u32(found.size())).second) {
        found.push_back(list[v]);
        bed.push_back(heights[v]);
      }
  }
  const u32 count = u32(found.size());

  // Priority-Flood from the mouths, as erosion.cpp's drain.
  struct Mouth { Cube::At at; float bed; };
  std::vector<double> water(count, INFINITY);
  std::vector<Mouth> mouth(count, {{none, 0, 0}, 0});
  using Item = std::pair<double, u32>;
  std::priority_queue<Item, std::vector<Item>, std::greater<>> open;
  for (u32 v = 0; v < count; ++v) {
    double steepest = 0;
    const auto d = direction(found[v].at);
    cube.neighbours(found[v].at, [&](const Cube::At& b, u64 k) {
      if (index.contains(k)) return;
      const float h = height(b);
      if (h > seaLevel) return;
      const double slope = (bed[v] - seaLevel) / metres(d, direction(b), radius_);
      if (slope > steepest) steepest = slope, mouth[v] = {b, h};
    });
    if (steepest > 0) water[v] = bed[v], open.emplace(water[v], v);
  }
  std::vector<u32> order;
  std::vector<u8> closed(count, 0);
  order.reserve(count);
  while (!open.empty()) {
    const auto [w, v] = open.top();
    open.pop();
    if (closed[v]) continue;
    closed[v] = 1;
    order.push_back(v);
    cube.neighbours(found[v].at, [&](const Cube::At&, u64 k) {
      const auto it = index.find(k);
      if (it == index.end() || closed[it->second]) return;
      const u32 q = it->second;
      const double level = std::max<double>(bed[q], std::nextafter(w, double(INFINITY)));
      if (level < water[q]) water[q] = level, open.emplace(level, q);
    });
  }

  // Nodes downstream first. Rivers the flood never reached end inland, which
  // only a file without a full routing has; they are left out.
  std::vector<u32> node(count, none);
  // A beach within a hand of the sea is no sea to look at: past its mouth a river
  // runs on over it to water a metre deep, the shortest way there. Rivers
  // that meet on the beach run on as one.
  HashMap<u64, u32> beach;
  const auto runOut = [&](const Mouth& from, float area) {
    struct Step { Cube::At at; float bed; u32 parent; };
    std::vector<Step> steps{{from.at, from.bed, none}};
    HashMap<u64, u8> seen{{cube.key(from.at), 1}};
    u32 end = 0, joined = none;
    for (u32 k = 0; k < steps.size() && steps.size() < 20000; ++k) {
      if (const auto it = beach.find(cube.key(steps[k].at)); it != beach.end()) joined = it->second;
      if (joined != none || steps[k].bed < seaLevel - 1) {
        end = k;
        break;
      }
      cube.neighbours(steps[k].at, [&](const Cube::At& b, u64 key) {
        if (!seen.emplace(key, 1).second) return;
        const float h = height(b);
        if (h <= seaLevel + 0.3) steps.push_back({b, h, k});
      });
    }
    u32 to = joined, k = end;
    if (joined != none) {
      k = steps[end].parent;
      for (u32 v = joined; nodes_[v].downstream != none; v = nodes_[v].downstream)
        nodes_[v].area = std::max(nodes_[v].area, area);
    }
    for (; k != none; k = steps[k].parent) {
      nodes_.push_back({direction(steps[k].at), steps[k].bed, to == none ? 0 : area, to});
      to = u32(nodes_.size() - 1);
      beach.emplace(cube.key(steps[k].at), to);
    }
    return to;
  };
  for (const u32 v : order) {
    const auto d = direction(found[v].at);
    u32 to = none;
    double steepest = 0;
    if (mouth[v].at.face == none)
      cube.neighbours(found[v].at, [&](const Cube::At& b, u64 k) {
        const auto it = index.find(k);
        if (it == index.end() || node[it->second] == none || !(water[it->second] < water[v])) return;
        const double slope = (water[v] - water[it->second]) / metres(d, direction(b), radius_);
        if (slope > steepest) steepest = slope, to = node[it->second];
      });
    else
      to = runOut(mouth[v], found[v].area);
    node[v] = u32(nodes_.size());
    nodes_.push_back({d, bed[v], found[v].area, to});
  }
  for (u32 v = 0; v < nodes_.size(); ++v) {
    const u32 r = nodes_[v].downstream;
    if (r == none) continue;
    u32& up = nodes_[r].upstream;
    if (up == none || nodes_[v].area > nodes_[up].area) up = v;
  }
  // Routing steps between lattice vertices, so rivers turn by 45°.
  for (u32 pass = 0; pass < 8; ++pass) {
    auto smooth = nodes_;
    for (u32 v = 0; v < nodes_.size(); ++v) {
      const Node& a = nodes_[v];
      if (a.downstream == none || a.upstream == none) continue;
      const auto &u = nodes_[a.upstream].direction, &w = nodes_[a.downstream].direction;
      Direction d;
      for (u32 c = 0; c < 3; ++c) d[c] = 0.25 * u[c] + 0.5 * a.direction[c] + 0.25 * w[c];
      smooth[v].direction = unit(d);
    }
    nodes_ = std::move(smooth);
  }

  // Two sections a node: the ground between two vertices of a diagonal
  // channel rises to its banks' height, which one section a node would miss.
  std::vector<u32> joins; // per reach, the node it ends on
  for (u32 v = 0; v < nodes_.size(); ++v) {
    const u32 r = nodes_[v].downstream;
    if (nodes_[v].upstream != none || r == none) continue;
    const u32 first = u32(sections_.size());
    for (u32 a = v;;) {
      const u32 b = nodes_[a].downstream;
      const float area = nodes_[a].area;
      Section s{};
      s.area = area;
      s.direction = nodes_[a].direction;
      sections_.push_back(s);
      Direction mid;
      for (u32 c = 0; c < 3; ++c) mid[c] = nodes_[a].direction[c] + nodes_[b].direction[c];
      s.direction = unit(mid);
      sections_.push_back(s);
      if (nodes_[b].upstream != a || nodes_[b].downstream == none) {
        s.direction = nodes_[b].direction;
        sections_.push_back(s);
        joins.push_back(b);
        break;
      }
      a = b;
    }
    reaches_.push_back({first, u32(sections_.size()) - first});
  }
  const double cell = std::numbers::pi / 2 * radius_ / cube.n;
  parallelFor(reaches_.size(), [&](size_t k) {
    const Reach& reach = reaches_[k];
    for (u32 i = 0; i < reach.count; ++i) {
      Section& s = sections_[reach.first + i];
      const auto& before = sections_[reach.first + (i ? i - 1 : 0)].direction;
      const auto& after = sections_[reach.first + std::min(i + 1, reach.count - 1)].direction;
      const auto right = unit(cross(along(after, -1, before), s.direction));
      s.side = vec3(float(right[0]), float(right[1]), float(right[2]));
      // Wide enough to find the channel, which the smoothing can leave to
      // one side.
      s.half = std::max(1.5f * halfWidth(s.area), float(0.8 * cell));
      for (u32 q = 0; q < samples; ++q) {
        const double x = s.half * (2.0 * q / (samples - 1) - 1);
        s.ground[q] = float(elevation(asset, unit(along(s.direction, x / radius_, right)), level));
      }
    }
  });

  // Even sections stand on the nodes, so a reach knows where it joins.
  {
    std::vector<std::pair<u32, u32>> onNode(nodes_.size(), {none, 0});
    for (u32 v = 0, k = 0; v < nodes_.size(); ++v) {
      if (nodes_[v].upstream != none || nodes_[v].downstream == none) continue;
      for (u32 a = v, i = 0; i + 1 < reaches_[k].count; i += 2, a = nodes_[a].downstream) onNode[a] = {k, i};
      ++k;
    }
    for (u32 k = 0; k < reaches_.size(); ++k) std::tie(reaches_[k].into, reaches_[k].at) = onNode[joins[k]];
  }

  // The water stands `depth` over the lowest ground of its section, and at
  // least as high as it does downstream: it backs up behind a bump. A reach
  // waits until the one it joins has its levels.
  std::vector<float> nodeLevel(nodes_.size(), NAN);
  for (u32 v = 0; v < nodes_.size(); ++v)
    if (nodes_[v].downstream == none) nodeLevel[v] = float(seaLevel);
  std::vector<u32> todo(reaches_.size()), later;
  for (u32 k = 0; k < todo.size(); ++k) todo[k] = k;
  // Where each reach starts: its even sections stand on the nodes from there.
  std::vector<u32> source;
  for (u32 v = 0; v < nodes_.size(); ++v)
    if (nodes_[v].upstream == none && nodes_[v].downstream != none) source.push_back(v);
  while (!todo.empty()) {
    later.clear();
    for (const u32 k : todo) {
      float level = nodeLevel[joins[k]];
      if (std::isnan(level)) {
        later.push_back(k);
        continue;
      }
      const Reach& reach = reaches_[k];
      sections_[reach.first + reach.count - 1].level = level;
      for (u32 i = reach.count - 1; i-- > 0;) {
        Section& s = sections_[reach.first + i];
        // Not at the ends, where the water thins to nothing.
        level = std::max(level, *std::min_element(s.ground.begin() + 1, s.ground.end() - 1) + depth(s.area));
        s.level = level;
      }
      u32 v = source[k];
      for (u32 i = 0; i + 1 < reach.count; i += 2, v = nodes_[v].downstream) nodeLevel[v] = sections_[reach.first + i].level;
    }
    if (later.size() == todo.size()) break;
    std::swap(todo, later);
  }
  for (const Reach& reach : reaches_)
    for (u32 i = 0; i < reach.count; ++i) {
      const auto &a = sections_[reach.first + (i > 2 ? i - 2 : 0)],
                 &b = sections_[reach.first + std::min(i + 2, reach.count - 1)];
      sections_[reach.first + i].slope =
        std::max(0.0f, a.level - b.level) / std::max(1.0f, float(metres(a.direction, b.direction, radius_)));
    }
  for (const Reach& reach : reaches_) {
    Ball ball{sections_[reach.first + reach.count / 2].direction, 0};
    for (u32 i = 0; i < reach.count; ++i) {
      const auto d = along(sections_[reach.first + i].direction, -1, ball.centre);
      ball.radius = std::max(ball.radius, std::sqrt(dot(d, d)) + sections_[reach.first + i].half / radius_);
    }
    bounds_.push_back(ball);
  }
}

float RiverNetwork::drop(float area, float lost) {
  if (!(lost > 0)) return 0;
  // Depth goes with the 3/5 power of the flow in a wide channel (Manning).
  // The last few percent are a film: the bed is drawn dry.
  const double left = std::max(0.0, (1 - lost / flow(area) - 0.03) / 0.97);
  return 1.05f * depth(area) * float(1 - std::pow(left, 0.6));
}

double RiverNetwork::speed(const Section& s) {
  return std::clamp(std::pow(depth(s.area), 2.0 / 3) * std::sqrt(s.slope) / 0.05, 0.25, 6.0);
}

float RiverNetwork::surface(const Section& s, u32 k) {
  const int mid = samples / 2;
  // Level up to a bank. Where the ground on this side never rises out of the
  // water, it would hang in the air: a film that thins to nothing instead.
  const int step = int(k) < mid ? -1 : 1;
  for (int q = int(k); q >= 0 && q < int(samples); q += step)
    if (s.ground[q] >= s.level) return s.level;
  const float x = 2.0f * k / (samples - 1) - 1;
  return std::min(s.level, s.ground[k] + depth(s.area) * (1 - x * x));
}

std::optional<RiverNetwork::Water> RiverNetwork::at(const vec3& pos, const RiverChanges& changes) const {
  const Direction p{double(pos.x), double(pos.y), double(pos.z)};
  const Direction up = unit(p);
  const double elevation = std::sqrt(dot(p, p)) - radius_;
  std::optional<Water> best;
  for (u32 index = 0; index < reaches_.size(); ++index) {
    const auto off = along(up, -1, bounds_[index].centre);
    const double within = bounds_[index].radius + 50 / radius_;
    if (dot(off, off) > within * within) continue;
    const Reach& r = reaches_[index];
    const std::vector<float>* lost = nullptr;
    for (const auto& l : changes.losses)
      if (l.reach == index) lost = &l.lost;
    for (u32 i = 0; i + 1 < r.count; ++i) {
      const Section &a = sections_[r.first + i], &b = sections_[r.first + i + 1];
      // Between the two middles, in units of the radius.
      const auto run = along(b.direction, -1, a.direction), to = along(up, -1, a.direction);
      const double length = dot(run, run);
      if (!(length > 0)) continue;
      const double t = dot(to, run) / length;
      if (t < 0 || t > 1) continue;
      const Direction side{std::lerp(double(a.side.x), double(b.side.x), t), std::lerp(double(a.side.y), double(b.side.y), t),
                           std::lerp(double(a.side.z), double(b.side.z), t)};
      const double half = std::lerp(double(a.half), double(b.half), t);
      const double x = dot(along(to, -t, run), side) * radius_ / half;
      if (std::abs(x) > 1) continue;
      if (std::any_of(changes.hidden.begin(), changes.hidden.end(),
                      [&](const auto& h) { return h.reach == index && i >= h.first && i < h.last; }))
        continue;
      const double column = (x + 1) * 0.5 * (samples - 1);
      const u32 k = std::min(u32(column), samples - 2);
      const auto across = [&](const Section& s, u32 which, double& ground) {
        const float drop = RiverNetwork::drop(s.area, lost ? (*lost)[which] : 0);
        ground = std::lerp(double(s.ground[k]), double(s.ground[k + 1]), column - k);
        return std::lerp(double(surface(s, k)), double(surface(s, k + 1)), column - k) - drop;
      };
      double groundA, groundB;
      const double levelA = across(a, i, groundA), levelB = across(b, i + 1, groundB);
      const double level = std::lerp(levelA, levelB, t), ground = std::lerp(groundA, groundB, t);
      if (level <= ground || elevation > level || elevation < ground - 1.5 || (best && best->surface >= level)) continue;
      const auto flow = unit(along(cross(a.direction, {double(a.side.x), double(a.side.y), double(a.side.z)}), -a.slope, a.direction));
      const double v = speed(a);
      best = Water{float(level), float(ground), vec3(float(flow[0] * v), float(flow[1] * v), float(flow[2] * v))};
    }
  }
  return best;
}

RiverMesh RiverNetwork::mesh(const vec3& eye, double reach, const RiverChanges& changes, Part part,
                             const std::vector<u32>& chosen) const {
  RiverMesh out;
  const Direction at{double(eye.x), double(eye.y), double(eye.z)};
  const auto near = [&](const Section& s) {
    const auto d = along(at, -(radius_ + s.level), s.direction);
    return dot(d, d) < reach * reach;
  };
  HashMap<u32, std::vector<const RiverChanges::Hidden*>> live;
  for (const auto& span : changes.hidden) live[span.reach].push_back(&span);
  HashMap<u32, const std::vector<float>*> losses;
  for (const auto& l : changes.losses) losses[l.reach] = &l.lost;
  for (size_t n = 0; n < (part == Part::only ? chosen.size() : reaches_.size()); ++n) {
    const u32 index = part == Part::only ? chosen[n] : u32(n);
    if (part == Part::without && std::binary_search(chosen.begin(), chosen.end(), index)) continue;
    const Reach& r = reaches_[index];
    const auto spans = live.empty() ? live.end() : live.find(index);
    const auto loss = losses.empty() ? losses.end() : losses.find(index);
    bool open = false; // the previous section is in the mesh
    for (u32 i = 0; i < r.count; ++i) {
      const Section& s = sections_[r.first + i];
      if (!near(s)) {
        open = false;
        continue;
      }
      const float lost = loss != losses.end() ? (*loss->second)[i] : 0;
      bool ends = false, hidden = false; // the flood draws from here on, or here
      if (spans != live.end())
        for (const auto* span : spans->second) {
          if (i < span->first || i > span->last) continue;
          hidden |= i > span->first && i < span->last;
          ends |= i == span->first;
        }
      if (hidden) {
        open = false;
        continue;
      }
      const float drop = RiverNetwork::drop(s.area, lost);
      const Direction side{double(s.side.x), double(s.side.y), double(s.side.z)};
      // Downstream and downhill.
      const auto flow = unit(along(cross(s.direction, side), -s.slope, s.direction));
      const double speed = RiverNetwork::speed(s);
      // A tributary's last section lies in the middle of the river it joins.
      const bool last = i + 1 == r.count;
      const u32 base = u32(out.vertices.size());
      for (u32 k = 0; k < samples; ++k) {
        const float x = 2.0f * k / (samples - 1) - 1, h = surface(s, k) - drop;
        const auto p = along(s.direction, x * s.half / radius_, side);
        const double height = radius_ + h;
        const double l = height / std::sqrt(dot(p, p));
        out.vertices.push_back({{float(p[0] * l), float(p[1] * l), float(p[2] * l)},
                                {float(flow[0] * speed), float(flow[1] * speed), float(flow[2] * speed)},
                                last ? 0.0f : h - s.ground[k], x});
      }
      if (open)
        for (u32 k = 0; k + 1 < samples; ++k) {
          const u32 a = base - samples + k, b = base + k;
          for (const u32 v : {a, a + 1, b, b, a + 1, b + 1}) out.indices.push_back(v);
        }
      open = !ends;
    }
  }
  return out;
}

std::vector<u8> RiverNetwork::pack(const RiverChanges& changes) const {
  std::vector<u8> out;
  if (changes.hidden.empty() && changes.losses.empty()) return out;
  const auto put = [&](u32 v) {
    for (; v > 127; v >>= 7) out.push_back(u8(v | 128));
    out.push_back(u8(v));
  };
  put(u32(changes.hidden.size()));
  for (const auto& h : changes.hidden) put(h.reach), put(h.first), put(h.last - h.first);
  put(u32(changes.losses.size()));
  for (const auto& l : changes.losses) {
    put(l.reach);
    const Section* at = &sections_[reaches_[l.reach].first];
    const u32 n = u32(l.lost.size());
    u32 first = 0;
    while (first < n && !(l.lost[first] > 0)) ++first;
    const float unit = first < n ? float(flow(at[first].area)) / 256 : 0;
    const u32 bits = std::bit_cast<u32>(unit);
    for (u32 b = 0; b < 32; b += 8) out.push_back(u8(bits >> b));
    if (!(unit > 0)) continue; // a river that is full again, drawn a last time
    // Runs of one loss: how many sections, and how much more than before.
    i64 was = 0;
    for (u32 i = 0; i < n;) {
      const auto units = [&](u32 k) { return i64(std::ceil(double(std::max(l.lost[k], 0.0f)) / unit - 1e-3)); }; // which may come from here
      const i64 now = units(i);
      const u32 from = i;
      while (i < n && units(i) == now) ++i;
      put(i - from);
      const i64 more = now - was;
      put(u32(more < 0 ? -2 * more - 1 : 2 * more));
      was = now;
    }
  }
  return out;
}

std::optional<RiverChanges> RiverNetwork::unpack(std::span<const u8> bytes) const {
  RiverChanges out;
  if (bytes.empty()) return out;
  bool good = true;
  const auto get = [&]() -> u32 {
    u32 v = 0;
    for (u32 shift = 0; shift < 35 && !bytes.empty(); shift += 7) {
      const u8 b = bytes[0];
      bytes = bytes.subspan(1);
      v |= u32(b & 127) << shift;
      if (!(b & 128)) return v;
    }
    good = false;
    return 0;
  };
  const u32 hidden = get();
  for (u32 k = 0; good && k < hidden; ++k) {
    RiverChanges::Hidden h{};
    h.reach = get(), h.first = get();
    const u32 more = get();
    // The last may be one past the end (LiveRivers::changes).
    if (!good || h.reach >= reaches_.size() || h.first > reaches_[h.reach].count || more > reaches_[h.reach].count - h.first)
      return std::nullopt;
    h.last = h.first + more;
    out.hidden.push_back(h);
  }
  const u32 losses = get();
  std::vector<bool> known(reaches_.size());
  for (u32 k = 0; good && k < losses; ++k) {
    RiverChanges::Loss l{get(), {}};
    if (!good || l.reach >= reaches_.size() || known[l.reach] || bytes.size() < 4) return std::nullopt;
    known[l.reach] = true;
    const Reach& reach = reaches_[l.reach];
    u32 bits = 0;
    for (u32 b = 0; b < 4; ++b) bits |= u32(bytes[b]) << (8 * b);
    bytes = bytes.subspan(4);
    const float unit = std::bit_cast<float>(bits);
    if (!std::isfinite(unit) || unit < 0) return std::nullopt;
    l.lost.resize(reach.count);
    i64 units = 0;
    for (u32 i = 0; unit > 0 && i < reach.count;) {
      const u32 run = get(), more = get();
      if (!good || !run || run > reach.count - i) return std::nullopt;
      units += more & 1 ? -i64(more >> 1) - 1 : i64(more >> 1);
      if (units < 0) return std::nullopt;
      for (u32 end = i + run; i < end; ++i)
        l.lost[i] = float(std::min(flow(sections_[reach.first + i].area), double(units) * unit));
    }
    out.losses.push_back(std::move(l));
  }
  if (!good || !bytes.empty()) return std::nullopt;
  return out;
}

} // namespace cms
