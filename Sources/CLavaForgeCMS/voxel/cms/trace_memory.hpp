#pragma once

// The process's resident memory, as a Tracy message and plot at a named
// stage: what a frame zone cannot show is how much a step allocated, and
// where. Nothing at all without TRACY_ENABLE.

#include "tracy/Tracy.hpp"

#ifdef TRACY_ENABLE
#include <cstdio>
#include <unistd.h>
#endif

namespace cms {

inline void traceResident([[maybe_unused]] const char* stage) {
#ifdef TRACY_ENABLE
  long pages = 0, resident = 0;
  if (FILE* f = std::fopen("/proc/self/statm", "r")) {
    if (std::fscanf(f, "%ld %ld", &pages, &resident) != 2) resident = 0;
    std::fclose(f);
  }
  const double mib = double(resident) * double(sysconf(_SC_PAGESIZE)) / (1024.0 * 1024.0);
  TracyPlot("Resident MiB", mib);
  char text[128];
  const int n = std::snprintf(text, sizeof text, "resident %.0f MiB after %s", mib, stage);
  TracyMessage(text, size_t(n));
#endif
}

} // namespace cms
