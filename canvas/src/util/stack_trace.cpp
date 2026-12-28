#include "util/stack_trace.hpp"

#if defined(__APPLE__)

#include <execinfo.h>

#include <cstdlib>

std::string utils::stackTrace()
{
  void *frames[64];
  const int count = ::backtrace(frames, 64);
  char **symbols = ::backtrace_symbols(frames, count);
  if (symbols == nullptr) return {};
  std::string out;
  // The first is this function.
  for (int i = 1; i < count; ++i) {
    out += symbols[i];
    out += '\n';
  }
  std::free(symbols);
  return out;
}

#else

// Header-only basic backend (uses _Unwind_Backtrace and dladdr).
// Do not define BOOST_STACKTRACE_DYN_LINK: Boost 1.92 split frame collection
// into libboost_stacktrace_dump, which is absent on older Boost and not
// linked by meson/SwiftPM.
#include <boost/stacktrace.hpp>

std::string utils::stackTrace()
{
  return boost::stacktrace::to_string(boost::stacktrace::stacktrace());
}

#endif
