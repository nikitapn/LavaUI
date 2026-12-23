#include "st/Driver.h"

#include <cstdio>

#include "st.parser.hpp"

namespace st {

bool Driver::parseFile(const std::string &path) {
  filename = path;
  loc = Loc{1, 1};

  std::FILE *f = std::fopen(path.c_str(), "rb");
  if (!f) {
    diags.error(Loc{0, 0}, "cannot open '" + path + "'");
    return false;
  }

  beginScan(f);
  yy::parser parser(*this);
  const int rc = parser.parse();
  endScan();
  std::fclose(f);

  return rc == 0 && !diags.hasErrors();
}

void Diagnostics::print(const std::string &filename) const {
  for (const auto &d : diags_) {
    const char *level = d.level == Diagnostic::Level::Error ? "error" : "warning";
    if (d.loc.line > 0)
      std::fprintf(stderr, "%s:%d:%d: %s: %s\n", filename.c_str(), d.loc.line, d.loc.col,
                   level, d.message.c_str());
    else
      std::fprintf(stderr, "%s: %s: %s\n", filename.c_str(), level, d.message.c_str());
  }
}

}  // namespace st
