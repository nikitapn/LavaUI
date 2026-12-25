#include "st/IRGen.h"

#include <unordered_map>
#include <vector>

#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Scalar/SimplifyCFG.h"
#include "llvm/Transforms/Utils/BreakCriticalEdges.h"
#include "llvm/Transforms/Utils/Mem2Reg.h"

#include "stvm/bytecode.h"   // OPC UA quality constants, shared with the VM

using namespace llvm;

namespace st {

namespace {

// A value and, when it is QUALIFIED, the OPC UA StatusCode travelling with it.
// `qual == nullptr` means the value is unqualified (statically Good), which
// keeps every unqualified code path byte-identical to the pre-quality compiler.
struct QValue {
  Value *val = nullptr;
  Value *qual = nullptr;

  static QValue plain(Value *v) { return {v, nullptr}; }
};

class IRGenerator {
 public:
  IRGenerator(const Unit &unit, const SemaResult &sema, LLVMContext &ctx,
              const std::string &name, Diagnostics &diags)
      : unit_(unit), sema_(sema), ctx_(ctx), diags_(diags),
        module_(std::make_unique<Module>(name, ctx)), builder_(ctx) {}

  std::unique_ptr<Module> run();

 private:
  const Unit &unit_;
  const SemaResult &sema_;
  LLVMContext &ctx_;
  Diagnostics &diags_;
  std::unique_ptr<Module> module_;
  IRBuilder<> builder_;

  // Per-routine state.
  Function *curFn_ = nullptr;
  const Routine *curRoutine_ = nullptr;
  AllocaInst *retSlot_ = nullptr;      // FUNCTION return value, assigned via its own name
  AllocaInst *retQualSlot_ = nullptr;  // ... and its StatusCode, for QUALIFIED returns
  BasicBlock *retBlock_ = nullptr;
  std::unordered_map<std::string, Value *> namedValues_;   // canonical name -> alloca
  std::unordered_map<std::string, Value *> namedQuality_;  // ... and its StatusCode slot
  // Innermost loop's exit block, for EXIT.
  std::vector<BasicBlock *> loopExits_;
  unsigned holdLastSeq_ = 0;  // one hidden retention global per HOLD_LAST site

  llvm::Type *llvmType(st::Type t);
  QValue codegenExpr(const Expr &e);
  void codegenStmt(const Stmt &s);
  void codegenBody(const StmtList &body);
  void codegenRoutine(const Routine &r);
  QValue codegenCall(const Expr &e);
  QValue codegenBuiltin(const Expr &e, Builtin b);
  Value *lookupVar(const std::string &name);
  Value *lookupQuality(const std::string &name);

  // --- quality helpers ---
  // A null `qual` means statically Good, so unqualified code generates exactly
  // the same IR it did before quality existed.
  Value *goodConst() { return ConstantInt::get(llvm::Type::getInt32Ty(ctx_), STVM_Q_GOOD); }
  Value *qualityOrGood(const QValue &q) { return q.qual ? q.qual : goodConst(); }
  Value *severityOf(Value *q);
  Value *isGoodQ(Value *q);          // null q -> constant true
  Value *worstQuality(Value *a, Value *b);
  QValue codegenShortCircuit(const Expr &e);

  // Emits `br` only when the current block does not already end in a terminator
  // (a RETURN inside an IF arm leaves the block closed).
  void brIfOpen(BasicBlock *dest);
  bool blockOpen() const {
    return builder_.GetInsertBlock() && !builder_.GetInsertBlock()->getTerminator();
  }

  AllocaInst *entryAlloca(Function *fn, llvm::Type *ty, const std::string &name);

  // The runtime's print/tick services are declared here and lowered to
  // SYSCALL by the bytecode emitter (see RegBytecodeEmitter.cpp).
  FunctionCallee runtimeFn(const char *name, llvm::Type *ret,
                           ArrayRef<llvm::Type *> params);
};

llvm::Type *IRGenerator::llvmType(st::Type t) {
  switch (t) {
    case st::Type::Void: return llvm::Type::getVoidTy(ctx_);
    case st::Type::Bool: return llvm::Type::getInt1Ty(ctx_);
    case st::Type::Int:  return llvm::Type::getInt32Ty(ctx_);
    case st::Type::Real: return llvm::Type::getFloatTy(ctx_);
  }
  return llvm::Type::getVoidTy(ctx_);
}

AllocaInst *IRGenerator::entryAlloca(Function *fn, llvm::Type *ty,
                                     const std::string &name) {
  // All allocas go in the entry block so mem2reg can promote them.
  IRBuilder<> tmp(&fn->getEntryBlock(), fn->getEntryBlock().begin());
  return tmp.CreateAlloca(ty, nullptr, name);
}

FunctionCallee IRGenerator::runtimeFn(const char *name, llvm::Type *ret,
                                      ArrayRef<llvm::Type *> params) {
  return module_->getOrInsertFunction(name, FunctionType::get(ret, params, false));
}

Value *IRGenerator::lookupVar(const std::string &name) {
  auto it = namedValues_.find(canonical(name));
  if (it != namedValues_.end()) return it->second;
  if (GlobalVariable *gv = module_->getNamedGlobal(canonical(name))) return gv;
  return nullptr;
}

Value *IRGenerator::lookupQuality(const std::string &name) {
  auto it = namedQuality_.find(canonical(name));
  if (it != namedQuality_.end()) return it->second;
  if (GlobalVariable *gv = module_->getNamedGlobal(canonical(name) + ".Q")) return gv;
  return nullptr;
}

Value *IRGenerator::severityOf(Value *q) {
  return builder_.CreateAnd(
      q, ConstantInt::get(llvm::Type::getInt32Ty(ctx_), STVM_Q_SEVERITY_MASK), "sev");
}

Value *IRGenerator::isGoodQ(Value *q) {
  if (!q) return ConstantInt::getTrue(ctx_);  // unqualified is always Good
  return builder_.CreateICmpEQ(
      severityOf(q), ConstantInt::get(llvm::Type::getInt32Ty(ctx_), STVM_Q_GOOD), "isgood");
}

// The propagation join: higher severity wins; ties keep `a` so a specific
// sub-code survives in preference to a bare severity. Mirrors stvm_q_worst().
Value *IRGenerator::worstQuality(Value *a, Value *b) {
  if (!a) return b;
  if (!b) return a;
  Value *sa = severityOf(a);
  Value *sb = severityOf(b);
  return builder_.CreateSelect(builder_.CreateICmpUGT(sb, sa, "worse"), b, a, "qworst");
}

void IRGenerator::brIfOpen(BasicBlock *dest) {
  if (blockOpen()) builder_.CreateBr(dest);
}

// ---------------------------------------------------------------------------
// Expressions
// ---------------------------------------------------------------------------

// AND/OR on qualified BOOLs. The short-circuit rule is what keeps quality
// usable in practice: a definitely-FALSE operand of AND (or definitely-TRUE of
// OR) determines the result on its own, so the result is Good even when the
// other operand is Bad. Without this, one dead comms link degrades every
// interlock that mentions it.
//
// Note this evaluates the right operand in one case plain short-circuiting
// would not: when the left operand is FALSE but its quality is Bad, we cannot
// trust the FALSE, so the right operand still has to be examined.
QValue IRGenerator::codegenShortCircuit(const Expr &e) {
  const bool isAnd = e.bop == BinOp::And;
  llvm::Type *i1 = llvm::Type::getInt1Ty(ctx_);
  llvm::Type *i32 = llvm::Type::getInt32Ty(ctx_);

  QValue a = codegenExpr(*e.lhs);
  Value *aQual = qualityOrGood(a);

  // "definite": known Good and already deciding the result.
  Value *aDecides = builder_.CreateAnd(
      isGoodQ(a.qual), isAnd ? builder_.CreateNot(a.val, "nota") : a.val, "adecides");

  BasicBlock *entry = builder_.GetInsertBlock();
  BasicBlock *rhsBB = BasicBlock::Create(ctx_, isAnd ? "and.rhs" : "or.rhs", curFn_);
  BasicBlock *contBB = BasicBlock::Create(ctx_, isAnd ? "and.end" : "or.end", curFn_);
  builder_.CreateCondBr(aDecides, contBB, rhsBB);

  builder_.SetInsertPoint(rhsBB);
  QValue b = codegenExpr(*e.rhs);
  Value *bQual = qualityOrGood(b);
  Value *bDecides = builder_.CreateAnd(
      isGoodQ(b.qual), isAnd ? builder_.CreateNot(b.val, "notb") : b.val, "bdecides");

  Value *rawVal = isAnd ? builder_.CreateAnd(a.val, b.val, "and")
                        : builder_.CreateOr(a.val, b.val, "or");
  // When b decides, rawVal already holds the decided value; only the quality
  // needs overriding.
  Value *rhsQual = builder_.CreateSelect(bDecides, ConstantInt::get(i32, STVM_Q_GOOD),
                                         worstQuality(aQual, bQual), "qsc");
  BasicBlock *rhsEnd = builder_.GetInsertBlock();
  builder_.CreateBr(contBB);

  builder_.SetInsertPoint(contBB);
  PHINode *val = builder_.CreatePHI(i1, 2, isAnd ? "and" : "or");
  val->addIncoming(ConstantInt::get(i1, isAnd ? 0 : 1), entry);
  val->addIncoming(rawVal, rhsEnd);

  PHINode *qual = builder_.CreatePHI(i32, 2, "q");
  qual->addIncoming(ConstantInt::get(i32, STVM_Q_GOOD), entry);
  qual->addIncoming(rhsQual, rhsEnd);

  return {val, qual};
}

QValue IRGenerator::codegenExpr(const Expr &e) {
  switch (e.kind) {
    case Expr::Kind::IntLit:
      return QValue::plain(ConstantInt::get(llvm::Type::getInt32Ty(ctx_),
                                            static_cast<uint64_t>(e.ival),
                                            /*isSigned=*/true));
    case Expr::Kind::RealLit:
      return QValue::plain(ConstantFP::get(llvm::Type::getFloatTy(ctx_), e.fval));
    case Expr::Kind::BoolLit:
      return QValue::plain(ConstantInt::get(llvm::Type::getInt1Ty(ctx_), e.bval ? 1 : 0));

    case Expr::Kind::StrLit:
      diags_.error(e.loc, "internal: string literal reached codegen");
      return QValue::plain(Constant::getNullValue(llvmType(e.type)));

    case Expr::Kind::VarRef: {
      Value *slot = lookupVar(e.name);
      if (!slot) {
        diags_.error(e.loc, "internal: unresolved variable '" + e.name + "'");
        return QValue::plain(Constant::getNullValue(llvmType(e.type)));
      }
      Value *v = builder_.CreateLoad(llvmType(e.type), slot, e.name);
      if (!e.qualified) return QValue::plain(v);

      Value *qslot = lookupQuality(e.name);
      if (!qslot) {
        diags_.error(e.loc, "internal: '" + e.name + "' has no quality slot");
        return QValue::plain(v);
      }
      Value *q = builder_.CreateLoad(llvm::Type::getInt32Ty(ctx_), qslot, e.name + ".q");
      return {v, q};
    }

    case Expr::Kind::Cast: {
      QValue v = codegenExpr(*e.lhs);
      if (e.lhs->type == st::Type::Int && e.type == st::Type::Real)
        v.val = builder_.CreateSIToFP(v.val, llvm::Type::getFloatTy(ctx_), "conv");
      return v;  // a widening conversion never alters the StatusCode
    }

    case Expr::Kind::Unary: {
      QValue v = codegenExpr(*e.lhs);
      if (e.uop == UnOp::Neg)
        v.val = e.type == st::Type::Real ? builder_.CreateFNeg(v.val, "neg")
                                         : builder_.CreateNeg(v.val, "neg");
      else
        v.val = builder_.CreateNot(v.val, "not");
      return v;
    }

    case Expr::Kind::Binary: {
      // Short-circuit AND/OR on BOOL, with the quality rule above.
      if ((e.bop == BinOp::And || e.bop == BinOp::Or) && e.type == st::Type::Bool) {
        if (!e.qualified) {
          // Unqualified: emit exactly the IR the pre-quality compiler did.
          const bool isAnd = e.bop == BinOp::And;
          Value *lhs = codegenExpr(*e.lhs).val;
          BasicBlock *entry = builder_.GetInsertBlock();
          BasicBlock *rhsBB = BasicBlock::Create(ctx_, isAnd ? "and.rhs" : "or.rhs", curFn_);
          BasicBlock *contBB = BasicBlock::Create(ctx_, isAnd ? "and.end" : "or.end", curFn_);
          if (isAnd) builder_.CreateCondBr(lhs, rhsBB, contBB);
          else       builder_.CreateCondBr(lhs, contBB, rhsBB);

          builder_.SetInsertPoint(rhsBB);
          Value *rhs = codegenExpr(*e.rhs).val;
          BasicBlock *rhsEnd = builder_.GetInsertBlock();
          builder_.CreateBr(contBB);

          builder_.SetInsertPoint(contBB);
          PHINode *phi = builder_.CreatePHI(llvm::Type::getInt1Ty(ctx_), 2,
                                            isAnd ? "and" : "or");
          phi->addIncoming(ConstantInt::get(llvm::Type::getInt1Ty(ctx_), isAnd ? 0 : 1),
                           entry);
          phi->addIncoming(rhs, rhsEnd);
          return QValue::plain(phi);
        }
        return codegenShortCircuit(e);
      }

      QValue l = codegenExpr(*e.lhs);
      QValue r = codegenExpr(*e.rhs);
      const bool isReal = e.lhs->type == st::Type::Real;
      Value *a = l.val, *b = r.val;
      Value *out = nullptr;

      switch (e.bop) {
        case BinOp::Add: out = isReal ? builder_.CreateFAdd(a, b, "add")
                                      : builder_.CreateAdd(a, b, "add"); break;
        case BinOp::Sub: out = isReal ? builder_.CreateFSub(a, b, "sub")
                                      : builder_.CreateSub(a, b, "sub"); break;
        case BinOp::Mul: out = isReal ? builder_.CreateFMul(a, b, "mul")
                                      : builder_.CreateMul(a, b, "mul"); break;
        case BinOp::Div: out = isReal ? builder_.CreateFDiv(a, b, "div")
                                      : builder_.CreateSDiv(a, b, "div"); break;
        case BinOp::Mod: out = builder_.CreateSRem(a, b, "mod"); break;
        case BinOp::And: out = builder_.CreateAnd(a, b, "and"); break;
        case BinOp::Or:  out = builder_.CreateOr(a, b, "or"); break;
        case BinOp::Xor: out = builder_.CreateXor(a, b, "xor"); break;
        case BinOp::Eq:  out = isReal ? builder_.CreateFCmpOEQ(a, b, "eq")
                                      : builder_.CreateICmpEQ(a, b, "eq"); break;
        case BinOp::Ne:  out = isReal ? builder_.CreateFCmpONE(a, b, "ne")
                                      : builder_.CreateICmpNE(a, b, "ne"); break;
        case BinOp::Lt:  out = isReal ? builder_.CreateFCmpOLT(a, b, "lt")
                                      : builder_.CreateICmpSLT(a, b, "lt"); break;
        case BinOp::Le:  out = isReal ? builder_.CreateFCmpOLE(a, b, "le")
                                      : builder_.CreateICmpSLE(a, b, "le"); break;
        case BinOp::Gt:  out = isReal ? builder_.CreateFCmpOGT(a, b, "gt")
                                      : builder_.CreateICmpSGT(a, b, "gt"); break;
        case BinOp::Ge:  out = isReal ? builder_.CreateFCmpOGE(a, b, "ge")
                                      : builder_.CreateICmpSGE(a, b, "ge"); break;
      }
      // No shortcut exists for arithmetic or comparison: worst quality wins.
      return {out, e.qualified ? worstQuality(l.qual, r.qual) : nullptr};
    }

    case Expr::Kind::Call:
      return codegenCall(e);
  }
  return QValue::plain(nullptr);
}

QValue IRGenerator::codegenBuiltin(const Expr &e, Builtin b) {
  llvm::Type *i32 = llvm::Type::getInt32Ty(ctx_);
  llvm::Type *i1 = llvm::Type::getInt1Ty(ctx_);
  llvm::Type *f32 = llvm::Type::getFloatTy(ctx_);
  llvm::Type *voidTy = llvm::Type::getVoidTy(ctx_);

  switch (b) {
    // ---- quality inspection and discharge ----
    case Builtin::IsGood:
      return QValue::plain(isGoodQ(codegenExpr(*e.args[0]).qual));
    case Builtin::IsBad: {
      Value *q = qualityOrGood(codegenExpr(*e.args[0]));
      return QValue::plain(builder_.CreateICmpEQ(
          severityOf(q), ConstantInt::get(i32, STVM_Q_BAD), "isbad"));
    }
    case Builtin::IsUncertain: {
      Value *q = qualityOrGood(codegenExpr(*e.args[0]));
      return QValue::plain(builder_.CreateICmpEQ(
          severityOf(q), ConstantInt::get(i32, STVM_Q_UNCERTAIN), "isunc"));
    }
    case Builtin::QualityOf:
      return QValue::plain(qualityOrGood(codegenExpr(*e.args[0])));

    case Builtin::ValueOr: {
      QValue v = codegenExpr(*e.args[0]);
      Value *fallback = codegenExpr(*e.args[1]).val;
      return QValue::plain(
          builder_.CreateSelect(isGoodQ(v.qual), v.val, fallback, "valueor"));
    }

    case Builtin::HoldLast: {
      // Freezes the last Good value in a hidden global. Globals survive across
      // scans, which is exactly the retention semantics this needs; one is
      // allocated per call site so two HOLD_LASTs never share state.
      QValue v = codegenExpr(*e.args[0]);
      llvm::Type *ty = llvmType(e.type);
      auto *held = new GlobalVariable(*module_, ty, /*isConstant=*/false,
                                      GlobalValue::InternalLinkage,
                                      Constant::getNullValue(ty),
                                      ".hold_last." + std::to_string(holdLastSeq_++));
      Value *prev = builder_.CreateLoad(ty, held, "held");
      Value *next = builder_.CreateSelect(isGoodQ(v.qual), v.val, prev, "hold");
      builder_.CreateStore(next, held);
      return QValue::plain(next);
    }

    case Builtin::WithQuality: {
      Value *v = codegenExpr(*e.args[0]).val;
      Value *q = codegenExpr(*e.args[1]).val;
      return {v, q};
    }

    case Builtin::PrintInt: {
      Value *v = codegenExpr(*e.args[0]).val;
      return QValue::plain(
          builder_.CreateCall(runtimeFn("st.print_int", voidTy, {i32}), {v}));
    }
    case Builtin::PrintReal: {
      Value *v = codegenExpr(*e.args[0]).val;
      return QValue::plain(
          builder_.CreateCall(runtimeFn("st.print_real", voidTy, {f32}), {v}));
    }
    case Builtin::PrintBool: {
      Value *v = codegenExpr(*e.args[0]).val;
      return QValue::plain(
          builder_.CreateCall(runtimeFn("st.print_bool", voidTy, {i1}), {v}));
    }
    case Builtin::TicksMs:
      return QValue::plain(builder_.CreateCall(runtimeFn("st.ticks_ms", i32, {}), {}, "ticks"));
    case Builtin::PowerMade:
      return QValue::plain(builder_.CreateCall(runtimeFn("st.power_made", f32, {}), {}, "pmade"));
    case Builtin::PowerUsed:
      return QValue::plain(builder_.CreateCall(runtimeFn("st.power_used", f32, {}), {}, "pused"));
    case Builtin::TurbineFlow: {
      Value *id = codegenExpr(*e.args[0]).val;
      return QValue::plain(builder_.CreateCall(runtimeFn("st.turbine_flow", f32, {i32}), {id}, "tflow"));
    }
    case Builtin::TurbineHead: {
      Value *id = codegenExpr(*e.args[0]).val;
      return QValue::plain(builder_.CreateCall(runtimeFn("st.turbine_head", f32, {i32}), {id}, "thead"));
    }
    case Builtin::GateOpen: {
      Value *id = codegenExpr(*e.args[0]).val;
      return QValue::plain(builder_.CreateCall(runtimeFn("st.gate_open", f32, {i32}), {id}, "gopen"));
    }
    case Builtin::SetGate: {
      Value *id = codegenExpr(*e.args[0]).val;
      Value *open = codegenExpr(*e.args[1]).val;
      return QValue::plain(builder_.CreateCall(runtimeFn("st.set_gate", voidTy, {i32, f32}), {id, open}));
    }
    case Builtin::SetTurbine: {
      Value *id = codegenExpr(*e.args[0]).val;
      Value *on = codegenExpr(*e.args[1]).val;
      return QValue::plain(builder_.CreateCall(runtimeFn("st.set_turbine", voidTy, {i32, i1}), {id, on}));
    }
    case Builtin::SetPump: {
      Value *id = codegenExpr(*e.args[0]).val;
      Value *on = codegenExpr(*e.args[1]).val;
      return QValue::plain(builder_.CreateCall(runtimeFn("st.set_pump", voidTy, {i32, i1}), {id, on}));
    }
    case Builtin::TankLevel: {
      Value *id = codegenExpr(*e.args[0]).val;
      return QValue::plain(builder_.CreateCall(runtimeFn("st.tank_level", f32, {i32}), {id}, "tlevel"));
    }
    case Builtin::WaterDepth: {
      Value *id = codegenExpr(*e.args[0]).val;
      return QValue::plain(builder_.CreateCall(runtimeFn("st.water_depth", f32, {i32}), {id}, "wdepth"));
    }
    case Builtin::PublishReal: {
      Value *ch = codegenExpr(*e.args[0]).val;
      Value *v = codegenExpr(*e.args[1]).val;
      return QValue::plain(builder_.CreateCall(runtimeFn("st.publish_real", voidTy, {i32, f32}), {ch, v}));
    }
    case Builtin::PublishBool: {
      Value *ch = codegenExpr(*e.args[0]).val;
      Value *v = codegenExpr(*e.args[1]).val;
      return QValue::plain(builder_.CreateCall(runtimeFn("st.publish_bool", voidTy, {i32, i1}), {ch, v}));
    }

    case Builtin::Sqrt: {
      QValue v = codegenExpr(*e.args[0]);
      return {builder_.CreateUnaryIntrinsic(Intrinsic::sqrt, v.val, nullptr, "sqrt"),
              v.qual};
    }
    case Builtin::Abs: {
      QValue v = codegenExpr(*e.args[0]);
      if (e.type == st::Type::Real)
        return {builder_.CreateUnaryIntrinsic(Intrinsic::fabs, v.val, nullptr, "abs"),
                v.qual};
      // is_int_min_poison = false: ABS(INT_MIN) wraps rather than trapping.
      return {builder_.CreateBinaryIntrinsic(Intrinsic::abs, v.val,
                                             ConstantInt::getFalse(ctx_), nullptr, "abs"),
              v.qual};
    }
    case Builtin::Min:
    case Builtin::Max: {
      QValue l = codegenExpr(*e.args[0]);
      QValue r = codegenExpr(*e.args[1]);
      Intrinsic::ID id;
      if (e.type == st::Type::Real)
        id = (b == Builtin::Min) ? Intrinsic::minnum : Intrinsic::maxnum;
      else
        id = (b == Builtin::Min) ? Intrinsic::smin : Intrinsic::smax;
      Value *out = builder_.CreateBinaryIntrinsic(id, l.val, r.val, nullptr,
                                                  b == Builtin::Min ? "min" : "max");
      return {out, e.qualified ? worstQuality(l.qual, r.qual) : nullptr};
    }
    case Builtin::None:
      break;
  }
  return QValue::plain(nullptr);
}

QValue IRGenerator::codegenCall(const Expr &e) {
  if (Builtin b = lookupBuiltin(e.name); b != Builtin::None)
    return codegenBuiltin(e, b);

  Function *callee = module_->getFunction(canonical(e.name));
  if (!callee) {
    diags_.error(e.loc, "internal: unresolved function '" + e.name + "'");
    return QValue::plain(nullptr);
  }

  // A QUALIFIED parameter is passed as two arguments: value then StatusCode.
  // Plain arguments to a qualified parameter contribute a literal Good.
  std::vector<Value *> args;
  args.reserve(e.args.size() * 2);
  const auto &sig = sema_.functions.at(canonical(e.name));
  for (size_t i = 0; i < e.args.size(); ++i) {
    QValue a = codegenExpr(*e.args[i]);
    args.push_back(a.val);
    if (i < sig.params.size() && sig.params[i].qualified)
      args.push_back(qualityOrGood(a));
  }

  Value *ret = builder_.CreateCall(callee, args,
                                   callee->getReturnType()->isVoidTy() ? "" : "call");
  if (!e.qualified) return QValue::plain(ret);

  // A QUALIFIED result comes back through a dedicated global rather than a
  // second return value -- the emitters have no aggregate support.
  GlobalVariable *retQ = module_->getNamedGlobal(canonical(e.name) + ".retq");
  Value *q = builder_.CreateLoad(llvm::Type::getInt32Ty(ctx_), retQ, "callq");
  return {ret, q};
}

// ---------------------------------------------------------------------------
// Statements
// ---------------------------------------------------------------------------

void IRGenerator::codegenBody(const StmtList &body) {
  for (const auto &s : body) {
    if (!blockOpen()) {
      // Unreachable after a RETURN/EXIT; skip the rest of this list.
      break;
    }
    codegenStmt(*s);
  }
}

void IRGenerator::codegenStmt(const Stmt &s) {
  switch (s.kind) {
    case Stmt::Kind::Assign: {
      QValue v = codegenExpr(*s.value);
      Value *slot = lookupVar(s.target);
      Value *qslot = lookupQuality(s.target);
      const bool isSelfAssign = curRoutine_ && !curRoutine_->isProgram &&
                                canonical(s.target) == canonical(curRoutine_->name);
      if (!slot && retSlot_ && isSelfAssign) {
        slot = retSlot_;
        qslot = retQualSlot_;
      }
      if (!slot) {
        diags_.error(s.loc, "internal: unresolved assignment target '" + s.target + "'");
        return;
      }
      builder_.CreateStore(v.val, slot);
      // Assigning plain data to a QUALIFIED target records it as Good.
      if (qslot) builder_.CreateStore(qualityOrGood(v), qslot);
      return;
    }

    case Stmt::Kind::If: {
      BasicBlock *endBB = BasicBlock::Create(ctx_, "if.end", curFn_);

      for (const auto &arm : s.arms) {
        Value *cond = codegenExpr(*arm.cond).val;
        BasicBlock *thenBB = BasicBlock::Create(ctx_, "if.then", curFn_);
        BasicBlock *nextBB = BasicBlock::Create(ctx_, "if.else", curFn_);
        builder_.CreateCondBr(cond, thenBB, nextBB);

        builder_.SetInsertPoint(thenBB);
        codegenBody(arm.body);
        brIfOpen(endBB);

        // Subsequent ELSIF conditions are evaluated in nextBB.
        builder_.SetInsertPoint(nextBB);
      }

      codegenBody(s.elseBody);
      brIfOpen(endBB);

      builder_.SetInsertPoint(endBB);
      return;
    }

    case Stmt::Kind::While: {
      BasicBlock *condBB = BasicBlock::Create(ctx_, "while.cond", curFn_);
      BasicBlock *bodyBB = BasicBlock::Create(ctx_, "while.body", curFn_);
      BasicBlock *endBB = BasicBlock::Create(ctx_, "while.end", curFn_);

      builder_.CreateBr(condBB);
      builder_.SetInsertPoint(condBB);
      builder_.CreateCondBr(codegenExpr(*s.cond).val, bodyBB, endBB);

      builder_.SetInsertPoint(bodyBB);
      loopExits_.push_back(endBB);
      codegenBody(s.body);
      loopExits_.pop_back();
      brIfOpen(condBB);

      builder_.SetInsertPoint(endBB);
      return;
    }

    case Stmt::Kind::Repeat: {
      // REPEAT body UNTIL cond -- body runs at least once, exits when cond is true.
      BasicBlock *bodyBB = BasicBlock::Create(ctx_, "repeat.body", curFn_);
      BasicBlock *condBB = BasicBlock::Create(ctx_, "repeat.cond", curFn_);
      BasicBlock *endBB = BasicBlock::Create(ctx_, "repeat.end", curFn_);

      builder_.CreateBr(bodyBB);
      builder_.SetInsertPoint(bodyBB);
      loopExits_.push_back(endBB);
      codegenBody(s.body);
      loopExits_.pop_back();
      brIfOpen(condBB);

      builder_.SetInsertPoint(condBB);
      builder_.CreateCondBr(codegenExpr(*s.cond).val, endBB, bodyBB);

      builder_.SetInsertPoint(endBB);
      return;
    }

    case Stmt::Kind::For: {
      // FOR i := from TO to BY step
      //
      // The bound and step are evaluated once, up front, per IEC 61131-3. The
      // guard is direction-aware so a negative BY counts down correctly.
      Value *slot = lookupVar(s.inductionVar);
      if (!slot) {
        diags_.error(s.loc, "internal: unresolved FOR variable");
        return;
      }
      llvm::Type *i32 = llvm::Type::getInt32Ty(ctx_);

      Value *from = codegenExpr(*s.from).val;
      Value *to = codegenExpr(*s.to).val;
      Value *step = s.step ? codegenExpr(*s.step).val : ConstantInt::get(i32, 1);
      builder_.CreateStore(from, slot);

      Value *stepPos = builder_.CreateICmpSGT(step, ConstantInt::get(i32, 0), "step.pos");

      BasicBlock *condBB = BasicBlock::Create(ctx_, "for.cond", curFn_);
      BasicBlock *bodyBB = BasicBlock::Create(ctx_, "for.body", curFn_);
      BasicBlock *incBB = BasicBlock::Create(ctx_, "for.inc", curFn_);
      BasicBlock *endBB = BasicBlock::Create(ctx_, "for.end", curFn_);

      builder_.CreateBr(condBB);
      builder_.SetInsertPoint(condBB);
      Value *iv = builder_.CreateLoad(i32, slot, s.inductionVar);
      Value *cmpUp = builder_.CreateICmpSLE(iv, to, "for.le");
      Value *cmpDown = builder_.CreateICmpSGE(iv, to, "for.ge");
      Value *cont = builder_.CreateSelect(stepPos, cmpUp, cmpDown, "for.cont");
      builder_.CreateCondBr(cont, bodyBB, endBB);

      builder_.SetInsertPoint(bodyBB);
      loopExits_.push_back(endBB);
      codegenBody(s.body);
      loopExits_.pop_back();
      brIfOpen(incBB);

      builder_.SetInsertPoint(incBB);
      Value *cur = builder_.CreateLoad(i32, slot, s.inductionVar);
      builder_.CreateStore(builder_.CreateAdd(cur, step, "for.next"), slot);
      builder_.CreateBr(condBB);

      builder_.SetInsertPoint(endBB);
      return;
    }

    case Stmt::Kind::Return:
      builder_.CreateBr(retBlock_);
      return;

    case Stmt::Kind::Exit:
      if (loopExits_.empty()) {
        diags_.error(s.loc, "internal: EXIT outside a loop");
        return;
      }
      builder_.CreateBr(loopExits_.back());
      return;

    case Stmt::Kind::ExprStmt:
      codegenExpr(*s.expr);  // result (and any quality) discarded
      return;
  }
}

// ---------------------------------------------------------------------------
// Routines
// ---------------------------------------------------------------------------

void IRGenerator::codegenRoutine(const Routine &r) {
  Function *fn = module_->getFunction(canonical(r.name));
  curFn_ = fn;
  curRoutine_ = &r;
  namedValues_.clear();
  namedQuality_.clear();
  loopExits_.clear();
  retSlot_ = nullptr;
  retQualSlot_ = nullptr;

  llvm::Type *i32 = llvm::Type::getInt32Ty(ctx_);
  BasicBlock *entry = BasicBlock::Create(ctx_, "entry", fn);
  builder_.SetInsertPoint(entry);

  // Parameters get their own alloca so they can be assigned inside the body.
  // A QUALIFIED parameter occupies two consecutive LLVM arguments.
  unsigned idx = 0;
  for (const auto &p : r.params) {
    Argument *arg = fn->getArg(idx++);
    arg->setName(p.name);
    AllocaInst *slot = entryAlloca(fn, llvmType(p.type), p.name);
    builder_.CreateStore(arg, slot);
    namedValues_[canonical(p.name)] = slot;

    if (p.qualified) {
      Argument *qarg = fn->getArg(idx++);
      qarg->setName(p.name + ".q");
      AllocaInst *qslot = entryAlloca(fn, i32, p.name + ".q");
      builder_.CreateStore(qarg, qslot);
      namedQuality_[canonical(p.name)] = qslot;
    }
  }

  for (const auto &l : r.locals) {
    AllocaInst *slot = entryAlloca(fn, llvmType(l.type), l.name);
    AllocaInst *qslot = nullptr;
    if (l.qualified) {
      qslot = entryAlloca(fn, i32, l.name + ".q");
      namedQuality_[canonical(l.name)] = qslot;
    }
    // Locals without an initialiser start at zero, as PLC semantics require --
    // reading an uninitialised variable must not be undefined behaviour.
    QValue init = l.init ? codegenExpr(*l.init)
                         : QValue::plain(Constant::getNullValue(llvmType(l.type)));
    builder_.CreateStore(init.val, slot);
    namedValues_[canonical(l.name)] = slot;
    if (qslot) builder_.CreateStore(qualityOrGood(init), qslot);
  }

  if (r.retType != st::Type::Void) {
    retSlot_ = entryAlloca(fn, llvmType(r.retType), r.name + ".ret");
    builder_.CreateStore(Constant::getNullValue(llvmType(r.retType)), retSlot_);
    if (r.retQualified) {
      retQualSlot_ = entryAlloca(fn, i32, r.name + ".retq");
      builder_.CreateStore(ConstantInt::get(i32, STVM_Q_GOOD), retQualSlot_);
    }
  }

  // A single exit block keeps RETURN handling uniform.
  retBlock_ = BasicBlock::Create(ctx_, "return", fn);

  codegenBody(r.body);
  brIfOpen(retBlock_);

  // Move the return block to the end so the IR reads in source order.
  if (&fn->back() != retBlock_) retBlock_->moveAfter(&fn->back());
  builder_.SetInsertPoint(retBlock_);
  if (retQualSlot_) {
    // The StatusCode of a QUALIFIED result travels in a dedicated global rather
    // than an aggregate return, which neither bytecode emitter supports.
    GlobalVariable *retQ = module_->getNamedGlobal(canonical(r.name) + ".retq");
    builder_.CreateStore(builder_.CreateLoad(i32, retQualSlot_, "retq"), retQ);
  }
  if (retSlot_)
    builder_.CreateRet(builder_.CreateLoad(llvmType(r.retType), retSlot_, "ret"));
  else
    builder_.CreateRetVoid();

  curFn_ = nullptr;
  curRoutine_ = nullptr;
}

std::unique_ptr<Module> IRGenerator::run() {
  llvm::Type *i32ty = llvm::Type::getInt32Ty(ctx_);

  // VAR_EXTERNAL tags become a value/quality global pair written by the comms
  // stack. External linkage keeps the optimiser from deleting or folding them:
  // nothing in this module ever stores to them, but they are not constant.
  //
  // Loads *are* allowed to be CSE'd within a scan -- that matches PLC I/O-image
  // semantics, where a scan sees one consistent snapshot of its inputs.
  for (const auto &x : unit_.externals) {
    llvm::Type *ty = llvmType(x.type);
    auto *gv = new GlobalVariable(*module_, ty, false, GlobalValue::ExternalLinkage,
                                  Constant::getNullValue(ty), canonical(x.name));
    // Start Bad: until the first successful read there is genuinely no data.
    auto *gq = new GlobalVariable(
        *module_, i32ty, false, GlobalValue::ExternalLinkage,
        ConstantInt::get(i32ty, STVM_Q_BAD_WAITING_INITIAL_DATA),
        canonical(x.name) + ".Q");

    // Record the binding so the bytecode emitters can build the tag table.
    NamedMDNode *tags = module_->getOrInsertNamedMetadata("st.tags");
    tags->addOperand(MDNode::get(
        ctx_, {MDString::get(ctx_, x.valuePath),
               MDString::get(ctx_, x.qualityPath.empty() ? x.valuePath : x.qualityPath),
               ValueAsMetadata::get(gv), ValueAsMetadata::get(gq)}));
  }

  // Globals first: initialisers are literals, so they can be folded here.
  for (const auto &g : unit_.globals) {
    llvm::Type *ty = llvmType(g.type);
    Constant *init = Constant::getNullValue(ty);
    if (g.init) {
      const Expr *e = g.init.get();
      // Sema guarantees a literal, possibly wrapped in an INT -> REAL cast.
      if (e->kind == Expr::Kind::Cast && e->lhs) {
        init = ConstantFP::get(ty, static_cast<double>(e->lhs->ival));
      } else if (e->kind == Expr::Kind::IntLit) {
        init = ConstantInt::get(ty, static_cast<uint64_t>(e->ival), true);
      } else if (e->kind == Expr::Kind::RealLit) {
        init = ConstantFP::get(ty, e->fval);
      } else if (e->kind == Expr::Kind::BoolLit) {
        init = ConstantInt::get(ty, e->bval ? 1 : 0);
      }
    }
    new GlobalVariable(*module_, ty, /*isConstant=*/false,
                       GlobalValue::InternalLinkage, init, canonical(g.name));
    if (g.qualified)
      new GlobalVariable(*module_, i32ty, false, GlobalValue::InternalLinkage,
                         ConstantInt::get(i32ty, STVM_Q_GOOD), canonical(g.name) + ".Q");
  }

  // Declare every routine before emitting any body, so calls can be forward
  // references.
  for (const auto &r : unit_.routines) {
    std::vector<llvm::Type *> params;
    params.reserve(r->params.size());
    for (const auto &p : r->params) {
      params.push_back(llvmType(p.type));
      if (p.qualified) params.push_back(i32ty);  // its StatusCode
    }
    if (r->retQualified)
      new GlobalVariable(*module_, i32ty, false, GlobalValue::InternalLinkage,
                         ConstantInt::get(i32ty, STVM_Q_GOOD),
                         canonical(r->name) + ".retq");

    FunctionType *fty = FunctionType::get(llvmType(r->retType), params, false);
    Function *fn = Function::Create(fty, GlobalValue::ExternalLinkage,
                                    canonical(r->name), module_.get());
    // The original spelling is what the bytecode's name_hash is built from.
    fn->addFnAttr("st.source-name", r->name);
    if (r->isProgram) fn->addFnAttr("st.entry");
  }

  for (const auto &r : unit_.routines) codegenRoutine(*r);

  std::string err;
  raw_string_ostream os(err);
  if (verifyModule(*module_, &os)) {
    diags_.error(Loc{0, 0}, "internal: generated invalid LLVM IR:\n" + os.str());
    return nullptr;
  }

  return std::move(module_);
}

}  // namespace

std::unique_ptr<Module> generateIR(const Unit &unit, const SemaResult &sema,
                                   LLVMContext &ctx, const std::string &moduleName,
                                   Diagnostics &diags) {
  IRGenerator gen(unit, sema, ctx, moduleName, diags);
  return gen.run();
}

void optimize(Module &m, unsigned level) {
  PassBuilder pb;
  LoopAnalysisManager lam;
  FunctionAnalysisManager fam;
  CGSCCAnalysisManager cgam;
  ModuleAnalysisManager mam;

  pb.registerModuleAnalyses(mam);
  pb.registerCGSCCAnalyses(cgam);
  pb.registerFunctionAnalyses(fam);
  pb.registerLoopAnalyses(lam);
  pb.crossRegisterProxies(lam, fam, cgam, mam);

  ModulePassManager mpm;
  if (level == 0) {
    // Even at -O0 the allocas must be promoted: the bytecode emitter maps SSA
    // values to frame slots and has no general pointer support.
    FunctionPassManager fpm;
    fpm.addPass(PromotePass());
    mpm.addPass(createModuleToFunctionPassAdaptor(std::move(fpm)));
  } else {
    OptimizationLevel opt = level == 1   ? OptimizationLevel::O1
                            : level == 2 ? OptimizationLevel::O2
                                         : OptimizationLevel::O3;
    mpm = pb.buildPerModuleDefaultPipeline(opt);
  }
  mpm.run(m, mam);

  // Normalisation the emitter depends on. Breaking critical edges guarantees
  // that phi-node copies can always be placed in a predecessor that has exactly
  // one successor, which is what makes the naive phi lowering correct.
  ModulePassManager fix;
  FunctionPassManager fpm;
  fpm.addPass(BreakCriticalEdgesPass());
  fix.addPass(createModuleToFunctionPassAdaptor(std::move(fpm)));
  fix.run(m, mam);
}

}  // namespace st
