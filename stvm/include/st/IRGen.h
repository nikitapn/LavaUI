// Lowers the type-checked AST to LLVM IR.
//
// Type mapping:  BOOL -> i1,  INT -> i32,  REAL -> float,  VOID -> void.
// Locals become entry-block allocas; the mem2reg promotion in `optimize()`
// turns them into SSA values.
#pragma once

#include <memory>
#include <string>

#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"

#include "st/AST.h"
#include "st/Diagnostics.h"
#include "st/Sema.h"

namespace st {

// Returns nullptr on failure (details in `diags`). `ctx` must outlive the module.
std::unique_ptr<llvm::Module> generateIR(const Unit &unit, const SemaResult &sema,
                                         llvm::LLVMContext &ctx,
                                         const std::string &moduleName,
                                         Diagnostics &diags);

// Runs the standard pipeline at `level` (0-3), then normalises the IR into the
// shape the bytecode emitter expects: critical edges broken, allocas promoted.
void optimize(llvm::Module &m, unsigned level);

}  // namespace st
