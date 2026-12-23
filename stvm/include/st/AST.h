// AST for the Structured Text subset.
//
// Deliberately a small tagged hierarchy rather than a visitor framework: every
// consumer (Sema, IRGen) dispatches with a switch on `kind`, which keeps the
// pipeline readable end-to-end. Add a node by adding a Kind and handling it in
// the two switches -- the compiler's -Wswitch will point you at both.
#pragma once

#include <memory>
#include <string>
#include <vector>

namespace st {

struct Loc {
  int line = 0;
  int col = 0;
};

// ---------------------------------------------------------------------------
// Types
// ---------------------------------------------------------------------------

enum class Type {
  Void,
  Bool,  // BOOL
  Int,   // INT / DINT -- 32-bit signed (see README: documented deviation)
  Real,  // REAL       -- 32-bit float
};

// A base type plus its qualification, as written in a declaration.
struct QualifiedType {
  Type base = Type::Void;
  bool qualified = false;
};

// `qualified` is orthogonal to the base type: a QUALIFIED value carries an OPC
// UA StatusCode alongside it, and the compiler propagates that code through
// expressions. It is tracked as a flag rather than folded into Type so that
// every existing base-type comparison keeps working unchanged.

const char *typeName(Type t);

// ---------------------------------------------------------------------------
// Expressions
// ---------------------------------------------------------------------------

enum class BinOp { Add, Sub, Mul, Div, Mod, And, Or, Xor, Eq, Ne, Lt, Le, Gt, Ge };
enum class UnOp { Neg, Not };

const char *binOpName(BinOp op);
const char *unOpName(UnOp op);

struct Expr;
using ExprPtr = std::unique_ptr<Expr>;

struct Expr {
  enum class Kind { IntLit, RealLit, BoolLit, StrLit, VarRef, Binary, Unary, Call, Cast };

  Kind kind;
  Loc loc;
  Type type = Type::Void;   // filled in by Sema
  bool qualified = false;   // filled in by Sema: carries a StatusCode

  // Literals.
  long long ival = 0;
  double fval = 0.0;
  bool bval = false;

  // VarRef / Call.
  std::string name;

  // String literal payload (REMOTE tag paths).
  std::string strval;

  // Binary / Unary / Cast.
  BinOp bop{};
  UnOp uop{};
  ExprPtr lhs;  // Binary lhs, Unary operand, Cast operand
  ExprPtr rhs;  // Binary rhs

  // Call.
  std::vector<ExprPtr> args;

  explicit Expr(Kind k, Loc l) : kind(k), loc(l) {}
};

ExprPtr makeIntLit(long long v, Loc loc);
ExprPtr makeRealLit(double v, Loc loc);
ExprPtr makeBoolLit(bool v, Loc loc);
ExprPtr makeVarRef(std::string name, Loc loc);
ExprPtr makeStringLit(std::string v, Loc loc);
ExprPtr makeBinary(BinOp op, ExprPtr lhs, ExprPtr rhs, Loc loc);
ExprPtr makeUnary(UnOp op, ExprPtr operand, Loc loc);
ExprPtr makeCall(std::string callee, std::vector<ExprPtr> args, Loc loc);
// Inserted by Sema for implicit INT -> REAL promotion.
ExprPtr makeCast(ExprPtr operand, Type to, Loc loc);

// ---------------------------------------------------------------------------
// Statements
// ---------------------------------------------------------------------------

struct Stmt;
using StmtPtr = std::unique_ptr<Stmt>;
using StmtList = std::vector<StmtPtr>;

// One `IF cond THEN body` / `ELSIF cond THEN body` arm.
struct IfArm {
  ExprPtr cond;
  StmtList body;
};

struct Stmt {
  enum class Kind { Assign, If, While, Repeat, For, Return, ExprStmt, Exit };

  Kind kind;
  Loc loc;

  // Assign: `target := value;`
  std::string target;
  ExprPtr value;

  // If.
  std::vector<IfArm> arms;
  StmtList elseBody;

  // While / Repeat / For.
  ExprPtr cond;   // While: guard. Repeat: UNTIL condition.
  StmtList body;

  // For: `FOR var := from TO to BY step DO body END_FOR`
  std::string inductionVar;
  ExprPtr from;
  ExprPtr to;
  ExprPtr step;  // may be null -> 1

  // ExprStmt (a bare procedure call).
  ExprPtr expr;

  explicit Stmt(Kind k, Loc l) : kind(k), loc(l) {}
};

// ---------------------------------------------------------------------------
// Declarations
// ---------------------------------------------------------------------------

struct VarDecl {
  std::string name;
  Type type = Type::Void;
  bool qualified = false;
  ExprPtr init;  // may be null
  Loc loc;
  bool isGlobal = false;
  bool isParam = false;

  // VAR_EXTERNAL only: the remote tag this is bound to. `valuePath` is the OPC
  // UA node the comms stack subscribes to; `qualityPath` is optional and
  // defaults to the value path (a server that returns a StatusCode with the
  // value needs no second node).
  bool isExternal = false;
  std::string valuePath;
  std::string qualityPath;
};

struct Routine {
  // A PROGRAM is modelled as a FUNCTION with no params returning VOID; the
  // `isProgram` flag marks it as the module entry point.
  bool isProgram = false;
  std::string name;
  Type retType = Type::Void;
  bool retQualified = false;
  std::vector<VarDecl> params;  // VAR_INPUT
  std::vector<VarDecl> locals;  // VAR
  StmtList body;
  Loc loc;
};

struct Unit {
  std::vector<VarDecl> globals;    // VAR_GLOBAL at file scope
  std::vector<VarDecl> externals;  // VAR_EXTERNAL remote tag bindings
  std::vector<std::unique_ptr<Routine>> routines;
};

// Pretty-print the AST (used by `stc --emit-ast`).
void dumpUnit(const Unit &unit, std::string &out);

}  // namespace st
