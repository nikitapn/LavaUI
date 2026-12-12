#pragma once

// Data-parallel loops on the process's worker pool (Taskflow, behind this
// header: its headers are heavy, so only parallel.cpp includes them).
//
// For independent pieces of CPU work, such as meshing bricks or splitting
// them into chunks: `fn` must touch nothing another index writes, and nothing
// that is not thread-safe (no Vulkan, no engine state). The caller blocks
// until every index has run.

#include <cstddef>
#include <functional>

namespace cms {

// Calls fn(i) for every i in [0, n), on the pool when there is enough of it to
// be worth handing out, inline otherwise.
void parallelFor(size_t n, const std::function<void(size_t)>& fn);

// Workers in the pool (not counting the calling thread, which only waits).
size_t workerCount();

} // namespace cms
