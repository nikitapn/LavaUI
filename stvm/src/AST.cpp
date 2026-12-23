#include "st/AST.h"

#include <cstdio>

namespace st {

const char *typeName(Type t) {
  switch (t) {
    case Type::Void: return "VOID";
    case Type::Bool: return "BOOL";
    case Type::Int:  return "INT";
    case Type::Real: return "REAL";
  }
  return "?";
}

const char *binOpName(BinOp op) {
  switch (op) {
    case BinOp::Add: return "+";
    case BinOp::Sub: return "-";
    case BinOp::Mul: return "*";
    case BinOp::Div: return "/";
    case BinOp::Mod: return "MOD";
    case BinOp::And: return "AND";
    case BinOp::Or:  return "OR";
    case BinOp::Xor: return "XOR";
    case BinOp::Eq:  return "=";
    case BinOp::Ne:  return "<>";
    case BinOp::Lt:  return "<";
    case BinOp::Le:  return "<=";
    case BinOp::Gt:  return ">";
    case BinOp::Ge:  return ">=";
  }
  return "?";
}

const char *unOpName(UnOp op) {
  switch (op) {
    case UnOp::Neg: return "-";
    case UnOp::Not: return "NOT";
  }
  return "?";
}

ExprPtr makeIntLit(long long v, Loc loc) {
  auto e = std::make_unique<Expr>(Expr::Kind::IntLit, loc);
  e->ival = v;
  return e;
}

ExprPtr makeRealLit(double v, Loc loc) {
  auto e = std::make_unique<Expr>(Expr::Kind::RealLit, loc);
  e->fval = v;
  return e;
}

ExprPtr makeBoolLit(bool v, Loc loc) {
  auto e = std::make_unique<Expr>(Expr::Kind::BoolLit, loc);
  e->bval = v;
  return e;
}

ExprPtr makeVarRef(std::string name, Loc loc) {
  auto e = std::make_unique<Expr>(Expr::Kind::VarRef, loc);
  e->name = std::move(name);
  return e;
}

ExprPtr makeStringLit(std::string v, Loc loc) {
  auto e = std::make_unique<Expr>(Expr::Kind::StrLit, loc);
  e->strval = std::move(v);
  return e;
}

ExprPtr makeBinary(BinOp op, ExprPtr lhs, ExprPtr rhs, Loc loc) {
  auto e = std::make_unique<Expr>(Expr::Kind::Binary, loc);
  e->bop = op;
  e->lhs = std::move(lhs);
  e->rhs = std::move(rhs);
  return e;
}

ExprPtr makeUnary(UnOp op, ExprPtr operand, Loc loc) {
  auto e = std::make_unique<Expr>(Expr::Kind::Unary, loc);
  e->uop = op;
  e->lhs = std::move(operand);
  return e;
}

ExprPtr makeCall(std::string callee, std::vector<ExprPtr> args, Loc loc) {
  auto e = std::make_unique<Expr>(Expr::Kind::Call, loc);
  e->name = std::move(callee);
  e->args = std::move(args);
  return e;
}

ExprPtr makeCast(ExprPtr operand, Type to, Loc loc) {
  auto e = std::make_unique<Expr>(Expr::Kind::Cast, loc);
  e->lhs = std::move(operand);
  e->type = to;
  return e;
}

// ---------------------------------------------------------------------------
// Dumping
// ---------------------------------------------------------------------------

namespace {

void indent(std::string &out, int n) { out.append(static_cast<size_t>(n) * 2, ' '); }

void dumpExpr(const Expr *e, std::string &out, int depth) {
  indent(out, depth);
  if (!e) {
    out += "<null>\n";
    return;
  }
  char buf[128];
  switch (e->kind) {
    case Expr::Kind::IntLit:
      std::snprintf(buf, sizeof buf, "IntLit %lld : %s\n", e->ival, typeName(e->type));
      out += buf;
      break;
    case Expr::Kind::RealLit:
      std::snprintf(buf, sizeof buf, "RealLit %g : %s\n", e->fval, typeName(e->type));
      out += buf;
      break;
    case Expr::Kind::BoolLit:
      std::snprintf(buf, sizeof buf, "BoolLit %s : %s\n", e->bval ? "TRUE" : "FALSE",
                    typeName(e->type));
      out += buf;
      break;
    case Expr::Kind::VarRef:
      out += "VarRef " + e->name + " : " + typeName(e->type) +
             (e->qualified ? " QUALIFIED" : "") + "\n";
      break;
    case Expr::Kind::StrLit:
      out += "StrLit '" + e->strval + "'\n";
      break;
    case Expr::Kind::Binary:
      out += std::string("Binary ") + binOpName(e->bop) + " : " + typeName(e->type) + "\n";
      dumpExpr(e->lhs.get(), out, depth + 1);
      dumpExpr(e->rhs.get(), out, depth + 1);
      break;
    case Expr::Kind::Unary:
      out += std::string("Unary ") + unOpName(e->uop) + " : " + typeName(e->type) + "\n";
      dumpExpr(e->lhs.get(), out, depth + 1);
      break;
    case Expr::Kind::Call:
      out += "Call " + e->name + " : " + typeName(e->type) + "\n";
      for (const auto &a : e->args) dumpExpr(a.get(), out, depth + 1);
      break;
    case Expr::Kind::Cast:
      out += std::string("Cast -> ") + typeName(e->type) + "\n";
      dumpExpr(e->lhs.get(), out, depth + 1);
      break;
  }
}

void dumpStmtList(const StmtList &body, std::string &out, int depth);

void dumpStmt(const Stmt *s, std::string &out, int depth) {
  indent(out, depth);
  switch (s->kind) {
    case Stmt::Kind::Assign:
      out += "Assign " + s->target + "\n";
      dumpExpr(s->value.get(), out, depth + 1);
      break;
    case Stmt::Kind::If:
      out += "If\n";
      for (size_t i = 0; i < s->arms.size(); ++i) {
        indent(out, depth + 1);
        out += (i == 0 ? "cond:\n" : "elsif:\n");
        dumpExpr(s->arms[i].cond.get(), out, depth + 2);
        indent(out, depth + 1);
        out += "then:\n";
        dumpStmtList(s->arms[i].body, out, depth + 2);
      }
      if (!s->elseBody.empty()) {
        indent(out, depth + 1);
        out += "else:\n";
        dumpStmtList(s->elseBody, out, depth + 2);
      }
      break;
    case Stmt::Kind::While:
      out += "While\n";
      dumpExpr(s->cond.get(), out, depth + 1);
      dumpStmtList(s->body, out, depth + 1);
      break;
    case Stmt::Kind::Repeat:
      out += "Repeat\n";
      dumpStmtList(s->body, out, depth + 1);
      indent(out, depth + 1);
      out += "until:\n";
      dumpExpr(s->cond.get(), out, depth + 2);
      break;
    case Stmt::Kind::For:
      out += "For " + s->inductionVar + "\n";
      indent(out, depth + 1); out += "from:\n";
      dumpExpr(s->from.get(), out, depth + 2);
      indent(out, depth + 1); out += "to:\n";
      dumpExpr(s->to.get(), out, depth + 2);
      if (s->step) {
        indent(out, depth + 1); out += "by:\n";
        dumpExpr(s->step.get(), out, depth + 2);
      }
      dumpStmtList(s->body, out, depth + 1);
      break;
    case Stmt::Kind::Return:
      out += "Return\n";
      break;
    case Stmt::Kind::Exit:
      out += "Exit\n";
      break;
    case Stmt::Kind::ExprStmt:
      out += "ExprStmt\n";
      dumpExpr(s->expr.get(), out, depth + 1);
      break;
  }
}

void dumpStmtList(const StmtList &body, std::string &out, int depth) {
  for (const auto &s : body) dumpStmt(s.get(), out, depth);
}

void dumpVars(const char *label, const std::vector<VarDecl> &vars, std::string &out,
              int depth) {
  if (vars.empty()) return;
  indent(out, depth);
  out += std::string(label) + ":\n";
  for (const auto &v : vars) {
    indent(out, depth + 1);
    out += v.name + " : " + typeName(v.type) + (v.qualified ? " QUALIFIED" : "");
    if (v.isExternal) out += "  <- REMOTE('" + v.valuePath + "', '" + v.qualityPath + "')";
    out += "\n";
    if (v.init) dumpExpr(v.init.get(), out, depth + 2);
  }
}

}  // namespace

void dumpUnit(const Unit &unit, std::string &out) {
  out += "Unit\n";
  dumpVars("externals", unit.externals, out, 1);
  dumpVars("globals", unit.globals, out, 1);
  for (const auto &r : unit.routines) {
    indent(out, 1);
    out += (r->isProgram ? "Program " : "Function ") + r->name + " : " +
           typeName(r->retType) + "\n";
    dumpVars("params", r->params, out, 2);
    dumpVars("locals", r->locals, out, 2);
    indent(out, 2);
    out += "body:\n";
    dumpStmtList(r->body, out, 3);
  }
}

}  // namespace st
