// stc -- Structured Text compiler driver.
//
//   .st  --[flex/bison]-->  AST  --[Sema]-->  typed AST
//        --[IRGen]-->  LLVM IR  --[opt]-->  LLVM IR
//        --[RegBytecodeEmitter]-->  .stvm register bytecode

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "llvm/IR/LLVMContext.h"
#include "llvm/Support/raw_ostream.h"

#include "st/BytecodeEmitter.h"
#include "st/Driver.h"
#include "st/IRGen.h"
#include "st/Sema.h"

namespace {

void usage() {
  std::fprintf(stderr,
               "usage: stc [options] <input.st>\n"
               "\n"
               "  -o <file>      output path (default: <input>.stvm)\n"
               "  -O0..-O3       optimisation level (default: -O1)\n"
               "  --emit-ast     print the type-checked AST and stop\n"
               "  --emit-llvm    print LLVM IR and stop\n"
               "  --emit-asm     print stvm assembly instead of writing bytecode\n"
               "  -h, --help     this message\n");
}

std::string stripExtension(const std::string &p) {
  const size_t slash = p.find_last_of('/');
  const size_t dot = p.find_last_of('.');
  if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return p;
  return p.substr(0, dot);
}

}  // namespace

int main(int argc, char **argv) {
  std::string input, output;
  unsigned optLevel = 1;
  bool emitAst = false, emitLlvm = false, emitAsm = false;

  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "-h" || a == "--help") {
      usage();
      return 0;
    } else if (a == "-o" && i + 1 < argc) {
      output = argv[++i];
    } else if (a == "--emit-ast") {
      emitAst = true;
    } else if (a == "--emit-llvm") {
      emitLlvm = true;
    } else if (a == "--emit-asm") {
      emitAsm = true;
    } else if (a.size() == 3 && a.rfind("-O", 0) == 0 && a[2] >= '0' && a[2] <= '3') {
      optLevel = static_cast<unsigned>(a[2] - '0');
    } else if (!a.empty() && a[0] == '-') {
      std::fprintf(stderr, "stc: unknown option '%s'\n", a.c_str());
      usage();
      return 2;
    } else {
      input = a;
    }
  }

  if (input.empty()) {
    usage();
    return 2;
  }

  // --- 1. Parse -------------------------------------------------------------
  st::Driver drv;
  if (!drv.parseFile(input)) {
    drv.diags.print(input);
    return 1;
  }

  // --- 2. Semantic analysis -------------------------------------------------
  st::SemaResult sema;
  const bool ok = st::analyze(*drv.unit, drv.diags, sema);
  drv.diags.print(input);
  if (!ok) return 1;

  if (emitAst) {
    std::string dump;
    st::dumpUnit(*drv.unit, dump);
    std::fputs(dump.c_str(), stdout);
    return 0;
  }

  // --- 3. LLVM IR -----------------------------------------------------------
  llvm::LLVMContext ctx;
  st::Diagnostics irDiags;
  auto module = st::generateIR(*drv.unit, sema, ctx, input, irDiags);
  irDiags.print(input);
  if (!module) return 1;

  st::optimize(*module, optLevel);

  if (emitLlvm) {
    module->print(llvm::outs(), nullptr);
    return 0;
  }

  // --- 4. Bytecode ----------------------------------------------------------
  std::vector<uint8_t> image;
  st::Diagnostics beDiags;
  if (!st::emitBytecode(*module, image, beDiags)) {
    beDiags.print(input);
    return 1;
  }
  beDiags.print(input);

  if (emitAsm) {
    std::string text;
    if (!st::disassemble(image, text)) {
      std::fprintf(stderr, "stc: failed to disassemble the generated module\n");
      return 1;
    }
    std::fputs(text.c_str(), stdout);
    return 0;
  }

  if (output.empty()) output = stripExtension(input) + ".stvm";

  std::ofstream out(output, std::ios::binary);
  if (!out) {
    std::fprintf(stderr, "stc: cannot write '%s'\n", output.c_str());
    return 1;
  }
  out.write(reinterpret_cast<const char *>(image.data()),
            static_cast<std::streamsize>(image.size()));
  if (!out) {
    std::fprintf(stderr, "stc: write to '%s' failed\n", output.c_str());
    return 1;
  }

  return 0;
}
