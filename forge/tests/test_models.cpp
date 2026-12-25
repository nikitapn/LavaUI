// What parts look like, as far as that can be said without a picture.
#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>

#include "forge/client/part_models.hpp"
#include "forge/glb.hpp"

namespace forge {
namespace {

const std::filesystem::path kModels = FORGE_MODELS;

Vec3 at(const LFVertex& v) { return {v.position[0], v.position[1], v.position[2]}; }
Vec3 facing(const LFVertex& v) { return {v.normal[0], v.normal[1], v.normal[2]}; }

/// Its triangles are seen from where they look to, and it is all there.
void sound(const Mesh& m, const std::string& what) {
  ASSERT_FALSE(m.indices.empty()) << what;
  ASSERT_EQ(m.indices.size() % 3, 0u) << what;
  size_t wrong = 0;
  for (size_t i = 0; i < m.indices.size(); i += 3) {
    for (size_t k = 0; k < 3; ++k) ASSERT_LT(m.indices[i + k], m.vertices.size()) << what;
    const LFVertex &a = m.vertices[m.indices[i]], &b = m.vertices[m.indices[i + 1]], &c = m.vertices[m.indices[i + 2]];
    const Vec3 out = cross(at(b) - at(a), at(c) - at(a));
    if (length(out) < 1e-9f) continue;
    // Of a hard edge that was smoothed over a few look askance.
    wrong += dot(out, facing(a) + facing(b) + facing(c)) < 0;
  }
  EXPECT_LE(wrong * 100, m.indices.size() / 3) << what << ": inside out";
  for (const LFVertex& v : m.vertices) ASSERT_NEAR(length(facing(v)), 1, 1e-3) << what;
}

struct Models : testing::Test {
  std::string error;
  std::shared_ptr<const Parts> parts = readParts(FORGE_PARTS, error);
  std::vector<std::string> wrong;
};

TEST_F(Models, EveryPartHasOneAndIsWhereItStands) {
  ASSERT_TRUE(parts) << error;
  const auto models = partModels(*parts, kModels, wrong);
  EXPECT_EQ(wrong, std::vector<std::string>{});
  for (const auto& [kind, def] : parts->all) {
    const auto model = models.find(kind);
    ASSERT_NE(model, models.end()) << kind;
    ASSERT_TRUE(model->second.blocks || !model->second.pieces.empty()) << kind;
    Vec3 lo{1e9f, 1e9f, 1e9f}, hi = lo * -1.0f;
    const auto grow = [&](Vec3 p) {
      lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)}, hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    };
    for (const ModelPiece& p : model->second.pieces) {
      sound(p.mesh, kind);
      for (const LFVertex& v : p.mesh.vertices) grow(at(v) + p.pivot);
    }
    if (model->second.blocks) continue;
    // In the cells it takes, but for a few that lean out.
    const auto [middle, half] = metres(Grid{}, def.bounds);
    const Vec3 off = (lo + hi) * 0.5f + Vec3{0.125f, 0.125f, 0.125f} - middle;
    EXPECT_LT(std::abs(off.x), 0.5f * half.x + 0.15f) << kind;
    EXPECT_LT(std::abs(off.z), 0.5f * half.z + 0.35f) << kind;
    EXPECT_GT(hi.y - lo.y, 0.3f * half.y) << kind;
  }
  // What works has something that shows it.
  const auto moves = [&](const char* kind, ModelPiece::Moves how) {
    return std::ranges::any_of(models.find(kind)->second.pieces, [how](const ModelPiece& p) { return p.moves == how; });
  };
  EXPECT_TRUE(moves("power.turbine", ModelPiece::Moves::Rotor));
  EXPECT_TRUE(moves("power.lamp", ModelPiece::Moves::Glow));
  EXPECT_TRUE(moves("struct.gate.sluice", ModelPiece::Moves::Panel));
  EXPECT_TRUE(moves("logic.plc", ModelPiece::Moves::Status));
  EXPECT_TRUE(moves("logic.hmi", ModelPiece::Moves::Screen));
  EXPECT_TRUE(models.find("struct.cement.4")->second.blocks);
}

/// The rotor turns round its own middle, which is that of the bore.
TEST_F(Models, ARotorIsRoundItsAxle) {
  const auto models = partModels(*parts, kModels, wrong);
  for (const ModelPiece& p : models.find("power.turbine")->second.pieces) {
    if (p.moves != ModelPiece::Moves::Rotor) continue;
    float far = 0;
    for (const LFVertex& v : p.mesh.vertices) far = std::max(far, std::hypot(v.position[0], v.position[1]));
    EXPECT_LT(far, parts->find("power.turbine")->turbine->bore / 2 + 0.02f);
  }
}

/// What a side is as a whole: how large, and that no part of it is twice there.
float area(const Mesh& m) {
  float all = 0;
  for (size_t i = 0; i < m.indices.size(); i += 3)
    all += length(cross(at(m.vertices[m.indices[i + 1]]) - at(m.vertices[m.indices[i]]), at(m.vertices[m.indices[i + 2]]) - at(m.vertices[m.indices[i]]))) / 2;
  return all;
}

TEST_F(Models, WallsAreMadeOfAsLittleAsTheyCan) {
  using Walls = std::array<Mesh, kBlockMaterials>;
  const auto cube = [](int x, int y = 0, int z = 0, size_t of = 0) { return Block{{{x, y, z}, {x + 3, y + 3, z + 3}}, of}; };
  const auto triangles = [](const Walls& all) {
    size_t n = 0;
    for (const Mesh& m : all) n += m.indices.size() / 3;
    return n;
  };
  std::vector<Block> row;
  for (int i = 0; i < 10; ++i) row.push_back(cube(4 * i - 20));
  Walls one;
  addBlocks(one, Grid{}, row);
  sound(one[0], "a row");
  EXPECT_EQ(triangles(one), 12u) << "ten in a row are one box";
  EXPECT_NEAR(area(one[0]), 42, 1e-3);

  // Of another stuff in the middle: nothing between them all the same.
  row[5].material = 1;
  Walls two;
  addBlocks(two, Grid{}, row);
  EXPECT_EQ(two[0].indices.size() / 3, 20u);
  EXPECT_EQ(two[1].indices.size() / 3, 8u);
  EXPECT_NEAR(area(two[0]) + area(two[1]), 42, 1e-3);
  for (const Mesh& m : two)
    if (!m.indices.empty()) sound(m, "of two kinds");

  // Lying across each other, and one on its own that only touches an edge.
  Walls shape;
  addBlocks(shape, Grid{}, std::vector<Block>{{{{0, 0, 0}, {7, 11, 0}}, 0}, {{{0, 12, 0}, {3, 15, 0}}, 0}, {{{4, 12, 0}, {7, 15, 0}}, 0}, cube(8, 16, 1, 3)});
  EXPECT_EQ(shape[0].indices.size() / 3, 12u) << "a wall with two flush on top";
  EXPECT_EQ(shape[3].indices.size() / 3, 12u);

  // As the eye would find it, cell by cell, of a heap of anything.
  uint32_t next = 5;
  std::vector<Block> heap;
  std::map<std::array<int, 3>, size_t> cells;
  for (int i = 0; i < 300; ++i) {
    next = next * 1664525u + 1013904223u;
    const std::array<int, 3> at{int(next >> 8 & 7) - 4, int(next >> 12 & 7) - 4, int(next >> 16 & 7) - 4};
    const size_t of = next >> 20 & 3;
    if (cells.emplace(at, of).second) heap.push_back({{{at[0], at[1], at[2]}, {at[0], at[1], at[2]}}, of});
  }
  std::array<int, kBlockMaterials> sides{};
  for (const auto& [at, of] : cells)
    for (size_t axis = 0; axis < 3; ++axis)
      for (const int way : {-1, 1}) {
        auto by = at;
        by[axis] += way;
        sides[of] += !cells.contains(by);
      }
  Walls all;
  addBlocks(all, Grid{}, heap);
  for (size_t i = 0; i < kBlockMaterials; ++i) {
    sound(all[i], "a heap");
    EXPECT_NEAR(area(all[i]), float(sides[i]) / 16, 1e-2);
  }
  EXPECT_LT(triangles(all), 2u * size_t(sides[0] + sides[1] + sides[2] + sides[3]));

  // Too far apart to be of one piece: a server can say anything.
  Walls far;
  addBlocks(far, Grid{}, std::vector<Block>{cube(0), cube(1 << 30, 0, 0, 200)});
  EXPECT_EQ(triangles(far), 24u);
}

TEST_F(Models, TexturesGoOnFromWallToWall) {
  // Where a rectangle lies and what is on it follow each other everywhere.
  std::array<Mesh, kBlockMaterials> walls;
  addBlocks(walls, Grid{}, std::vector<Block>{{{{0, 0, 0}, {3, 3, 3}}, 0}, {{{4, 0, 0}, {7, 7, 3}}, 0}, {{{-9, 0, 2}, {-1, 3, 9}}, 0}});
  sound(walls[0], "walls");
  for (const LFVertex& v : walls[0].vertices) {
    const Vec3 p = at(v), n = facing(v);
    EXPECT_NEAR(v.uv[0], std::abs(n.x) > 0.5f ? -n.x * p.z : std::abs(n.y) > 0.5f ? p.x : n.z * p.x, 1e-5);
    EXPECT_NEAR(v.uv[1], std::abs(n.y) > 0.5f ? n.y * p.z : -p.y, 1e-5);
  }
  sound(crateMesh(), "a crate");
  for (size_t i = 0; i < kBlockMaterials; ++i) {
    const BlockMaterial b = blockMaterial(i);
    EXPECT_EQ(b.color.size(), 4u * b.kSize * b.kSize);
    EXPECT_NE(*std::ranges::max_element(b.color), *std::ranges::min_element(b.color));
  }
}

/// A file cut short or with a byte wrong is refused, or read as another one.
TEST_F(Models, ABrokenFileHurtsNobody) {
  std::ifstream in(kModels / "lamp.glb", std::ios::binary);
  const std::string good(std::istreambuf_iterator<char>(in), {});
  const auto file = std::filesystem::temp_directory_path() / ("forge-model-" + std::to_string(getpid()) + ".glb");
  const auto read = [&](const std::string& bytes) {
    std::ofstream(file, std::ios::binary) << bytes;
    std::vector<ModelNode> nodes;
    const bool fine = readModel(file, nodes, error);
    if (!fine) nodes.clear();
    for (const ModelNode& n : nodes)
      for (const uint32_t i : n.mesh.indices) EXPECT_LT(i, n.mesh.vertices.size());
    return fine;
  };
  EXPECT_TRUE(read(good));
  int refused = 0;
  for (size_t n = 0; n < good.size(); n += good.size() / 60) refused += !read(good.substr(0, n));
  EXPECT_GE(refused, 60);
  uint32_t next = 7;
  refused = 0;
  for (int i = 0; i < 1500; ++i) {
    std::string bad = good;
    for (int k = 0; k < 3; ++k) next = next * 1664525u + 1013904223u, bad[next % 3500] = char(next >> 24);
    refused += !read(bad);
  }
  EXPECT_GT(refused, 100);
  std::filesystem::remove(file);
  EXPECT_FALSE(read(""));
  std::filesystem::remove(file);
}

/// A .gltf has its shapes and pictures beside it, or in itself as text.
TEST_F(Models, WhatABlenderExportsInPiecesIsTheSame) {
  const std::string from = (kModels / "person.glb").string();
  std::ifstream in(from, std::ios::binary);
  const std::string all(std::istreambuf_iterator<char>(in), {});
  uint32_t size = 0;
  std::memcpy(&size, all.data() + 12, 4);
  const std::string json = all.substr(20, size), shapes = all.substr(20 + size + 8);
  const auto folder = std::filesystem::temp_directory_path() / ("forge-gltf-" + std::to_string(getpid()));
  std::filesystem::create_directories(folder / "in");
  std::ofstream(folder / "in/a b.bin", std::ios::binary) << shapes;
  std::ofstream(folder / "a.png", std::ios::binary) << "picture";
  const auto whole = readGlb(from, error);
  ASSERT_TRUE(whole) << error;
  int n = 0;
  const auto with = [&](const std::string& uri, const std::string& more = {}) {
    std::string text = json;
    const std::string key = "\"buffers\":[{";
    const size_t at = text.find(key);
    EXPECT_NE(at, std::string::npos);
    text.insert(at + key.size(), "\"uri\":\"" + uri + "\",");
    text.insert(text.find('{') + 1, more);
    const auto file = folder / ("m" + std::to_string(++n) + ".gltf");
    std::ofstream(file, std::ios::binary) << text;
    error.clear();
    return readGlb(file, error);
  };
  std::string packed;
  constexpr char kDigits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  for (size_t i = 0; i < shapes.size(); i += 3) {
    uint32_t v = 0;
    for (size_t k = 0; k < 3; ++k) v = v << 8 | (i + k < shapes.size() ? uint8_t(shapes[i + k]) : 0);
    for (int k = 3; k >= 0; --k) packed += size_t(3 - k) > shapes.size() - i ? '=' : kDigits[v >> (6 * k) & 63];
  }
  for (const auto& same : {with("in/a%20b.bin", "\"images\":[{\"uri\":\"a.png\"},{\"uri\":\"none.png\"}],"), with("data:application/octet-stream;base64," + packed)}) {
    ASSERT_TRUE(same) << error;
    ASSERT_EQ(same->meshes.size(), whole->meshes.size());
    ASSERT_EQ(same->nodes.size(), whole->nodes.size());
    for (size_t i = 0; i < same->meshes.size(); ++i) {
      EXPECT_EQ(same->meshes[i].at, whole->meshes[i].at);
      EXPECT_EQ(same->meshes[i].indices, whole->meshes[i].indices);
      EXPECT_EQ(same->meshes[i].surface, whole->meshes[i].surface);
    }
  }
  const auto pictured = with("in/a%20b.bin", "\"images\":[{\"uri\":\"a.png\"},{\"uri\":\"none.png\"}],");
  ASSERT_EQ(pictured->images.size(), 2u);
  EXPECT_EQ(std::string(pictured->images[0].begin(), pictured->images[0].end()), "picture");
  EXPECT_EQ(pictured->skipped.size(), 1u);
  for (const std::string& bad : {std::string("none.bin"), (folder / "in/a b.bin").string(), std::string("https://example.com/a.bin"), std::string("file:in/a%20b.bin"),
                                 std::string("data:;base64,AA*A"), std::string("data:text/plain,abc"), std::string("a.png")})
    EXPECT_FALSE(with(bad)) << bad;
  std::filesystem::remove_all(folder);
}

}  // namespace
}  // namespace forge
