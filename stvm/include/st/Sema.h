// Semantic analysis: name resolution, type checking, and insertion of the
// implicit INT -> REAL promotions that IRGen relies on.
//
// After a successful run every Expr node has a non-Void `type`, every VarRef
// resolves to a declared variable, and every Call resolves to a declared
// FUNCTION or a builtin.
#pragma once

#include <string>
#include <unordered_map>
#include <vector>

#include "st/AST.h"
#include "st/Diagnostics.h"

namespace st {

// Builtins the compiler knows how to lower directly to a syscall or an LLVM
// intrinsic, rather than to a CALL.
enum class Builtin {
  None,
  PrintInt, PrintReal, PrintBool,
  Abs, Min, Max, Sqrt, TicksMs,
  // Quality discharge and inspection. These are the only way a QUALIFIED value
  // can reach a branch condition or a physical output.
  IsGood, IsBad, IsUncertain, QualityOf, ValueOr, HoldLast, WithQuality,
  // LavaForge hardware & inter-controller I/O builtins.
  PowerMade, PowerUsed, TurbineFlow, TurbineHead, GateOpen,
  SetGate, SetTurbine, PublishReal, PublishBool,
  SetPump, TankLevel, WaterDepth,
};

Builtin lookupBuiltin(const std::string &name);

struct FuncSig {
  std::string name;
  QualifiedType ret;
  std::vector<QualifiedType> params;
  bool isProgram = false;
};

// Filled in by Sema, consumed by IRGen so it does not have to re-resolve names.
struct SemaResult {
  std::unordered_map<std::string, FuncSig> functions;       // key: uppercased name
  std::unordered_map<std::string, QualifiedType> globals;   // key: uppercased name
  std::unordered_map<std::string, QualifiedType> externals; // key: uppercased name
};

bool analyze(Unit &unit, Diagnostics &diags, SemaResult &out);

// ST is case-insensitive; every symbol table is keyed on this.
std::string canonical(const std::string &s);

}  // namespace st
