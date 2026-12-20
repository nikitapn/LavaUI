#include "voxel/cms/parallel.hpp"

#include <algorithm>
#include <thread>

#include <taskflow/algorithm/for_each.hpp>
#include <taskflow/taskflow.hpp>

namespace cms {
namespace {

// All volumes share this pool. Leave one core for the engine loop while
// background jobs wait for their parallel stages to complete.
tf::Executor& executor() {
  static tf::Executor pool(std::max(2u, std::thread::hardware_concurrency()) - 1u);
  return pool;
}

} // namespace

size_t workerCount() { return executor().num_workers(); }

void parallelFor(size_t n, const std::function<void(size_t)>& fn) {
  // Below this a task costs more than the work: a refresh often remeshes
  // only a handful of bricks.
  if (n < 4) {
    for (size_t i = 0; i < n; ++i) fn(i);
    return;
  }
  tf::Taskflow flow;
  // Dynamic: brick costs range from an empty brick to a dense one.
  flow.for_each_index(size_t(0), n, size_t(1), [&](size_t i) { fn(i); },
                      tf::DynamicPartitioner<>());
  // Page faults can fail. Never publish a partially populated cut.
  executor().run(flow).get();
}

void parallelForRange(size_t n, size_t grain, const std::function<void(size_t, size_t)>& fn) {
  if (!n) return;
  grain = std::max<size_t>(grain, 1);
  const size_t chunks = (n + grain - 1) / grain;
  parallelFor(chunks, [&](size_t c) { fn(c * grain, std::min(n, (c + 1) * grain)); });
}

} // namespace cms
