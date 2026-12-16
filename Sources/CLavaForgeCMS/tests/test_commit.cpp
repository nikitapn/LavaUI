// 7E: incremental saves, crash recovery and compaction (docs/forge-voxel-paging.md).
#include <gtest/gtest.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <unistd.h>

#include "voxel/cms/brick_mesh.hpp"
#include "voxel/cms/snapshot.hpp"

using namespace cms;

namespace {

struct Temp {
  char path[64] = "/tmp/cms-commit-XXXXXX";
  Temp() { if (const int fd = mkstemp(path); fd >= 0) close(fd); }
  ~Temp() {
    std::remove(path);
    for (const auto& e : std::filesystem::directory_iterator("/tmp"))
      if (e.path().string().starts_with(std::string(path) + ".")) std::filesystem::remove(e.path());
  }
  size_t size() const { return std::filesystem::file_size(path); }
  // Interrupted full writes must not leave temporary files behind.
  int strays() const {
    int n = 0;
    for (const auto& e : std::filesystem::directory_iterator("/tmp"))
      n += e.path().string().starts_with(std::string(path) + ".");
    return n;
  }
};

// The field's state as a complete compact file.
std::string state(const BrickField& f) {
  std::ostringstream out(std::ios::binary);
  f.save(out);
  return out.str();
}

std::string reopened(const char* path) {
  BrickField f;
  f.loadFile(path);
  return state(f);
}

Stroke ball(bool add, vec3 c, float r, int depth, u8 material = 0) {
  Stroke s;
  s.add = add;
  s.sphere = {c, r};
  s.targetDepth = depth;
  s.material = material;
  return s;
}

BrickField edited() {
  BrickField f;
  f.generate(Scene::Sphere, 3, 9);
  std::mt19937 rng(5);
  std::normal_distribution<float> N;
  for (int k = 0; k < 24; ++k) {
    vec3 d = hlslpp::normalize(vec3(N(rng), N(rng), N(rng)));
    f.applyStroke(ball(k % 3 == 0, d * 2.0f, 0.3f, 6, u8(k % 5)));
  }
  return f;
}

} // namespace

TEST(CmsCommit, SavesAppendOnlyWhatChanged) {
  Temp file;
  auto f = edited();
  const auto first = f.commit(file.path);
  EXPECT_FALSE(first.appended);
  EXPECT_EQ(first.generation, 1u);
  EXPECT_EQ(reopened(file.path), state(f));
  const size_t full = file.size();

  // A small stroke rewrites a few pages and the index, nothing else.
  f.applyStroke(ball(false, vec3(0, 0, 2), 0.1f, 6, 3));
  const auto second = f.commit(file.path);
  EXPECT_TRUE(second.appended);
  EXPECT_EQ(second.generation, 2u);
  std::printf("full save %zu bytes, small stroke appended %llu\n", full, (unsigned long long)second.bytesWritten);
  EXPECT_LT(second.bytesWritten * 5, full);
  EXPECT_EQ(reopened(file.path), state(f));

  // Undo, then an unchanged save: still exact, and cheap.
  ASSERT_TRUE(f.undo());
  EXPECT_TRUE(f.commit(file.path).appended);
  EXPECT_EQ(reopened(file.path), state(f));
  const auto idle = f.commit(file.path);
  EXPECT_TRUE(idle.appended);
  EXPECT_EQ(idle.generation, 4u);
  EXPECT_LT(idle.bytesWritten, 64u * 1024);

  // The field now reads the appended pages: with no edit budget, a cut
  // matches a resident copy of the same edits.
  BrickField resident;
  std::istringstream in(state(f), std::ios::binary);
  resident.load(in);
  f.setEditCacheBudget(0);
  for (const LodView& view : {LodView{vec3(0, 0, 2.3f), 240, 6}, LodView{vec3(0, 0, 40), 240, 6}}) {
    BrickMesher a, b;
    a.setView(view);
    b.setView(view);
    a.rebuild(f);
    b.rebuild(resident);
    ASSERT_GT(a.stats().tris, 0u);
    EXPECT_EQ(a.mesh().indices.size(), b.mesh().indices.size());
    EXPECT_EQ(a.mesh().positions.size(), b.mesh().positions.size());
  }
}

// Stop each kind of save at every write boundary. Reopening must give the
// last complete generation, the field must be unchanged, and the next save
// must succeed.
TEST(CmsCommit, InterruptedSavesReopenTheLastCompleteGeneration) {
  struct Case { const char* stage; bool compact; bool published; };
  const Case cases[] = {
    {"data-torn", false, false},   {"data-written", false, false}, {"data-synced", false, false},
    {"root-torn", false, false},   {"root-written", false, true},  {"root-synced", false, true},
    {"temp-written", true, false}, {"temp-synced", true, false},   {"renamed", true, true},
  };
  for (const auto& c : cases) {
    SCOPED_TRACE(c.stage);
    Temp file;
    auto f = edited();
    f.commit(file.path);
    f.applyStroke(ball(true, vec3(0, 2, 0), 0.15f, 6, 2));
    f.commit(file.path); // generation 2, appended
    const auto before = state(f);
    f.applyStroke(ball(false, vec3(2, 0, 0), 0.2f, 6, 4));
    const auto after = state(f);
    ASSERT_NE(before, after);
    BrickField::CommitOptions options;
    options.compact = c.compact;
    options.interrupt = [&](std::string_view stage) {
      if (stage == c.stage) throw std::runtime_error("simulated crash");
    };
    EXPECT_THROW(f.commit(file.path, options), std::runtime_error);
    EXPECT_EQ(reopened(file.path), c.published ? after : before);
    EXPECT_EQ(state(f), after);
    EXPECT_EQ(file.strays(), 0);
    f.commit(file.path);
    EXPECT_EQ(reopened(file.path), after);
  }
}

// A torn root or a damaged newest index falls back to the previous root.
TEST(CmsCommit, DamagedNewestGenerationFallsBack) {
  Temp file;
  auto f = edited();
  f.commit(file.path);
  const auto first = state(f);
  f.applyStroke(ball(false, vec3(0, -2, 0), 0.2f, 6));
  f.commit(file.path);
  ASSERT_NE(reopened(file.path), first);
  std::ifstream probe(file.path, std::ios::binary);
  const SnapshotIndex index(probe);
  EXPECT_EQ(index.generation(), 2u);
  {
    // Flip the last index byte of generation 2.
    std::fstream io(file.path, std::ios::binary | std::ios::in | std::ios::out);
    io.seekg(std::streamoff(index.end() - 1));
    char c;
    io.get(c);
    io.seekp(std::streamoff(index.end() - 1));
    io.put(char(c ^ 1));
  }
  EXPECT_EQ(reopened(file.path), first);
}

// Rewriting the same region accumulates obsolete pages until a save writes a
// compact file instead. Compaction never changes the field.
TEST(CmsCommit, ObsoletePagesAreCompactedAway) {
  Temp file;
  auto f = edited();
  f.commit(file.path);
  const size_t compactSize = file.size();
  int appends = 0;
  bool compacted = false;
  for (int k = 0; k < 64 && !compacted; ++k) {
    // Repaint one region: the same pages are rewritten every time.
    auto paint = ball(true, vec3(0, 0, 2), 0.8f, 6, u8(1 + k % 4));
    paint.paintOnly = true;
    f.applyStroke(paint);
    const auto r = f.commit(file.path);
    if (r.appended) ++appends;
    else compacted = true;
  }
  EXPECT_GT(appends, 2);
  ASSERT_TRUE(compacted);
  // The automatic rewrite is a fresh save of the same field.
  EXPECT_EQ(file.size(), state(f).size());
  EXPECT_EQ(reopened(file.path), state(f));
  std::printf("compacted after %d appends; first save %zu bytes, compacted %zu\n", appends, compactSize,
              file.size());

  // An explicit compaction writes exactly a fresh save.
  f.applyStroke(ball(false, vec3(0, 0, -2), 0.2f, 6));
  f.commit(file.path);
  BrickField::CommitOptions options;
  options.compact = true;
  const auto before = state(f);
  EXPECT_FALSE(f.commit(file.path, options).appended);
  std::ifstream in(file.path, std::ios::binary);
  const std::string bytes{std::istreambuf_iterator<char>(in), {}};
  EXPECT_EQ(bytes, before);
  EXPECT_EQ(state(f), before);
}
