#pragma once

#include <string>

namespace utils {

/// The calling thread's stack, one frame a line, for an error report.
std::string stackTrace();

} // namespace utils
