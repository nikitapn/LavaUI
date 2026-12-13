// BrickField snapshot: the binary format behind save() / load().
//
//   "CMSF"  u32 version  f32 extent  i32 brickDepth
//   v3 only: u32 built-in scene. The tree stops at authored bricks and
//   tag 1 with value 0 means "use generator" regardless of cache state.
//   u32 nodeCount  u32 brickCount
//   tree    pre-order, one byte per node:
//             0 internal -- its 8 children follow, in cornerOffset order
//             1 homogeneous leaf, then its i8 saturated value
//             2 brick leaf -- its brick is the next one in tree order
//   bricks  in tree order: f32 scale, u8 flags, i8 corner[512]
//   edges   per brick, in tree order: u32 count, then one record
//             (u16 t, i8 nx, i8 ny) per edge whose corners straddle zero,
//             in (axis, z, y, x) order
//   v2+: material per brick (zero, constant or 512 corner IDs)
//   u32     FNV-1a of every byte before it
//
// Little-endian throughout. Only what cannot be derived is written: node
// indices and depths follow from the walk, parents and bricksBelow from the
// tree, occupancy from the corners. An edge record is only ever read while its
// corners straddle zero, so the rest are dropped -- and which edges straddle is
// decided after every corner has loaded, with the same test the field uses,
// so the reader finds exactly the records the writer kept. Most of a surface
// brick's 1536 edge records are dead, which is most of the saving.
//
// The undo journal is not part of the field's state and is not saved.

#include "voxel/cms/field.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <istream>
#include <iterator>
#include <ostream>
#include <stdexcept>

namespace cms {
namespace {

static_assert(std::endian::native == std::endian::little,
              "the snapshot is written as the in-memory bytes of little-endian scalars");

constexpr char kMagic[4] = {'C', 'M', 'S', 'F'};
constexpr u32 kBakedVersion = 2;
constexpr u32 kGeneratedVersion = 3;

enum : u8 { kTagInternal = 0, kTagUniform = 1, kTagBrick = 2 };

u32 fnv1a(const u8* p, size_t n) {
  u32 h = 2166136261u;
  for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 16777619u;
  return h;
}

struct Writer {
  std::vector<u8> bytes;
  template <class T> void put(const T& v) {
    const auto* p = reinterpret_cast<const u8*>(&v);
    bytes.insert(bytes.end(), p, p + sizeof(T));
  }
  void put(const void* data, size_t n) {
    const auto* p = static_cast<const u8*>(data);
    bytes.insert(bytes.end(), p, p + n);
  }
};

struct Reader {
  const u8* p;
  const u8* end;
  template <class T> T get() {
    T v;
    get(&v, sizeof(T));
    return v;
  }
  void get(void* out, size_t n) {
    if (size_t(end - p) < n) throw std::runtime_error("BrickField::load: truncated");
    std::memcpy(out, p, n);
    p += n;
  }
};

// Which edges of a brick carry a record: exactly the ones whose corners
// straddle zero. Shared by the writer and the reader so they cannot disagree.
// Signs are gathered once over the closed 9^3 range -- the brick's own corners
// straight from its bytes, only the far layer through the tree -- since a
// cornerValue() per edge end is a tree walk and made a depth-5 save take 0.7 s.
template <class Fn>
void forEachCrossing(const BrickField& f, const FieldNode& n, Fn&& fn) {
  constexpr int side = int(kBrickCells) + 1;
  const Brick& b = f.bricks()[n.brick];
  const LatticeIndex base = n.index * int(kBrickCells);
  const i64 stride = f.brickStride(n.depth);
  std::array<bool, size_t(side * side * side)> neg{};
  for (int z = 0; z < side; ++z)
    for (int y = 0; y < side; ++y)
      for (int x = 0; x < side; ++x) {
        const bool owned = x < int(kBrickCells) && y < int(kBrickCells) && z < int(kBrickCells);
        // Owned bytes keep their sign through unpacking (packValue never maps
        // a negative to 0), so the byte's sign is cornerValue's sign.
        neg[size_t((z * side + y) * side + x)] =
          owned ? b.corner[Brick::cornerAt(u32(x), u32(y), u32(z))] < 0
                : f.cornerValue((base + ivec3(x, y, z)) * stride, stride) < 0.0f;
      }
  const auto at = [&](int x, int y, int z) { return neg[size_t((z * side + y) * side + x)]; };
  for (u32 axis = 0; axis < 3; ++axis)
    for (u32 z = 0; z < kBrickCells; ++z)
      for (u32 y = 0; y < kBrickCells; ++y)
        for (u32 x = 0; x < kBrickCells; ++x) {
          ivec3 g1{int(x), int(y), int(z)};
          g1[int(axis)] += 1;
          if (at(int(x), int(y), int(z)) != at(g1.x, g1.y, g1.z)) fn(Brick::edgeAt(axis, x, y, z));
        }
}

} // namespace

size_t BrickField::save(std::ostream& out) const {
  if (generated() && !scene_) throw std::logic_error("custom generators have no snapshot ID");
  Writer w;
  w.put(kMagic, sizeof(kMagic));
  w.put(generated() ? kGeneratedVersion : kBakedVersion);
  w.put(extent_);
  w.put(i32(brickDepth_));
  if (generated()) w.put(u32(*scene_));

  // Tree first, collecting brick leaves in the order the reader will see them.
  std::vector<u32> order; // brick leaves, pre-order
  std::vector<u8> tree;
  if (!generated()) tree.reserve(nodes_.size() * 2);
  u32 nodeCount = 0;
  const auto walk = [&](auto&& self, u32 idx) -> void {
    const FieldNode& n = nodes_[idx];
    ++nodeCount;
    if (generated() && !n.editsBelow) {
      tree.push_back(kTagUniform);
      tree.push_back(0);
    } else if (!n.isLeaf() && !n.edited) {
      tree.push_back(kTagInternal);
      for (u32 k = 0; k < 8; ++k) self(self, n.child0 + k);
    } else if (n.hasBrick()) {
      tree.push_back(kTagBrick);
      order.push_back(idx);
    } else {
      tree.push_back(kTagUniform);
      tree.push_back(static_cast<u8>(n.uniform));
    }
  };
  if (!nodes_.empty()) walk(walk, 0);
  w.put(nodeCount);
  w.put(u32(order.size()));
  w.put(tree.data(), tree.size());

  for (const u32 idx : order) {
    const Brick& b = bricks_[nodes_[idx].brick];
    w.put(b.scale);
    w.put(b.flags);
    w.put(b.corner.data(), b.corner.size());
  }
  std::vector<u32> live;
  for (const u32 idx : order) {
    const Brick& b = bricks_[nodes_[idx].brick];
    live.clear();
    forEachCrossing(*this, nodes_[idx], [&](u32 e) { live.push_back(e); });
    w.put(u32(live.size()));
    for (const u32 e : live) {
      w.put(b.edge[e].t);
      w.put(b.edge[e].n.x);
      w.put(b.edge[e].n.y);
    }
  }

  for (const u32 idx : order) {
    const auto& mats = brickMaterials_[nodes_[idx].brick];
    const u8 first = mats[0];
    bool uniform = true;
    for (u8 m : mats) {
      if (m != first) { uniform = false; break; }
    }
    if (uniform && first == 0) {
      w.put(u8(0));
    } else if (uniform) {
      w.put(u8(1));
      w.put(first);
    } else {
      w.put(u8(2));
      w.put(mats.data(), mats.size());
    }
  }

  w.put(fnv1a(w.bytes.data(), w.bytes.size()));
  out.write(reinterpret_cast<const char*>(w.bytes.data()), std::streamsize(w.bytes.size()));
  if (!out) throw std::runtime_error("BrickField::save: write failed");
  return w.bytes.size();
}

void BrickField::load(std::istream& in) {
  const std::vector<u8> bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  if (bytes.size() < sizeof(kMagic) + 5 * sizeof(u32))
    throw std::runtime_error("BrickField::load: truncated");
  u32 stored;
  std::memcpy(&stored, bytes.data() + bytes.size() - sizeof(u32), sizeof(u32));
  if (stored != fnv1a(bytes.data(), bytes.size() - sizeof(u32)))
    throw std::runtime_error("BrickField::load: checksum mismatch");

  Reader r{bytes.data(), bytes.data() + bytes.size() - sizeof(u32)};
  char magic[4];
  r.get(magic, sizeof(magic));
  if (std::memcmp(magic, kMagic, sizeof(kMagic)) != 0)
    throw std::runtime_error("BrickField::load: not a BrickField snapshot");
  const u32 ver = r.get<u32>();
  if (ver < 1 || ver > kGeneratedVersion) throw std::runtime_error("BrickField::load: unsupported version");
  const float extent = r.get<float>();
  const i32 brickDepth = r.get<i32>();
  const bool adaptive = ver == kGeneratedVersion;
  const Scene scene = adaptive ? Scene(r.get<u32>()) : Scene::Box;
  const u32 nodeCount = r.get<u32>();
  const u32 brickCount = r.get<u32>();
  if (!(extent > 0.0f) || !std::isfinite(extent) || brickDepth < 0 || brickDepth > kMaxBrickDepth ||
      nodeCount > bytes.size() || brickCount > bytes.size() / kBrickVol ||
      (adaptive && (!nodeCount || scene >= Scene::Count)))
    throw std::runtime_error("BrickField::load: bad header");

  // Parse into a fresh field and swap it in only once all of it is good.
  BrickField f;
  if (adaptive) f.generate(scene, extent, brickDepth);
  f.extent_ = extent;
  f.brickDepth_ = brickDepth;
  f.nodes_.reserve(nodeCount);
  f.bricks_.resize(brickCount);
  f.brickMaterials_.resize(brickCount);
  for (auto& m : f.brickMaterials_) m.fill(0);
  std::vector<u32> order;
  order.reserve(brickCount);

  // Pre-order, children as a block of 8 the way buildNode lays them out.
  const auto parse = [&](auto&& self, u32 idx) -> void {
    if (f.nodes_.size() > nodeCount) throw std::runtime_error("BrickField::load: tree overruns its count");
    const u8 tag = r.get<u8>();
    const FieldNode n = f.nodes_[idx];
    if (tag == kTagInternal) {
      if (int(n.depth) >= brickDepth) throw std::runtime_error("BrickField::load: tree deeper than brickDepth");
      const u32 child0 = static_cast<u32>(f.nodes_.size());
      f.nodes_.resize(child0 + 8);
      f.nodes_[idx].child0 = child0;
      for (int k = 0; k < 8; ++k) {
        FieldNode& c = f.nodes_[child0 + u32(k)];
        c.index = n.index * 2 + cornerOffset(k);
        c.depth = u8(n.depth + 1);
        c.parent = idx;
      }
      for (u32 k = 0; k < 8; ++k) self(self, child0 + k);
    } else if (tag == kTagUniform) {
      const i8 value = r.get<i8>();
      if (adaptive && value) throw std::runtime_error("BrickField::load: invalid generator tag");
      f.nodes_[idx].uniform = adaptive ? f.uniformSign(f.generator_.density, idx) : value;
    } else if (tag == kTagBrick) {
      if (!adaptive && int(n.depth) != brickDepth) throw std::runtime_error("BrickField::load: brick above brickDepth");
      if (order.size() >= brickCount) throw std::runtime_error("BrickField::load: more bricks than counted");
      f.nodes_[idx].brick = static_cast<u32>(order.size());
      if (adaptive) {
        f.setEdited(idx, true);
        f.markChanged(idx);
      }
      order.push_back(idx);
    } else {
      throw std::runtime_error("BrickField::load: bad node tag");
    }
  };
  if (nodeCount > 0) {
    if (adaptive) f.nodes_[0].uniform = 0;
    else f.nodes_.emplace_back();
    parse(parse, 0);
  }
  if (f.nodes_.size() != nodeCount || order.size() != brickCount)
    throw std::runtime_error("BrickField::load: tree does not match its counts");

  for (Brick& b : f.bricks_) {
    b.scale = r.get<float>();
    b.flags = r.get<u8>();
    r.get(b.corner.data(), b.corner.size());
  }
  if (adaptive) {
    for (const u32 i : order)
      if (f.bricks_[f.nodes_[i].brick].scale != f.nodeScale(f.nodes_[i].depth))
        throw std::runtime_error("BrickField::load: bad edit scale");
  }
  // Every corner is in, so the straddle test now sees what the writer saw.
  for (const u32 idx : order) {
    Brick& b = f.bricks_[f.nodes_[idx].brick];
    const u32 count = r.get<u32>();
    u32 read = 0;
    forEachCrossing(f, f.nodes_[idx], [&](u32 e) {
      if (read++ >= count) return;
      b.edge[e].t = r.get<u16>();
      b.edge[e].n.x = r.get<i8>();
      b.edge[e].n.y = r.get<i8>();
    });
    if (read != count) throw std::runtime_error("BrickField::load: edge count mismatch");
  }
  if (ver >= 2) {
    for (const u32 idx : order) {
      auto& mats = f.brickMaterials_[f.nodes_[idx].brick];
      const u8 mode = r.get<u8>();
      if (mode == 0) {
        mats.fill(0);
      } else if (mode == 1) {
        mats.fill(r.get<u8>());
      } else if (mode == 2) {
        r.get(mats.data(), mats.size());
      } else {
        throw std::runtime_error("BrickField::load: bad material mode");
      }
    }
  }
  if (r.p != r.end) throw std::runtime_error("BrickField::load: trailing bytes");

  // Derived state: bricksBelow up the tree (children follow their parent, so
  // a reverse sweep sees every child first), then occupancy from the corners.
  for (u32 i = static_cast<u32>(f.nodes_.size()); i-- > 0;) {
    FieldNode& n = f.nodes_[i];
    n.bricksBelow = n.hasBrick() ? 1u : 0u;
    if (!n.isLeaf())
      for (u32 k = 0; k < 8; ++k) n.bricksBelow += f.nodes_[n.child0 + k].bricksBelow;
  }
  for (const u32 idx : order) f.refreshOccupancy(idx);

  *this = std::move(f);
}

} // namespace cms
