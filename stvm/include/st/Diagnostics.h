#pragma once

#include <string>
#include <vector>

#include "st/AST.h"

namespace st {

struct Diagnostic {
  enum class Level { Error, Warning };
  Level level;
  Loc loc;
  std::string message;
};

class Diagnostics {
 public:
  void error(Loc loc, std::string msg) {
    diags_.push_back({Diagnostic::Level::Error, loc, std::move(msg)});
    ++errors_;
  }
  void warning(Loc loc, std::string msg) {
    diags_.push_back({Diagnostic::Level::Warning, loc, std::move(msg)});
  }

  bool hasErrors() const { return errors_ > 0; }
  int errorCount() const { return errors_; }
  const std::vector<Diagnostic> &all() const { return diags_; }

  // Renders every diagnostic to stderr, prefixed with `filename:line:col:`.
  void print(const std::string &filename) const;

 private:
  std::vector<Diagnostic> diags_;
  int errors_ = 0;
};

}  // namespace st
