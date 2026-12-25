#include "st/Sema.h"

#include <algorithm>
#include <cctype>

namespace st {

std::string canonical(const std::string &s) {
  std::string r = s;
  std::transform(r.begin(), r.end(), r.begin(),
                 [](unsigned char c) { return std::toupper(c); });
  return r;
}

Builtin lookupBuiltin(const std::string &name) {
  const std::string n = canonical(name);
  if (n == "PRINT_INT")  return Builtin::PrintInt;
  if (n == "PRINT_REAL") return Builtin::PrintReal;
  if (n == "PRINT_BOOL") return Builtin::PrintBool;
  if (n == "ABS")        return Builtin::Abs;
  if (n == "MIN")        return Builtin::Min;
  if (n == "MAX")        return Builtin::Max;
  if (n == "SQRT")       return Builtin::Sqrt;
  if (n == "TICKS_MS")   return Builtin::TicksMs;
  if (n == "IS_GOOD")      return Builtin::IsGood;
  if (n == "IS_BAD")       return Builtin::IsBad;
  if (n == "IS_UNCERTAIN") return Builtin::IsUncertain;
  if (n == "QUALITY_OF")   return Builtin::QualityOf;
  if (n == "VALUE_OR")     return Builtin::ValueOr;
  if (n == "HOLD_LAST")    return Builtin::HoldLast;
  if (n == "WITH_QUALITY") return Builtin::WithQuality;
  if (n == "POWER_MADE")   return Builtin::PowerMade;
  if (n == "POWER_USED")   return Builtin::PowerUsed;
  if (n == "TURBINE_FLOW") return Builtin::TurbineFlow;
  if (n == "TURBINE_HEAD") return Builtin::TurbineHead;
  if (n == "GATE_OPEN")    return Builtin::GateOpen;
  if (n == "SET_GATE")     return Builtin::SetGate;
  if (n == "SET_TURBINE")  return Builtin::SetTurbine;
  if (n == "PUBLISH_REAL") return Builtin::PublishReal;
  if (n == "PUBLISH_BOOL") return Builtin::PublishBool;
  if (n == "SET_PUMP")     return Builtin::SetPump;
  if (n == "TANK_LEVEL")   return Builtin::TankLevel;
  if (n == "WATER_DEPTH")  return Builtin::WaterDepth;
  return Builtin::None;
}

namespace {

// A lexical scope chain. ST scoping is flat (globals, then params+locals of the
// enclosing routine), but keeping a stack makes adding blocks later trivial.
class ScopeStack {
 public:
  void push() { scopes_.emplace_back(); }
  void pop() { scopes_.pop_back(); }

  // Returns false if the name is already declared in the innermost scope.
  bool declare(const std::string &name, QualifiedType t) {
    return scopes_.back().emplace(canonical(name), t).second;
  }

  const QualifiedType *lookup(const std::string &name) const {
    const std::string key = canonical(name);
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
      auto found = it->find(key);
      if (found != it->end()) return &found->second;
    }
    return nullptr;
  }

 private:
  std::vector<std::unordered_map<std::string, QualifiedType>> scopes_;
};

class Analyzer {
 public:
  Analyzer(Diagnostics &diags, SemaResult &out) : diags_(diags), out_(out) {}

  void run(Unit &unit);

 private:
  Diagnostics &diags_;
  SemaResult &out_;
  ScopeStack scopes_;
  Routine *cur_ = nullptr;
  int loopDepth_ = 0;

  Type checkExpr(ExprPtr &e);
  void checkStmt(Stmt &s);
  void checkBody(StmtList &body);
  void checkRoutine(Routine &r);
  Type checkCall(ExprPtr &e);
  Type checkBuiltin(ExprPtr &e, Builtin b);

  // Wraps *e in a Cast node if `to` differs from its current type and the
  // conversion is an allowed implicit promotion. Returns the resulting type.
  // Base-type conversion only (INT -> REAL). Qualification rides through the
  // inserted cast untouched -- widening a number never changes its StatusCode.
  Type coerce(ExprPtr &e, Type to, const char *context);
  bool isNumeric(Type t) const { return t == Type::Int || t == Type::Real; }

  // The enforcement point of the whole design: a QUALIFIED value may not reach
  // a branch condition, a physical output, or an unqualified parameter without
  // an explicit discharge. Returns false (and reports) if `e` is qualified.
  bool requireDischarged(const ExprPtr &e, const std::string &context);
};

Type Analyzer::coerce(ExprPtr &e, Type to, const char *context) {
  if (!e) return Type::Void;
  Type from = e->type;
  if (from == to) return to;

  // The only implicit widening in this subset. Everything else is an error --
  // silent REAL -> INT truncation is a classic source of PLC field bugs.
  if (from == Type::Int && to == Type::Real) {
    Loc loc = e->loc;
    const bool q = e->qualified;
    e = makeCast(std::move(e), Type::Real, loc);
    e->qualified = q;
    return Type::Real;
  }

  if (from != Type::Void && to != Type::Void) {
    diags_.error(e->loc, std::string("cannot convert ") + typeName(from) + " to " +
                             typeName(to) + " in " + context +
                             " (no implicit narrowing; write an explicit conversion)");
  }
  return to;
}

bool Analyzer::requireDischarged(const ExprPtr &e, const std::string &context) {
  if (!e || !e->qualified) return true;
  diags_.error(e->loc,
               "QUALIFIED value used in " + context +
                   " without discharging its quality; wrap it in VALUE_OR(x, default), "
                   "HOLD_LAST(x), or guard with IS_GOOD(x)");
  return false;
}

Type Analyzer::checkExpr(ExprPtr &e) {
  if (!e) return Type::Void;

  switch (e->kind) {
    case Expr::Kind::IntLit:  return e->type = Type::Int;
    case Expr::Kind::RealLit: return e->type = Type::Real;
    case Expr::Kind::BoolLit: return e->type = Type::Bool;

    case Expr::Kind::StrLit:
      // Only reachable inside REMOTE(...), which the grammar handles directly.
      diags_.error(e->loc, "string literals are only allowed inside REMOTE(...)");
      return e->type = Type::Int;

    case Expr::Kind::Cast:
      checkExpr(e->lhs);
      e->qualified = e->lhs->qualified;
      return e->type;  // base type set at construction

    case Expr::Kind::VarRef: {
      if (const QualifiedType *t = scopes_.lookup(e->name)) {
        e->qualified = t->qualified;
        return e->type = t->base;
      }
      diags_.error(e->loc, "use of undeclared variable '" + e->name + "'");
      return e->type = Type::Int;  // keep going to surface more errors
    }

    case Expr::Kind::Call:
      return checkCall(e);

    case Expr::Kind::Unary: {
      Type t = checkExpr(e->lhs);
      e->qualified = e->lhs->qualified;  // NOT/negate never change the StatusCode
      if (e->uop == UnOp::Not) {
        if (t != Type::Bool && t != Type::Int)
          diags_.error(e->loc, std::string("NOT requires BOOL or INT, got ") + typeName(t));
        return e->type = t == Type::Int ? Type::Int : Type::Bool;
      }
      if (!isNumeric(t))
        diags_.error(e->loc, std::string("unary '-' requires INT or REAL, got ") + typeName(t));
      return e->type = isNumeric(t) ? t : Type::Int;
    }

    case Expr::Kind::Binary: {
      Type lt = checkExpr(e->lhs);
      Type rt = checkExpr(e->rhs);
      const char *opName = binOpName(e->bop);
      // Statically, a result is qualified if either operand is. The runtime
      // short-circuit rules (a definitely-FALSE AND, a definitely-TRUE OR) can
      // still yield Good quality -- that is decided per evaluation in IRGen,
      // not in the type.
      e->qualified = e->lhs->qualified || e->rhs->qualified;

      switch (e->bop) {
        case BinOp::And:
        case BinOp::Or:
        case BinOp::Xor: {
          // Bitwise on INT, logical on BOOL -- both map to the same opcode.
          if (lt == Type::Bool && rt == Type::Bool) return e->type = Type::Bool;
          if (lt == Type::Int && rt == Type::Int) return e->type = Type::Int;
          diags_.error(e->loc, std::string(opName) + " requires two BOOLs or two INTs, got " +
                                   typeName(lt) + " and " + typeName(rt));
          return e->type = Type::Bool;
        }

        case BinOp::Mod: {
          if (lt != Type::Int || rt != Type::Int)
            diags_.error(e->loc, std::string("MOD requires INT operands, got ") +
                                     typeName(lt) + " and " + typeName(rt));
          return e->type = Type::Int;
        }

        case BinOp::Add:
        case BinOp::Sub:
        case BinOp::Mul:
        case BinOp::Div: {
          if (!isNumeric(lt) || !isNumeric(rt)) {
            diags_.error(e->loc, std::string("'") + opName + "' requires numeric operands, got " +
                                     typeName(lt) + " and " + typeName(rt));
            return e->type = Type::Int;
          }
          // Usual arithmetic conversion: if either side is REAL, both become REAL.
          Type common = (lt == Type::Real || rt == Type::Real) ? Type::Real : Type::Int;
          coerce(e->lhs, common, "arithmetic");
          coerce(e->rhs, common, "arithmetic");
          return e->type = common;
        }

        case BinOp::Eq:
        case BinOp::Ne:
        case BinOp::Lt:
        case BinOp::Le:
        case BinOp::Gt:
        case BinOp::Ge: {
          if (lt == Type::Bool || rt == Type::Bool) {
            if (lt != rt)
              diags_.error(e->loc, std::string("cannot compare ") + typeName(lt) + " with " +
                                       typeName(rt));
            else if (e->bop != BinOp::Eq && e->bop != BinOp::Ne)
              diags_.error(e->loc, std::string("BOOL operands support only '=' and '<>', not '") +
                                       opName + "'");
            return e->type = Type::Bool;
          }
          if (!isNumeric(lt) || !isNumeric(rt)) {
            diags_.error(e->loc, std::string("cannot compare ") + typeName(lt) + " with " +
                                     typeName(rt));
            return e->type = Type::Bool;
          }
          Type common = (lt == Type::Real || rt == Type::Real) ? Type::Real : Type::Int;
          coerce(e->lhs, common, "comparison");
          coerce(e->rhs, common, "comparison");
          return e->type = Type::Bool;
        }
      }
      return e->type = Type::Int;
    }
  }
  return Type::Void;
}

Type Analyzer::checkBuiltin(ExprPtr &e, Builtin b) {
  auto arity = [&](size_t n) {
    if (e->args.size() != n) {
      diags_.error(e->loc, e->name + " expects " + std::to_string(n) + " argument(s), got " +
                               std::to_string(e->args.size()));
      return false;
    }
    return true;
  };

  for (auto &a : e->args) checkExpr(a);

  switch (b) {
    // ---- quality inspection: accept a qualified value, return plain data ----
    case Builtin::IsGood:
    case Builtin::IsBad:
    case Builtin::IsUncertain: {
      if (!arity(1)) return e->type = Type::Bool;
      if (!e->args[0]->qualified)
        diags_.warning(e->args[0]->loc,
                       e->name + " on an unqualified value is always " +
                           (b == Builtin::IsGood ? "TRUE" : "FALSE"));
      return e->type = Type::Bool;
    }
    case Builtin::QualityOf: {
      if (!arity(1)) return e->type = Type::Int;
      // The raw OPC UA StatusCode, for logging or forwarding upstream.
      return e->type = Type::Int;
    }

    // ---- discharge: qualified in, plain out ----
    case Builtin::ValueOr: {
      if (!arity(2)) return e->type = Type::Int;
      const Type t = e->args[0]->type;
      if (!e->args[0]->qualified)
        diags_.warning(e->loc, "VALUE_OR on an unqualified value is a no-op");
      coerce(e->args[1], t, "VALUE_OR substitute");
      requireDischarged(e->args[1], "the VALUE_OR substitute value");
      e->qualified = false;   // the point of the operator
      return e->type = t;
    }
    case Builtin::HoldLast: {
      if (!arity(1)) return e->type = Type::Int;
      if (!e->args[0]->qualified)
        diags_.warning(e->loc, "HOLD_LAST on an unqualified value is a no-op");
      e->qualified = false;
      return e->type = e->args[0]->type;
    }

    // ---- construction: attach a StatusCode to a plain value ----
    case Builtin::WithQuality: {
      if (!arity(2)) return e->type = Type::Int;
      requireDischarged(e->args[0], "the WITH_QUALITY value");
      coerce(e->args[1], Type::Int, "WITH_QUALITY status code");
      requireDischarged(e->args[1], "the WITH_QUALITY status code");
      e->qualified = true;
      return e->type = e->args[0]->type;
    }

    case Builtin::PrintInt:
      if (arity(1)) {
        coerce(e->args[0], Type::Int, "PRINT_INT");
        requireDischarged(e->args[0], "PRINT_INT");
      }
      return e->type = Type::Void;
    case Builtin::PrintReal:
      if (arity(1)) {
        coerce(e->args[0], Type::Real, "PRINT_REAL");
        requireDischarged(e->args[0], "PRINT_REAL");
      }
      return e->type = Type::Void;
    case Builtin::PrintBool:
      if (arity(1)) {
        coerce(e->args[0], Type::Bool, "PRINT_BOOL");
        requireDischarged(e->args[0], "PRINT_BOOL");
      }
      return e->type = Type::Void;
    case Builtin::TicksMs:
      arity(0);
      return e->type = Type::Int;
    case Builtin::PowerMade:
    case Builtin::PowerUsed:
      arity(0);
      return e->type = Type::Real;
    case Builtin::TurbineFlow:
    case Builtin::TurbineHead:
    case Builtin::GateOpen:
    case Builtin::TankLevel:
    case Builtin::WaterDepth:
      if (arity(1)) {
        coerce(e->args[0], Type::Int, e->name.c_str());
        requireDischarged(e->args[0], e->name.c_str());
      }
      return e->type = Type::Real;
    case Builtin::SetGate:
    case Builtin::PublishReal:
      if (arity(2)) {
        coerce(e->args[0], Type::Int, e->name.c_str());
        requireDischarged(e->args[0], e->name.c_str());
        coerce(e->args[1], Type::Real, e->name.c_str());
        requireDischarged(e->args[1], e->name.c_str());
      }
      return e->type = Type::Void;
    case Builtin::SetTurbine:
    case Builtin::SetPump:
    case Builtin::PublishBool:
      if (arity(2)) {
        coerce(e->args[0], Type::Int, e->name.c_str());
        requireDischarged(e->args[0], e->name.c_str());
        coerce(e->args[1], Type::Bool, e->name.c_str());
        requireDischarged(e->args[1], e->name.c_str());
      }
      return e->type = Type::Void;
    case Builtin::Sqrt:
      if (arity(1)) {
        coerce(e->args[0], Type::Real, "SQRT");
        e->qualified = e->args[0]->qualified;
      }
      return e->type = Type::Real;
    case Builtin::Abs: {
      if (!arity(1)) return e->type = Type::Int;
      Type t = e->args[0]->type;
      if (!isNumeric(t)) {
        diags_.error(e->loc, std::string("ABS requires INT or REAL, got ") + typeName(t));
        return e->type = Type::Int;
      }
      e->qualified = e->args[0]->qualified;
      return e->type = t;
    }
    case Builtin::Min:
    case Builtin::Max: {
      if (!arity(2)) return e->type = Type::Int;
      Type lt = e->args[0]->type, rt = e->args[1]->type;
      if (!isNumeric(lt) || !isNumeric(rt)) {
        diags_.error(e->loc, e->name + " requires numeric arguments");
        return e->type = Type::Int;
      }
      Type common = (lt == Type::Real || rt == Type::Real) ? Type::Real : Type::Int;
      coerce(e->args[0], common, e->name.c_str());
      coerce(e->args[1], common, e->name.c_str());
      e->qualified = e->args[0]->qualified || e->args[1]->qualified;
      return e->type = common;
    }
    case Builtin::None:
      break;
  }
  return e->type = Type::Void;
}

Type Analyzer::checkCall(ExprPtr &e) {
  if (Builtin b = lookupBuiltin(e->name); b != Builtin::None)
    return checkBuiltin(e, b);

  auto it = out_.functions.find(canonical(e->name));
  if (it == out_.functions.end()) {
    for (auto &a : e->args) checkExpr(a);
    diags_.error(e->loc, "call to undeclared function '" + e->name + "'");
    return e->type = Type::Int;
  }

  const FuncSig &sig = it->second;
  if (sig.isProgram) {
    diags_.error(e->loc, "'" + e->name + "' is a PROGRAM and cannot be called");
    return e->type = Type::Void;
  }

  if (e->args.size() != sig.params.size()) {
    diags_.error(e->loc, "'" + e->name + "' expects " + std::to_string(sig.params.size()) +
                             " argument(s), got " + std::to_string(e->args.size()));
  }

  const size_t n = std::min(e->args.size(), sig.params.size());
  for (size_t i = 0; i < e->args.size(); ++i) checkExpr(e->args[i]);
  for (size_t i = 0; i < n; ++i) {
    const std::string where = "argument " + std::to_string(i + 1) + " of '" + e->name + "'";
    coerce(e->args[i], sig.params[i].base, where.c_str());
    // Passing plain data to a QUALIFIED parameter is fine (it becomes Good);
    // the reverse would silently drop the StatusCode.
    if (!sig.params[i].qualified) requireDischarged(e->args[i], where);
  }

  e->qualified = sig.ret.qualified;
  return e->type = sig.ret.base;
}

void Analyzer::checkBody(StmtList &body) {
  for (auto &s : body) checkStmt(*s);
}

void Analyzer::checkStmt(Stmt &s) {
  switch (s.kind) {
    case Stmt::Kind::Assign: {
      Type vt = checkExpr(s.value);
      (void)vt;
      const QualifiedType *target = scopes_.lookup(s.target);
      if (!target) {
        // A FUNCTION assigns to its own name to set the return value.
        if (cur_ && !cur_->isProgram && canonical(s.target) == canonical(cur_->name)) {
          coerce(s.value, cur_->retType, "return value assignment");
          if (!cur_->retQualified) requireDischarged(s.value, "the function result");
          return;
        }
        diags_.error(s.loc, "assignment to undeclared variable '" + s.target + "'");
        return;
      }
      const std::string context = "assignment to '" + s.target + "'";
      coerce(s.value, target->base, context.c_str());
      if (!target->qualified) requireDischarged(s.value, context);
      return;
    }

    case Stmt::Kind::If:
      for (auto &arm : s.arms) {
        Type t = checkExpr(arm.cond);
        if (t != Type::Bool)
          diags_.error(arm.cond->loc,
                       std::string("IF condition must be BOOL, got ") + typeName(t));
        requireDischarged(arm.cond, "an IF condition");
        checkBody(arm.body);
      }
      checkBody(s.elseBody);
      return;

    case Stmt::Kind::While: {
      Type t = checkExpr(s.cond);
      if (t != Type::Bool)
        diags_.error(s.cond->loc,
                     std::string("WHILE condition must be BOOL, got ") + typeName(t));
      requireDischarged(s.cond, "a WHILE condition");
      ++loopDepth_;
      checkBody(s.body);
      --loopDepth_;
      return;
    }

    case Stmt::Kind::Repeat: {
      ++loopDepth_;
      checkBody(s.body);
      --loopDepth_;
      Type t = checkExpr(s.cond);
      if (t != Type::Bool)
        diags_.error(s.cond->loc,
                     std::string("UNTIL condition must be BOOL, got ") + typeName(t));
      requireDischarged(s.cond, "an UNTIL condition");
      return;
    }

    case Stmt::Kind::For: {
      const QualifiedType *iv = scopes_.lookup(s.inductionVar);
      if (!iv) {
        diags_.error(s.loc, "FOR loop variable '" + s.inductionVar + "' is not declared");
      } else if (iv->base != Type::Int || iv->qualified) {
        diags_.error(s.loc, std::string("FOR loop variable must be a plain INT, got ") +
                                typeName(iv->base) + (iv->qualified ? " QUALIFIED" : ""));
      }
      checkExpr(s.from);
      checkExpr(s.to);
      coerce(s.from, Type::Int, "FOR bounds");
      coerce(s.to, Type::Int, "FOR bounds");
      requireDischarged(s.from, "a FOR bound");
      requireDischarged(s.to, "a FOR bound");
      if (s.step) {
        checkExpr(s.step);
        coerce(s.step, Type::Int, "FOR step");
        requireDischarged(s.step, "a FOR step");
        if (s.step->kind == Expr::Kind::IntLit && s.step->ival == 0)
          diags_.error(s.step->loc, "FOR step of 0 would loop forever");
      }
      ++loopDepth_;
      checkBody(s.body);
      --loopDepth_;
      return;
    }

    case Stmt::Kind::Return:
      return;

    case Stmt::Kind::Exit:
      if (loopDepth_ == 0)
        diags_.error(s.loc, "EXIT outside of a loop");
      return;

    case Stmt::Kind::ExprStmt: {
      checkExpr(s.expr);
      if (s.expr->kind == Expr::Kind::Call && s.expr->type != Type::Void) {
        // Legal but almost always a mistake; the value is discarded.
        diags_.warning(s.expr->loc,
                       "result of '" + s.expr->name + "' is unused");
      }
      return;
    }
  }
}

void Analyzer::checkRoutine(Routine &r) {
  cur_ = &r;
  scopes_.push();

  for (auto &p : r.params) {
    if (!scopes_.declare(p.name, {p.type, p.qualified}))
      diags_.error(p.loc, "duplicate parameter '" + p.name + "'");
    if (p.init) diags_.error(p.loc, "VAR_INPUT parameters cannot have initialisers");
  }
  for (auto &l : r.locals) {
    if (!scopes_.declare(l.name, {l.type, l.qualified}))
      diags_.error(l.loc, "duplicate declaration of '" + l.name + "'");
    if (l.init) {
      checkExpr(l.init);
      coerce(l.init, l.type, "initialiser");
      if (!l.qualified) requireDischarged(l.init, "an initialiser");
    }
  }

  checkBody(r.body);

  scopes_.pop();
  cur_ = nullptr;
}

void Analyzer::run(Unit &unit) {
  // Pass 1: collect signatures so calls can be forward-referencing.
  int programs = 0;
  for (auto &r : unit.routines) {
    FuncSig sig;
    sig.name = r->name;
    sig.ret = {r->retType, r->retQualified};
    sig.isProgram = r->isProgram;
    for (auto &p : r->params) sig.params.push_back({p.type, p.qualified});

    if (r->isProgram) ++programs;
    if (lookupBuiltin(r->name) != Builtin::None)
      diags_.error(r->loc, "'" + r->name + "' shadows a builtin");
    if (!out_.functions.emplace(canonical(r->name), std::move(sig)).second)
      diags_.error(r->loc, "duplicate definition of '" + r->name + "'");
  }
  if (programs == 0)
    diags_.error(Loc{1, 1}, "no PROGRAM found; the module needs exactly one entry point");
  else if (programs > 1)
    diags_.error(Loc{1, 1}, "more than one PROGRAM found; the module needs exactly one");

  // Pass 2: globals. Their initialisers are checked in the global scope only,
  // so they cannot reference each other or call functions.
  scopes_.push();

  // VAR_EXTERNAL first: remote tags are always QUALIFIED, since a value that
  // arrived over a network is exactly the case quality exists for.
  for (auto &x : unit.externals) {
    if (!x.qualified) {
      diags_.error(x.loc, "remote tag '" + x.name +
                              "' must be declared QUALIFIED -- a value read over a "
                              "network always carries a StatusCode");
      x.qualified = true;  // continue checking as if it were
    }
    if (x.valuePath.empty())
      diags_.error(x.loc, "remote tag '" + x.name + "' has an empty node path");
    if (!scopes_.declare(x.name, {x.type, true}))
      diags_.error(x.loc, "duplicate declaration of '" + x.name + "'");
    out_.externals[canonical(x.name)] = {x.type, true};
  }

  for (auto &g : unit.globals) {
    if (!scopes_.declare(g.name, {g.type, g.qualified}))
      diags_.error(g.loc, "duplicate global '" + g.name + "'");
    out_.globals[canonical(g.name)] = {g.type, g.qualified};
    if (g.init) {
      checkExpr(g.init);
      coerce(g.init, g.type, "global initialiser");
      requireDischarged(g.init, "a global initialiser");
      const Expr::Kind k = g.init->kind;
      bool literal = k == Expr::Kind::IntLit || k == Expr::Kind::RealLit ||
                     k == Expr::Kind::BoolLit ||
                     (k == Expr::Kind::Cast && g.init->lhs &&
                      g.init->lhs->kind == Expr::Kind::IntLit);
      if (!literal)
        diags_.error(g.init->loc, "global initialiser must be a literal constant");
    }
  }

  // Pass 3: bodies.
  for (auto &r : unit.routines) checkRoutine(*r);

  scopes_.pop();
}

}  // namespace

bool analyze(Unit &unit, Diagnostics &diags, SemaResult &out) {
  Analyzer a(diags, out);
  a.run(unit);
  return !diags.hasErrors();
}

}  // namespace st
