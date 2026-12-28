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

// Prefer a widely-packaged backend: many distros ship
// libboost_stacktrace_basic but not libbacktrace.
#define BOOST_STACKTRACE_DYN_LINK
#if !defined(BOOST_STACKTRACE_USE_BACKTRACE) \
    && !defined(BOOST_STACKTRACE_USE_ADDR2LINE) \
    && !defined(BOOST_STACKTRACE_USE_NOOP)
#define BOOST_STACKTRACE_USE_BASIC
#endif
#include <boost/stacktrace.hpp>

std::string utils::stackTrace()
{
  return boost::stacktrace::to_string(boost::stacktrace::stacktrace());
}

#endif
