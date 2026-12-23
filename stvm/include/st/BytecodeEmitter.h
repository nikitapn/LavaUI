// Lowers LLVM IR to stvm register bytecode.
//
// LLVM IR is already SSA register-based, so walking the IR directly maps most
// instructions one-to-one into frame-local registers without a TableGen
// MachineInstr backend:
//
//   * Parameters occupy [0 .. nparams).
//   * Non-void SSA values get one register slot each.
//   * Constants are materialised once at function entry into pooled registers.
//   * Call arguments share a contiguous block; scratch registers break PHI
//     parallel-copy cycles.
#pragma once

#include <string>
#include <vector>

#include "llvm/IR/Module.h"

#include "st/Diagnostics.h"

namespace st {

// Serialises `m` into a register-ISA .stvm module image. Returns false on failure.
bool emitBytecode(llvm::Module &m, std::vector<uint8_t> &out, Diagnostics &diags);

// Renders a module image as human-readable assembly (`stc --emit-asm`).
bool disassemble(const std::vector<uint8_t> &image, std::string &out);

}  // namespace st
