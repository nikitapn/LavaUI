// Lowers LLVM IR to the stvm register ISA.
//
// LLVM IR is already register-based, so most instructions map one-to-one into
// frame-local register slots.
//
// Register allocation
// -------------------
// "Registers" are frame-local slots, so no graph colouring is involved. Each
// function's window is laid out as:
//
//     [0 .. nparams)          parameters (the calling convention)
//     [.. )                   one register per non-void SSA value
//     [.. )                   constant pool -- see below
//     [.. )                   one shared argument block, sized to the widest call
//     [last - 1 .. last]      scratch registers, used to break copy cycles
//
// Constants are materialised once per function, at entry, into pooled
// registers so loop bodies do not reload loop-invariant constants on every
// iteration.
//
// The argument block can be shared across every call site because it is only
// live between the first argument MOV and the CALL itself, and no other call
// can intervene in that window.

#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/raw_ostream.h"

#include "st/BytecodeEmitter.h"
#include "stvm/bytecode.h"

#include "ModuleWriter.h"

#include "CodeBuffer.h"

using namespace llvm;

namespace st {

namespace {

class RegFuncEmitter {
 public:
  RegFuncEmitter(Function &f,
                 const std::unordered_map<const Function *, uint16_t> &funcIdx,
                 const std::unordered_map<const GlobalVariable *, uint16_t> &globalIdx,
                 Diagnostics &diags)
      : fn_(f), funcIdx_(funcIdx), globalIdx_(globalIdx), diags_(diags) {}

  bool run();

  const std::vector<uint8_t> &code() const { return buf_.bytes(); }
  unsigned numRegs() const { return nextReg_; }

 private:
  Function &fn_;
  const std::unordered_map<const Function *, uint16_t> &funcIdx_;
  const std::unordered_map<const GlobalVariable *, uint16_t> &globalIdx_;
  Diagnostics &diags_;

  CodeBuffer buf_;
  std::unordered_map<const Value *, unsigned> regs_;
  std::vector<const Constant *> pool_;
  unsigned nextReg_ = 0;
  unsigned argBase_ = 0;
  unsigned scratch_ = 0;
  unsigned scratch2_ = 0;
  bool failed_ = false;

  std::unordered_map<const BasicBlock *, size_t> blockOffset_;
  std::vector<std::pair<size_t, const BasicBlock *>> fixups_;

  bool assignRegs();
  unsigned regOf(const Value *v);

  void op(stvm_reg_opcode_t o) { buf_.u8(static_cast<uint8_t>(o)); }
  void r(unsigned reg) { buf_.u8(static_cast<uint8_t>(reg)); }

  void emitConstPool();
  void materializeInto(unsigned dst, const Value *v);
  void emitBlock(BasicBlock &bb);
  void emitInst(Instruction &inst);
  void emitPhiCopies(BasicBlock &from, BasicBlock *to);
  void emitBranchTo(BasicBlock *bb, stvm_reg_opcode_t o, const Value *cond);
  const BasicBlock *nextInLayout(const BasicBlock *bb) const;

  void fail(const std::string &msg) {
    if (!failed_) diags_.error(Loc{0, 0}, "register emitter: " + msg);
    failed_ = true;
  }
};

// Bit width if `t` is an integer narrower than the VM's 32-bit word, else 0.
// The optimiser introduces i8/i16 arithmetic freely; narrow values are kept
// zero-extended in a register.
unsigned narrowWidth(const llvm::Type *t) {
  if (const auto *it = dyn_cast<IntegerType>(t)) {
    const unsigned w = it->getBitWidth();
    if (w < 32) return w;
  }
  return 0;
}

bool isSignedPredicate(CmpInst::Predicate p) {
  return p == CmpInst::ICMP_SLT || p == CmpInst::ICMP_SLE ||
         p == CmpInst::ICMP_SGT || p == CmpInst::ICMP_SGE;
}

// True for constants that live in a register. Globals and functions are
// addressed by index, and basic blocks are branch targets.
bool isPoolable(const Value *v) {
  return isa<ConstantInt>(v) || isa<ConstantFP>(v) || isa<UndefValue>(v) ||
         isa<PoisonValue>(v);
}

unsigned RegFuncEmitter::regOf(const Value *v) {
  auto it = regs_.find(v);
  if (it != regs_.end()) return it->second;
  fail("value has no register assigned");
  return 0;
}

// A value is block-local when it is defined and entirely consumed inside one
// basic block, and no PHI reads it (a PHI consumes its input on the edge, after
// the block has ended). Such values can share registers with other block-local
// values whose live ranges do not overlap.
static bool isBlockLocal(const Instruction &inst) {
  if (inst.getType()->isVoidTy()) return false;
  if (isa<PHINode>(inst)) return false;
  for (const User *u : inst.users()) {
    const auto *ui = dyn_cast<Instruction>(u);
    if (!ui || isa<PHINode>(ui)) return false;
    if (ui->getParent() != inst.getParent()) return false;
  }
  return true;
}

bool RegFuncEmitter::assignRegs() {
  // 1. Parameters occupy the low registers -- the calling convention copies
  //    arguments straight into them.
  for (Argument &a : fn_.args()) regs_[&a] = nextReg_++;

  // 2. A dedicated register for every value that outlives its defining block.
  //    Everything else is handled by the recycling pass below.
  for (BasicBlock &bb : fn_)
    for (Instruction &inst : bb)
      if (!inst.getType()->isVoidTy() && !isBlockLocal(inst)) regs_[&inst] = nextReg_++;

  // 3. Recycle a shared pool for block-local temporaries. Without this a
  //    function needs one register per SSA value, and -O0 quality-propagating
  //    code blows past the 255-register ceiling almost immediately.
  //
  //    A destination is allocated *before* its operands are released, so a
  //    result never aliases an operand that is still being read -- some
  //    lowerings (ABS, MIN/MAX) expand to several instructions that re-read
  //    their inputs after writing the destination.
  const unsigned poolBase = nextReg_;
  unsigned poolHigh = poolBase;

  for (BasicBlock &bb : fn_) {
    std::unordered_map<const Instruction *, const Instruction *> lastUse;
    for (Instruction &inst : bb)
      for (const Use &u : inst.operands())
        if (auto *op = dyn_cast<Instruction>(u.get()))
          if (op->getParent() == &bb && isBlockLocal(*op)) lastUse[op] = &inst;

    std::vector<unsigned> freeRegs;
    unsigned next = poolBase;
    auto take = [&]() {
      if (!freeRegs.empty()) {
        unsigned r = freeRegs.back();
        freeRegs.pop_back();
        return r;
      }
      return next++;
    };

    for (Instruction &inst : bb) {
      if (!inst.getType()->isVoidTy() && isBlockLocal(inst)) regs_[&inst] = take();
      for (const Use &u : inst.operands()) {
        auto *op = dyn_cast<Instruction>(u.get());
        if (!op || op->getParent() != &bb || !isBlockLocal(*op)) continue;
        auto it = lastUse.find(op);
        if (it != lastUse.end() && it->second == &inst && regs_.count(op))
          freeRegs.push_back(regs_[op]);
      }
    }
    // A value with no uses at all still consumed a register.
    poolHigh = std::max(poolHigh, next);
  }
  nextReg_ = poolHigh;

  // 3. Constant pool. Call arguments and PHI incomings are materialised
  //    directly into their destination, so they need no pooled register.
  for (BasicBlock &bb : fn_) {
    for (Instruction &inst : bb) {
      if (isa<PHINode>(inst)) continue;
      if (const auto *call = dyn_cast<CallInst>(&inst)) {
        // Ordinary and runtime calls materialise constant arguments straight
        // into the argument block, so those need no pooled register. Intrinsics
        // are expanded inline and do read their operands from registers.
        const Function *callee = call->getCalledFunction();
        if (!callee || !callee->isIntrinsic()) continue;
      }
      for (const Use &u : inst.operands()) {
        const Value *v = u.get();
        if (!isPoolable(v)) continue;
        if (regs_.count(v)) continue;
        regs_[v] = nextReg_++;
        pool_.push_back(cast<Constant>(v));
      }
    }
  }

  // 4. Shared argument block, sized to the widest call in the function.
  unsigned maxArgs = 0;
  for (BasicBlock &bb : fn_)
    for (Instruction &inst : bb)
      if (const auto *call = dyn_cast<CallInst>(&inst))
        maxArgs = std::max<unsigned>(maxArgs, call->arg_size());
  argBase_ = nextReg_;
  nextReg_ += maxArgs;

  // 5. Two scratch registers: one breaks parallel-copy cycles, and both are
  //    used to sign-extend the operands of a narrow signed comparison.
  scratch_ = nextReg_++;
  scratch2_ = nextReg_++;

  if (nextReg_ > 255) {
    fail("function '" + fn_.getName().str() + "' needs " + std::to_string(nextReg_) +
         " registers; the ISA allows 255 (widen the operand fields to u16)");
    return false;
  }
  return true;
}

void RegFuncEmitter::materializeInto(unsigned dst, const Value *v) {
  if (const auto *ci = dyn_cast<ConstantInt>(v)) {
    const unsigned nw = narrowWidth(ci->getType());
    int32_t k = nw ? static_cast<int32_t>(ci->getValue().zextOrTrunc(32).getZExtValue())
                   : static_cast<int32_t>(ci->getSExtValue());
    if (k >= -128 && k <= 127) {
      op(STVM_ROP_LDI8);
      r(dst);
      buf_.u8(static_cast<uint8_t>(static_cast<int8_t>(k)));
    } else {
      op(STVM_ROP_LDI32);
      r(dst);
      buf_.u32(static_cast<uint32_t>(k));
    }
    return;
  }
  if (const auto *cf = dyn_cast<ConstantFP>(v)) {
    op(STVM_ROP_LDF);
    r(dst);
    buf_.f32(cf->getValueAPF().convertToFloat());
    return;
  }
  if (isa<UndefValue>(v) || isa<PoisonValue>(v)) {
    op(STVM_ROP_LDI8);
    r(dst);
    buf_.u8(0);
    return;
  }
  if (const auto *gv = dyn_cast<GlobalVariable>(v)) {
    auto it = globalIdx_.find(gv);
    if (it == globalIdx_.end()) {
      fail("reference to unknown global '" + gv->getName().str() + "'");
      return;
    }
    op(STVM_ROP_GLD);
    r(dst);
    buf_.u16(it->second);
    return;
  }
  // An ordinary SSA value: a register-to-register copy.
  unsigned src = regOf(v);
  if (src == dst) return;
  op(STVM_ROP_MOV);
  r(dst);
  r(src);
}

void RegFuncEmitter::emitConstPool() {
  for (const Constant *c : pool_) materializeInto(regs_[c], c);
}

const BasicBlock *RegFuncEmitter::nextInLayout(const BasicBlock *bb) const {
  auto it = fn_.begin(), end = fn_.end();
  for (; it != end; ++it) {
    if (&*it == bb) {
      ++it;
      return it == end ? nullptr : &*it;
    }
  }
  return nullptr;
}

void RegFuncEmitter::emitBranchTo(BasicBlock *bb, stvm_reg_opcode_t o,
                                  const Value *cond) {
  op(o);
  if (cond) r(regOf(cond));
  fixups_.emplace_back(buf_.reserveRel16(), bb);
}

// Sequential lowering of the parallel copy implied by a block's PHI nodes.
//
// Register copies overwrite as they go, so a cycle such as (a, b) := (b, a)
// has to be broken explicitly with the scratch register.
void RegFuncEmitter::emitPhiCopies(BasicBlock &from, BasicBlock *to) {
  if (to->phis().empty()) return;

  // A copy either moves another register, or materialises a value that is not
  // held in a register at all (a constant or a global) -- the latter has no
  // source dependency and can be emitted at any time.
  struct Copy {
    unsigned dst;
    bool fromReg;
    unsigned srcReg;
    const Value *srcVal;
  };

  std::vector<Copy> pending;
  for (PHINode &phi : to->phis()) {
    const Value *in = phi.getIncomingValueForBlock(&from);
    const unsigned dst = regOf(&phi);
    auto it = regs_.find(in);
    if (it != regs_.end()) {
      if (it->second == dst) continue;  // self-copy
      pending.push_back({dst, true, it->second, nullptr});
    } else {
      pending.push_back({dst, false, 0, in});
    }
  }

  auto isPendingSource = [&](unsigned reg) {
    for (const Copy &c : pending)
      if (c.fromReg && c.srcReg == reg) return true;
    return false;
  };

  while (!pending.empty()) {
    bool progress = false;
    for (size_t i = 0; i < pending.size();) {
      // Safe to write this destination once nothing still needs to read it.
      if (!isPendingSource(pending[i].dst)) {
        const Copy c = pending[i];
        if (c.fromReg) {
          op(STVM_ROP_MOV);
          r(c.dst);
          r(c.srcReg);
        } else {
          materializeInto(c.dst, c.srcVal);
        }
        pending.erase(pending.begin() + static_cast<long>(i));
        progress = true;
      } else {
        ++i;
      }
    }
    if (progress) continue;

    // No destination is writable: the remaining copies form a permutation
    // cycle. Park one value in the scratch register and point its readers at
    // the copy, which frees that destination on the next pass. The cycle then
    // unravels as a path, so scratch is always consumed before another cycle
    // can need it.
    const unsigned victim = pending.front().dst;
    op(STVM_ROP_MOV);
    r(scratch_);
    r(victim);
    for (Copy &c : pending)
      if (c.fromReg && c.srcReg == victim) c.srcReg = scratch_;
  }
}

void RegFuncEmitter::emitInst(Instruction &inst) {
  if (isa<PHINode>(inst)) return;  // materialised by predecessors

  if (auto *bo = dyn_cast<BinaryOperator>(&inst)) {
    stvm_reg_opcode_t o;
    switch (bo->getOpcode()) {
      case Instruction::Add:  o = STVM_ROP_ADD_I; break;
      case Instruction::Sub:  o = STVM_ROP_SUB_I; break;
      case Instruction::Mul:  o = STVM_ROP_MUL_I; break;
      case Instruction::SDiv: o = STVM_ROP_DIV_I; break;
      case Instruction::SRem: o = STVM_ROP_MOD_I; break;
      case Instruction::UDiv: o = STVM_ROP_DIV_U; break;
      case Instruction::URem: o = STVM_ROP_MOD_U; break;
      case Instruction::And:  o = STVM_ROP_AND;   break;
      case Instruction::Or:   o = STVM_ROP_OR;    break;
      case Instruction::Xor:  o = STVM_ROP_XOR;   break;
      case Instruction::Shl:  o = STVM_ROP_SHL;   break;
      case Instruction::LShr: o = STVM_ROP_SHR_U; break;
      case Instruction::AShr: o = STVM_ROP_SHR_S; break;
      case Instruction::FAdd: o = STVM_ROP_ADD_F; break;
      case Instruction::FSub: o = STVM_ROP_SUB_F; break;
      case Instruction::FMul: o = STVM_ROP_MUL_F; break;
      case Instruction::FDiv: o = STVM_ROP_DIV_F; break;
      default:
        fail(std::string("unsupported binary operator '") + bo->getOpcodeName() + "'");
        return;
    }
    op(o);
    r(regOf(&inst));
    r(regOf(bo->getOperand(0)));
    r(regOf(bo->getOperand(1)));
    // Narrow arithmetic can carry into the high bits; restore canonical form.
    if (const unsigned w = narrowWidth(bo->getType()); w > 1) {
      op(STVM_ROP_MASK);
      r(regOf(&inst));
      r(regOf(&inst));
      buf_.u8(static_cast<uint8_t>(w));
    }
    return;
  }

  if (auto *cmp = dyn_cast<ICmpInst>(&inst)) {
    stvm_reg_opcode_t o;
    switch (cmp->getPredicate()) {
      case CmpInst::ICMP_EQ:  o = STVM_ROP_EQ_I; break;
      case CmpInst::ICMP_NE:  o = STVM_ROP_NE_I; break;
      case CmpInst::ICMP_SLT: o = STVM_ROP_LT_S; break;
      case CmpInst::ICMP_SLE: o = STVM_ROP_LE_S; break;
      case CmpInst::ICMP_SGT: o = STVM_ROP_GT_S; break;
      case CmpInst::ICMP_SGE: o = STVM_ROP_GE_S; break;
      case CmpInst::ICMP_ULT: o = STVM_ROP_LT_U; break;
      case CmpInst::ICMP_ULE: o = STVM_ROP_LE_U; break;
      case CmpInst::ICMP_UGT: o = STVM_ROP_GT_U; break;
      case CmpInst::ICMP_UGE: o = STVM_ROP_GE_U; break;
      default: fail("unsupported integer comparison"); return;
    }
    // Narrow values are held zero-extended, so a signed compare has to widen
    // the sign bit out of both operands first.
    unsigned lhs = regOf(cmp->getOperand(0));
    unsigned rhs = regOf(cmp->getOperand(1));
    if (const unsigned w = narrowWidth(cmp->getOperand(0)->getType());
        w > 1 && isSignedPredicate(cmp->getPredicate())) {
      op(STVM_ROP_SEXTN); r(scratch_);  r(lhs); buf_.u8(static_cast<uint8_t>(w));
      op(STVM_ROP_SEXTN); r(scratch2_); r(rhs); buf_.u8(static_cast<uint8_t>(w));
      lhs = scratch_;
      rhs = scratch2_;
    }
    op(o);
    r(regOf(&inst));
    r(lhs);
    r(rhs);
    return;
  }

  if (auto *cmp = dyn_cast<FCmpInst>(&inst)) {
    stvm_reg_opcode_t o;
    switch (cmp->getPredicate()) {
      case CmpInst::FCMP_OEQ: o = STVM_ROP_EQ_F; break;
      case CmpInst::FCMP_ONE:
      case CmpInst::FCMP_UNE: o = STVM_ROP_NE_F; break;
      case CmpInst::FCMP_OLT: o = STVM_ROP_LT_F; break;
      case CmpInst::FCMP_OLE: o = STVM_ROP_LE_F; break;
      case CmpInst::FCMP_OGT: o = STVM_ROP_GT_F; break;
      case CmpInst::FCMP_OGE: o = STVM_ROP_GE_F; break;
      default: fail("unsupported float comparison"); return;
    }
    op(o);
    r(regOf(&inst));
    r(regOf(cmp->getOperand(0)));
    r(regOf(cmp->getOperand(1)));
    return;
  }

  if (auto *sel = dyn_cast<SelectInst>(&inst)) {
    op(STVM_ROP_SELECT);
    r(regOf(&inst));
    r(regOf(sel->getTrueValue()));
    r(regOf(sel->getFalseValue()));
    r(regOf(sel->getCondition()));
    return;
  }

  if (auto *ci = dyn_cast<CastInst>(&inst)) {
    // Width-carrying casts take an extra immediate, so they are emitted here
    // rather than falling through to the plain two-register form.
    auto widthOp = [&](stvm_reg_opcode_t o, unsigned w) {
      op(o);
      r(regOf(&inst));
      r(regOf(ci->getOperand(0)));
      buf_.u8(static_cast<uint8_t>(w));
    };
    stvm_reg_opcode_t o;
    switch (ci->getOpcode()) {
      case Instruction::SIToFP: o = STVM_ROP_I2F; break;
      case Instruction::FPToSI: o = STVM_ROP_F2I; break;
      case Instruction::UIToFP: o = STVM_ROP_U2F; break;
      case Instruction::FPToUI: o = STVM_ROP_F2U; break;
      case Instruction::BitCast: o = STVM_ROP_MOV; break;
      case Instruction::ZExt: {
        const unsigned sw = narrowWidth(ci->getSrcTy());
        if (sw == 1)      o = STVM_ROP_EXT_B;
        else if (sw)    { widthOp(STVM_ROP_MASK, sw); return; }
        else              o = STVM_ROP_MOV;
        break;
      }
      case Instruction::SExt: {
        const unsigned sw = narrowWidth(ci->getSrcTy());
        if (sw)         { widthOp(STVM_ROP_SEXTN, sw); return; }
        o = STVM_ROP_MOV;
        break;
      }
      case Instruction::Trunc: {
        const unsigned dw = narrowWidth(ci->getDestTy());
        if (dw == 1)      o = STVM_ROP_TRUNC_B;
        else if (dw)    { widthOp(STVM_ROP_MASK, dw); return; }
        else              o = STVM_ROP_MOV;
        break;
      }
      default:
        fail(std::string("unsupported cast '") + ci->getOpcodeName() + "'");
        return;
    }
    op(o);
    r(regOf(&inst));
    r(regOf(ci->getOperand(0)));
    return;
  }

  if (auto *load = dyn_cast<LoadInst>(&inst)) {
    const auto *gv = dyn_cast<GlobalVariable>(load->getPointerOperand());
    if (!gv) {
      fail("load from a non-global pointer survived mem2reg (arrays are not supported yet)");
      return;
    }
    auto it = globalIdx_.find(gv);
    if (it == globalIdx_.end()) {
      fail("load from unknown global '" + gv->getName().str() + "'");
      return;
    }
    op(STVM_ROP_GLD);
    r(regOf(&inst));
    buf_.u16(it->second);
    return;
  }

  if (auto *store = dyn_cast<StoreInst>(&inst)) {
    const auto *gv = dyn_cast<GlobalVariable>(store->getPointerOperand());
    if (!gv) {
      fail("store to a non-global pointer survived mem2reg (arrays are not supported yet)");
      return;
    }
    auto it = globalIdx_.find(gv);
    if (it == globalIdx_.end()) {
      fail("store to unknown global '" + gv->getName().str() + "'");
      return;
    }
    // The value must be in a register; constants get staged through scratch.
    const Value *v = store->getValueOperand();
    unsigned src;
    if (regs_.count(v)) {
      src = regs_[v];
    } else {
      materializeInto(scratch_, v);
      src = scratch_;
    }
    op(STVM_ROP_GST);
    r(src);
    buf_.u16(it->second);
    return;
  }

  if (auto *call = dyn_cast<CallInst>(&inst)) {
    Function *callee = call->getCalledFunction();
    if (!callee) {
      fail("indirect calls are not supported");
      return;
    }
    const StringRef name = callee->getName();

    // Runtime services become syscalls. All of them take or return exactly one
    // word, carried in a single register.
    auto syscall = [&](stvm_syscall_t num, unsigned reg) {
      op(STVM_ROP_SYSCALL);
      buf_.u8(static_cast<uint8_t>(num));
      r(reg);
    };
    auto argReg = [&](unsigned i) {
      const Value *a = call->getArgOperand(i);
      if (regs_.count(a)) return regs_[a];
      materializeInto(scratch_, a);
      return scratch_;
    };

    if (name == "st.print_int")    { syscall(STVM_SYS_PRINT_INT,  argReg(0)); return; }
    if (name == "st.print_real")   { syscall(STVM_SYS_PRINT_REAL, argReg(0)); return; }
    if (name == "st.print_bool")   { syscall(STVM_SYS_PRINT_BOOL, argReg(0)); return; }
    if (name == "st.ticks_ms")     { syscall(STVM_SYS_TICKS_MS, regOf(&inst)); return; }
    if (name == "st.power_made")   { syscall(STVM_SYS_POWER_MADE, regOf(&inst)); return; }
    if (name == "st.power_used")   { syscall(STVM_SYS_POWER_USED, regOf(&inst)); return; }

    auto syscall1Ret = [&](stvm_syscall_t num) {
      unsigned dst = regOf(&inst);
      materializeInto(dst, call->getArgOperand(0));
      syscall(num, dst);
    };
    if (name == "st.turbine_flow") { syscall1Ret(STVM_SYS_TURBINE_FLOW); return; }
    if (name == "st.turbine_head") { syscall1Ret(STVM_SYS_TURBINE_HEAD); return; }
    if (name == "st.gate_open")    { syscall1Ret(STVM_SYS_GATE_OPEN); return; }
    if (name == "st.tank_level")   { syscall1Ret(STVM_SYS_TANK_LEVEL); return; }
    if (name == "st.water_depth")  { syscall1Ret(STVM_SYS_WATER_DEPTH); return; }

    auto syscall2 = [&](stvm_syscall_t num) {
      unsigned a0 = argReg(0);
      const Value *v1 = call->getArgOperand(1);
      unsigned a1;
      if (regs_.count(v1)) {
        a1 = regs_[v1];
      } else {
        materializeInto(scratch2_, v1);
        a1 = scratch2_;
      }
      op(STVM_ROP_SYSCALL2);
      buf_.u8(static_cast<uint8_t>(num));
      r(a0);
      r(a1);
    };
    if (name == "st.set_gate")     { syscall2(STVM_SYS_SET_GATE); return; }
    if (name == "st.set_turbine")  { syscall2(STVM_SYS_SET_TURBINE); return; }
    if (name == "st.set_pump")     { syscall2(STVM_SYS_SET_PUMP); return; }
    if (name == "st.publish_real") { syscall2(STVM_SYS_PUBLISH_REAL); return; }
    if (name == "st.publish_bool") { syscall2(STVM_SYS_PUBLISH_BOOL); return; }

    if (callee->isIntrinsic()) {
      switch (callee->getIntrinsicID()) {
        case Intrinsic::abs: {
          // dst = (x < 0) ? -x : x
          unsigned x = regOf(call->getArgOperand(0));
          unsigned dst = regOf(&inst);
          op(STVM_ROP_NEG_I); r(scratch_); r(x);
          op(STVM_ROP_LDI8);  r(dst); buf_.u8(0);
          op(STVM_ROP_LT_S);  r(dst); r(x); r(dst);
          op(STVM_ROP_SELECT); r(dst); r(scratch_); r(x); r(dst);
          return;
        }
        case Intrinsic::smin:
        case Intrinsic::smax: {
          unsigned a = regOf(call->getArgOperand(0));
          unsigned b = regOf(call->getArgOperand(1));
          unsigned dst = regOf(&inst);
          op(callee->getIntrinsicID() == Intrinsic::smin ? STVM_ROP_LT_S
                                                         : STVM_ROP_GT_S);
          r(scratch_); r(a); r(b);
          op(STVM_ROP_SELECT); r(dst); r(a); r(b); r(scratch_);
          return;
        }
        case Intrinsic::minnum:
        case Intrinsic::maxnum: {
          unsigned a = regOf(call->getArgOperand(0));
          unsigned b = regOf(call->getArgOperand(1));
          unsigned dst = regOf(&inst);
          op(callee->getIntrinsicID() == Intrinsic::minnum ? STVM_ROP_LT_F
                                                           : STVM_ROP_GT_F);
          r(scratch_); r(a); r(b);
          op(STVM_ROP_SELECT); r(dst); r(a); r(b); r(scratch_);
          return;
        }
        case Intrinsic::fabs: {
          unsigned x = regOf(call->getArgOperand(0));
          unsigned dst = regOf(&inst);
          op(STVM_ROP_NEG_F); r(scratch_); r(x);
          op(STVM_ROP_LDF);   r(dst); buf_.f32(0.0f);
          op(STVM_ROP_LT_F);  r(dst); r(x); r(dst);
          op(STVM_ROP_SELECT); r(dst); r(scratch_); r(x); r(dst);
          return;
        }
        case Intrinsic::lifetime_start:
        case Intrinsic::lifetime_end:
        case Intrinsic::dbg_declare:
        case Intrinsic::dbg_value:
          return;
        default:
          fail("unsupported intrinsic '" + name.str() + "'");
          return;
      }
    }

    auto it = funcIdx_.find(callee);
    if (it == funcIdx_.end()) {
      fail("call to undefined function '" + name.str() + "'");
      return;
    }
    // Gather arguments into the shared contiguous block.
    for (unsigned i = 0; i < call->arg_size(); ++i)
      materializeInto(argBase_ + i, call->getArgOperand(i));

    op(STVM_ROP_CALL);
    r(inst.getType()->isVoidTy() ? 0 : regOf(&inst));
    buf_.u16(it->second);
    r(argBase_);
    return;
  }

  if (auto *br = dyn_cast<BranchInst>(&inst)) {
    BasicBlock *parent = br->getParent();
    const BasicBlock *fallthrough = nextInLayout(parent);

    if (br->isUnconditional()) {
      emitPhiCopies(*parent, br->getSuccessor(0));
      if (br->getSuccessor(0) != fallthrough)
        emitBranchTo(br->getSuccessor(0), STVM_ROP_JMP, nullptr);
    } else {
      // BreakCriticalEdges guarantees no phi copies are needed on these edges.
      if (br->getSuccessor(0) == fallthrough) {
        emitBranchTo(br->getSuccessor(1), STVM_ROP_JZ, br->getCondition());
      } else if (br->getSuccessor(1) == fallthrough) {
        emitBranchTo(br->getSuccessor(0), STVM_ROP_JNZ, br->getCondition());
      } else {
        emitBranchTo(br->getSuccessor(1), STVM_ROP_JZ, br->getCondition());
        emitBranchTo(br->getSuccessor(0), STVM_ROP_JMP, nullptr);
      }
    }
    return;
  }

  if (auto *ret = dyn_cast<ReturnInst>(&inst)) {
    if (Value *rv = ret->getReturnValue()) {
      unsigned src;
      if (regs_.count(rv)) {
        src = regs_[rv];
      } else {
        materializeInto(scratch_, rv);
        src = scratch_;
      }
      op(STVM_ROP_RET_V);
      r(src);
    } else {
      op(STVM_ROP_RET);
    }
    return;
  }

  if (auto *sw = dyn_cast<SwitchInst>(&inst)) {
    unsigned cond = regOf(sw->getCondition());
    for (auto c : sw->cases()) {
      materializeInto(scratch_, c.getCaseValue());
      op(STVM_ROP_EQ_I);
      r(scratch_); r(cond); r(scratch_);
      op(STVM_ROP_JNZ);
      r(scratch_);
      fixups_.emplace_back(buf_.reserveRel16(), c.getCaseSuccessor());
    }
    if (sw->getDefaultDest() != nextInLayout(sw->getParent()))
      emitBranchTo(sw->getDefaultDest(), STVM_ROP_JMP, nullptr);
    return;
  }

  if (isa<UnreachableInst>(&inst)) {
    op(STVM_ROP_HALT);
    return;
  }

  if (isa<AllocaInst>(&inst)) {
    fail("an alloca survived mem2reg (arrays / VAR_IN_OUT are not supported yet)");
    return;
  }

  std::string s;
  raw_string_ostream os(s);
  inst.print(os);
  fail("unsupported instruction:" + s);
}

void RegFuncEmitter::emitBlock(BasicBlock &bb) {
  blockOffset_[&bb] = buf_.size();
  if (&bb == &fn_.getEntryBlock()) emitConstPool();
  for (Instruction &inst : bb) {
    emitInst(inst);
    if (failed_) return;
  }
}

bool RegFuncEmitter::run() {
  if (!assignRegs()) return false;

  for (BasicBlock &bb : fn_) {
    emitBlock(bb);
    if (failed_) return false;
  }

  for (auto &[site, target] : fixups_) {
    auto it = blockOffset_.find(target);
    if (it == blockOffset_.end()) {
      fail("branch to a block that was never emitted");
      return false;
    }
    if (!buf_.patchRel16(site, it->second)) {
      fail("branch offset out of range in '" + fn_.getName().str() + "'");
      return false;
    }
  }
  return !failed_;
}


std::string sourceNameOf(const Function &f) {
  if (f.hasFnAttribute("st.source-name"))
    return f.getFnAttribute("st.source-name").getValueAsString().str();
  return f.getName().str();
}

}  // namespace

bool emitBytecode(Module &m, std::vector<uint8_t> &out, Diagnostics &diags) {
  std::vector<Function *> funcs;
  std::unordered_map<const Function *, uint16_t> funcIdx;
  uint16_t entry = 0;
  bool haveEntry = false;

  for (Function &f : m) {
    if (f.isDeclaration()) continue;
    funcIdx[&f] = static_cast<uint16_t>(funcs.size());
    if (f.hasFnAttribute("st.entry")) {
      entry = static_cast<uint16_t>(funcs.size());
      haveEntry = true;
    }
    funcs.push_back(&f);
  }
  if (!haveEntry) {
    diags.error(Loc{0, 0}, "register emitter: module has no entry PROGRAM");
    return false;
  }

  std::unordered_map<const GlobalVariable *, uint16_t> globalIdx;
  std::vector<uint32_t> globalInit;
  for (GlobalVariable &gv : m.globals()) {
    globalIdx[&gv] = static_cast<uint16_t>(globalInit.size());
    uint32_t bits = 0;
    if (const Constant *c = gv.hasInitializer() ? gv.getInitializer() : nullptr) {
      if (const auto *ci = dyn_cast<ConstantInt>(c))
        bits = static_cast<uint32_t>(ci->getSExtValue());
      else if (const auto *cf = dyn_cast<ConstantFP>(c)) {
        float f = cf->getValueAPF().convertToFloat();
        std::memcpy(&bits, &f, sizeof bits);
      }
    }
    globalInit.push_back(bits);
  }

  std::vector<std::vector<uint8_t>> bodies;
  std::vector<stvm_func_entry_t> table;

  for (Function *f : funcs) {
    RegFuncEmitter fe(*f, funcIdx, globalIdx, diags);
    if (!fe.run()) return false;

    stvm_func_entry_t ent{};
    ent.num_params = static_cast<uint8_t>(f->arg_size());
    ent.num_locals = static_cast<uint8_t>(fe.numRegs());
    ent.returns_value = f->getReturnType()->isVoidTy() ? 0 : 1;
    ent.name_hash = stvm_hash_name(sourceNameOf(*f).c_str());
    table.push_back(ent);
    bodies.push_back(fe.code());
  }

  uint32_t offset = 0;
  for (size_t i = 0; i < bodies.size(); ++i) {
    table[i].code_offset = offset;
    table[i].code_size = static_cast<uint32_t>(bodies[i].size());
    offset += table[i].code_size;
  }

  writeModuleImage(out, entry, table, bodies, globalInit,
                   collectTags(m, globalIdx));
  return true;
}

bool disassemble(const std::vector<uint8_t> &image, std::string &out) {
  auto rdU16 = [&](size_t o) {
    return static_cast<uint16_t>(image[o] | (image[o + 1] << 8));
  };
  auto rdU32 = [&](size_t o) {
    return static_cast<uint32_t>(image[o]) | (static_cast<uint32_t>(image[o + 1]) << 8) |
           (static_cast<uint32_t>(image[o + 2]) << 16) |
           (static_cast<uint32_t>(image[o + 3]) << 24);
  };

  if (image.size() < sizeof(stvm_header_t)) return false;
  if (rdU32(0) != STVM_MAGIC) return false;

  const uint16_t flags = rdU16(6);
  if ((flags & STVM_FLAG_REGISTER) == 0) return false;
  const uint16_t numFuncs = rdU16(8);
  const uint16_t numGlobals = rdU16(10);
  const uint16_t entryFunc = rdU16(12);
  const uint32_t codeSize = rdU32(16);

  char buf[256];
  std::snprintf(buf, sizeof buf,
                "; stvm module (register ISA): %u function(s), %u global(s), %u code bytes\n"
                "; entry = func %u\n\n",
                numFuncs, numGlobals, codeSize, entryFunc);
  out += buf;

  const uint16_t numTags = rdU16(14);
  const size_t tableOff = sizeof(stvm_header_t);
  const size_t tagsOff = tableOff + static_cast<size_t>(numFuncs) * sizeof(stvm_func_entry_t);
  const size_t codeOff = tagsOff + static_cast<size_t>(numTags) * sizeof(stvm_tag_t);
  const size_t globalsOff = codeOff + codeSize;
  const size_t stringsOff = globalsOff + static_cast<size_t>(numGlobals) * 4;

  if (numTags) {
    out += "external tags:\n";
    for (uint16_t t = 0; t < numTags; ++t) {
      const size_t e = tagsOff + static_cast<size_t>(t) * sizeof(stvm_tag_t);
      std::snprintf(buf, sizeof buf, "  g%-3u/g%-3u  %s\n", rdU16(e + 12), rdU16(e + 14),
                    reinterpret_cast<const char *>(image.data()) + stringsOff + rdU32(e));
      out += buf;
    }
    out += "\n";
  }

  if (numGlobals) {
    out += "globals:\n";
    for (uint16_t g = 0; g < numGlobals; ++g) {
      uint32_t bits = rdU32(globalsOff + g * 4u);
      float f;
      std::memcpy(&f, &bits, sizeof f);
      std::snprintf(buf, sizeof buf, "  g%-3u = 0x%08x  (int %d, real %g)\n", g, bits,
                    static_cast<int32_t>(bits), static_cast<double>(f));
      out += buf;
    }
    out += "\n";
  }

  for (uint16_t i = 0; i < numFuncs; ++i) {
    const size_t e = tableOff + static_cast<size_t>(i) * 16;
    const uint32_t off = rdU32(e);
    const uint32_t size = rdU32(e + 4);
    const uint8_t nparams = image[e + 8];
    const uint8_t nlocals = image[e + 9];
    const uint8_t retsval = image[e + 10];

    std::snprintf(buf, sizeof buf,
                  "func %u:%s  params=%u regs=%u returns=%s  (%u bytes)\n", i,
                  i == entryFunc ? " [entry]" : "", nparams,
                  nlocals, retsval ? "yes" : "no", size);
    out += buf;

    size_t pc = 0;
    while (pc < size) {
      const size_t abs = codeOff + off + pc;
      if (abs >= image.size()) break;
      const uint8_t op = image[abs];
      const stvm_reg_fmt_t fmt = stvm_reg_op_fmt(op);
      const int operandBytes = stvm_reg_fmt_size(fmt);

      std::snprintf(buf, sizeof buf, "  %5zu  %-8s", pc, stvm_reg_op_name(op));
      out += buf;

      auto reg = [&](int k) {
        std::snprintf(buf, sizeof buf, "%sr%u", k ? ", " : " ", image[abs + 1 + k]);
        out += buf;
      };
      switch (fmt) {
        case STVM_RF_NONE: break;
        case STVM_RF_R:    reg(0); break;
        case STVM_RF_RR:   reg(0); reg(1); break;
        case STVM_RF_RRR:  reg(0); reg(1); reg(2); break;
        case STVM_RF_RRRR: reg(0); reg(1); reg(2); reg(3); break;
        case STVM_RF_R_I8:
          reg(0);
          std::snprintf(buf, sizeof buf, ", %d", static_cast<int8_t>(image[abs + 2]));
          out += buf;
          break;
        case STVM_RF_R_I32:
          reg(0);
          std::snprintf(buf, sizeof buf, ", %d", static_cast<int32_t>(rdU32(abs + 2)));
          out += buf;
          break;
        case STVM_RF_R_F32: {
          reg(0);
          uint32_t bits = rdU32(abs + 2);
          float f;
          std::memcpy(&f, &bits, sizeof f);
          std::snprintf(buf, sizeof buf, ", %g", static_cast<double>(f));
          out += buf;
          break;
        }
        case STVM_RF_RR_U8:
          reg(0);
          reg(1);
          std::snprintf(buf, sizeof buf, ", %u", image[abs + 3]);
          out += buf;
          break;
        case STVM_RF_R_U16:
          reg(0);
          std::snprintf(buf, sizeof buf, ", g%u", rdU16(abs + 2));
          out += buf;
          break;
        case STVM_RF_REL16: {
          const int16_t rel = static_cast<int16_t>(rdU16(abs + 1));
          std::snprintf(buf, sizeof buf, " %+d   -> %zu", rel,
                        static_cast<size_t>(static_cast<long long>(pc) + 3 + rel));
          out += buf;
          break;
        }
        case STVM_RF_R_REL16: {
          reg(0);
          const int16_t rel = static_cast<int16_t>(rdU16(abs + 2));
          std::snprintf(buf, sizeof buf, ", %+d   -> %zu", rel,
                        static_cast<size_t>(static_cast<long long>(pc) + 4 + rel));
          out += buf;
          break;
        }
        case STVM_RF_CALL:
          reg(0);
          std::snprintf(buf, sizeof buf, ", func %u, args@r%u", rdU16(abs + 2),
                        image[abs + 4]);
          out += buf;
          break;
        case STVM_RF_SYS:
          std::snprintf(buf, sizeof buf, " %u, r%u", image[abs + 1], image[abs + 2]);
          out += buf;
          break;
        case STVM_RF_SYS2:
          std::snprintf(buf, sizeof buf, " %u, r%u, r%u", image[abs + 1], image[abs + 2],
                        image[abs + 3]);
          out += buf;
          break;
      }
      out += "\n";
      if (operandBytes < 0) break;
      pc += 1 + static_cast<size_t>(operandBytes);
    }
    out += "\n";
  }
  return true;
}

}  // namespace st
