// Parse driver: owns the scanner state, the resulting AST and the diagnostics
// bag. The Bison parser and Flex scanner both talk to this object.
#pragma once

#include <memory>
#include <string>

#include "st/AST.h"
#include "st/Diagnostics.h"

namespace st {

class Driver {
 public:
  Driver() : unit(std::make_unique<Unit>()) {}

  // Parses `path`. Returns false if the file could not be opened or a syntax
  // error was reported; details land in `diags`.
  bool parseFile(const std::string &path);

  std::unique_ptr<Unit> unit;
  Diagnostics diags;
  std::string filename;

  // Current scanner position, maintained by the Flex rules.
  Loc loc{1, 1};

  // Called by the Bison-generated parser on a syntax error.
  void syntaxError(const Loc &l, const std::string &msg) { diags.error(l, msg); }

  // --- scanner plumbing (defined in Driver.cpp) ---
  void beginScan(std::FILE *f);
  void endScan();
};

}  // namespace st

// YY_DECL (the scanner's signature) is declared in the generated st.parser.hpp,
// via the grammar's %code provides block -- it needs yy::parser to exist first.
