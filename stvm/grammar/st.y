/* Bison grammar for the Structured Text subset.
 *
 * Uses the C++ skeleton with variant semantic values and complete symbols, so
 * the AST's unique_ptrs move through the parser without manual memory tricks.
 */

%skeleton "lalr1.cc"
%require "3.5"
%language "c++"

%define api.token.raw
%define api.token.constructor
%define api.value.type variant
%define parse.error detailed
%define parse.lac full
%locations
%define api.location.type {st::Loc}

%param { st::Driver &drv }

%code requires {
  #include <memory>
  #include <string>
  #include <utility>
  #include <vector>
  #include "st/AST.h"
  namespace st { class Driver; }

  // st::Loc is a flat {line, col} pair rather than Bison's begin/end range, so
  // the default YYLLOC_DEFAULT (which pokes at .begin/.end) does not apply.
  // A rule's location is simply the location of its first symbol.
  #define YYLLOC_DEFAULT(Current, Rhs, N)          \
    do {                                           \
      if (N) (Current) = YYRHSLOC(Rhs, 1);         \
      else   (Current) = YYRHSLOC(Rhs, 0);         \
    } while (false)
}

%code provides {
  // Emitted into st.parser.hpp after yy::parser is defined, so the scanner can
  // hand back complete symbols.
  #define YY_DECL yy::parser::symbol_type yylex(st::Driver &drv)
  YY_DECL;
}

%code {
  #include "st/Driver.h"

  namespace {
  // Attaches `type` and an optional initialiser to each name in a
  // `a, b, c : INT := 0;` declaration group.
  std::vector<st::VarDecl> makeDecls(std::vector<std::string> names, st::QualifiedType ty,
                                     st::ExprPtr init, st::Loc loc) {
    std::vector<st::VarDecl> out;
    out.reserve(names.size());
    for (size_t i = 0; i < names.size(); ++i) {
      st::VarDecl d;
      d.name = std::move(names[i]);
      d.type = ty.base;
      d.qualified = ty.qualified;
      d.loc = loc;
      // Only the last name takes ownership of the initialiser expression; Sema
      // reports the multi-name-with-initialiser case as an error.
      if (i + 1 == names.size()) d.init = std::move(init);
      out.push_back(std::move(d));
    }
    return out;
  }
  }  // namespace
}

%token YYEOF 0
%token <std::string> IDENT STRING_LIT
%token <long long>   INT_LIT
%token <double>      REAL_LIT
%token <bool>        BOOL_LIT

%token PROGRAM END_PROGRAM FUNCTION END_FUNCTION
%token VAR VAR_INPUT VAR_GLOBAL VAR_EXTERNAL END_VAR QUALIFIED REMOTE
%token IF THEN ELSIF ELSE END_IF
%token WHILE DO END_WHILE
%token REPEAT UNTIL END_REPEAT
%token FOR TO BY END_FOR
%token RETURN EXIT
%token AND OR XOR NOT MOD
%token TY_BOOL TY_INT TY_REAL
%token ASSIGN EQ NE LT LE GT GE
%token PLUS MINUS STAR SLASH
%token LPAREN RPAREN SEMI COLON COMMA

%nterm <st::QualifiedType> type
%nterm <st::ExprPtr> expr opt_step
%nterm <std::vector<st::ExprPtr>> arg_list arg_list_ne
%nterm <std::vector<std::string>> ident_list
%nterm <std::vector<st::VarDecl>> var_decl var_decl_list var_block var_blocks
%nterm <std::vector<st::VarDecl>> ext_decl ext_decl_list
%nterm <st::StmtPtr> stmt
%nterm <st::StmtList> stmt_list opt_else
%nterm <std::vector<st::IfArm>> elsif_list
%nterm <std::unique_ptr<st::Routine>> routine

/* Precedence: lowest first. Mirrors IEC 61131-3 operator precedence. */
%left OR
%left XOR
%left AND
%left EQ NE
%left LT LE GT GE
%left PLUS MINUS
%left STAR SLASH MOD
%right NOT UMINUS

%%

unit
  : /* empty */
  | unit routine            { drv.unit->routines.push_back(std::move($2)); }
  | unit global_block
  ;

global_block
  : VAR_GLOBAL var_decl_list END_VAR {
      for (auto &d : $2) { d.isGlobal = true; drv.unit->globals.push_back(std::move(d)); }
    }
  | VAR_EXTERNAL ext_decl_list END_VAR {
      for (auto &d : $2) drv.unit->externals.push_back(std::move(d));
    }
  ;

ext_decl_list
  : /* empty */                 { /* default-constructed */ }
  | ext_decl_list ext_decl      { $$ = std::move($1);
                                  for (auto &d : $2) $$.push_back(std::move(d)); }
  ;

  /* `Name : BOOL QUALIFIED := REMOTE('/path/.OUT', '/path/.Q');`
     The quality path is optional -- omit it when the server delivers a
     StatusCode alongside the value. */
ext_decl
  : ident_list COLON type ASSIGN REMOTE LPAREN STRING_LIT RPAREN SEMI {
      $$ = makeDecls(std::move($1), $3, nullptr, @1);
      for (auto &d : $$) { d.isExternal = true; d.valuePath = $7; }
    }
  | ident_list COLON type ASSIGN REMOTE LPAREN STRING_LIT COMMA STRING_LIT RPAREN SEMI {
      $$ = makeDecls(std::move($1), $3, nullptr, @1);
      for (auto &d : $$) { d.isExternal = true; d.valuePath = $7; d.qualityPath = $9; }
    }
  ;

routine
  : PROGRAM IDENT var_blocks stmt_list END_PROGRAM {
      auto r = std::make_unique<st::Routine>();
      r->isProgram = true;
      r->name = std::move($2);
      r->retType = st::Type::Void;
      r->locals = std::move($3);
      r->body = std::move($4);
      r->loc = @1;
      $$ = std::move(r);
    }
  | FUNCTION IDENT COLON type var_blocks stmt_list END_FUNCTION {
      auto r = std::make_unique<st::Routine>();
      r->name = std::move($2);
      r->retType = $4.base;
      r->retQualified = $4.qualified;
      r->loc = @1;
      // VAR_INPUT declarations become parameters, in source order.
      for (auto &d : $5) {
        if (d.isParam) r->params.push_back(std::move(d));
        else           r->locals.push_back(std::move(d));
      }
      r->body = std::move($6);
      $$ = std::move(r);
    }
  ;

var_blocks
  : /* empty */             { /* default-constructed */ }
  | var_blocks var_block    { $$ = std::move($1);
                              for (auto &d : $2) $$.push_back(std::move(d)); }
  ;

var_block
  : VAR var_decl_list END_VAR        { $$ = std::move($2); }
  | VAR_INPUT var_decl_list END_VAR  { $$ = std::move($2);
                                       for (auto &d : $$) d.isParam = true; }
  ;

var_decl_list
  : /* empty */                 { /* default-constructed */ }
  | var_decl_list var_decl      { $$ = std::move($1);
                                  for (auto &d : $2) $$.push_back(std::move(d)); }
  ;

var_decl
  : ident_list COLON type SEMI              { $$ = makeDecls(std::move($1), $3, nullptr, @1); }
  | ident_list COLON type ASSIGN expr SEMI  { $$ = makeDecls(std::move($1), $3, std::move($5), @1); }
  ;

ident_list
  : IDENT                    { $$.push_back(std::move($1)); }
  | ident_list COMMA IDENT   { $$ = std::move($1); $$.push_back(std::move($3)); }
  ;

type
  : TY_BOOL             { $$ = {st::Type::Bool, false}; }
  | TY_INT              { $$ = {st::Type::Int,  false}; }
  | TY_REAL             { $$ = {st::Type::Real, false}; }
  | TY_BOOL QUALIFIED   { $$ = {st::Type::Bool, true}; }
  | TY_INT  QUALIFIED   { $$ = {st::Type::Int,  true}; }
  | TY_REAL QUALIFIED   { $$ = {st::Type::Real, true}; }
  ;

stmt_list
  : /* empty */        { /* default-constructed */ }
  | stmt_list stmt     { $$ = std::move($1); $$.push_back(std::move($2)); }
  | stmt_list SEMI     { $$ = std::move($1); }   /* tolerate stray semicolons */
  ;

stmt
  : IDENT ASSIGN expr SEMI {
      auto s = std::make_unique<st::Stmt>(st::Stmt::Kind::Assign, @1);
      s->target = std::move($1);
      s->value = std::move($3);
      $$ = std::move(s);
    }
  | IF expr THEN stmt_list elsif_list opt_else END_IF SEMI {
      auto s = std::make_unique<st::Stmt>(st::Stmt::Kind::If, @1);
      s->arms.push_back(st::IfArm{std::move($2), std::move($4)});
      for (auto &a : $5) s->arms.push_back(std::move(a));
      s->elseBody = std::move($6);
      $$ = std::move(s);
    }
  | WHILE expr DO stmt_list END_WHILE SEMI {
      auto s = std::make_unique<st::Stmt>(st::Stmt::Kind::While, @1);
      s->cond = std::move($2);
      s->body = std::move($4);
      $$ = std::move(s);
    }
  | REPEAT stmt_list UNTIL expr END_REPEAT SEMI {
      auto s = std::make_unique<st::Stmt>(st::Stmt::Kind::Repeat, @1);
      s->body = std::move($2);
      s->cond = std::move($4);
      $$ = std::move(s);
    }
  | FOR IDENT ASSIGN expr TO expr opt_step DO stmt_list END_FOR SEMI {
      auto s = std::make_unique<st::Stmt>(st::Stmt::Kind::For, @1);
      s->inductionVar = std::move($2);
      s->from = std::move($4);
      s->to = std::move($6);
      s->step = std::move($7);
      s->body = std::move($9);
      $$ = std::move(s);
    }
  | RETURN SEMI {
      $$ = std::make_unique<st::Stmt>(st::Stmt::Kind::Return, @1);
    }
  | EXIT SEMI {
      $$ = std::make_unique<st::Stmt>(st::Stmt::Kind::Exit, @1);
    }
  | IDENT LPAREN arg_list RPAREN SEMI {
      auto s = std::make_unique<st::Stmt>(st::Stmt::Kind::ExprStmt, @1);
      s->expr = st::makeCall(std::move($1), std::move($3), @1);
      $$ = std::move(s);
    }
  ;

opt_step
  : /* empty */   { $$ = nullptr; }
  | BY expr       { $$ = std::move($2); }
  ;

elsif_list
  : /* empty */                          { /* default-constructed */ }
  | elsif_list ELSIF expr THEN stmt_list { $$ = std::move($1);
                                           $$.push_back(st::IfArm{std::move($3), std::move($5)}); }
  ;

opt_else
  : /* empty */         { /* default-constructed */ }
  | ELSE stmt_list      { $$ = std::move($2); }
  ;

expr
  : INT_LIT                   { $$ = st::makeIntLit($1, @1); }
  | REAL_LIT                  { $$ = st::makeRealLit($1, @1); }
  | BOOL_LIT                  { $$ = st::makeBoolLit($1, @1); }
  | IDENT                     { $$ = st::makeVarRef(std::move($1), @1); }
  | STRING_LIT                { $$ = st::makeStringLit(std::move($1), @1); }
  | IDENT LPAREN arg_list RPAREN { $$ = st::makeCall(std::move($1), std::move($3), @1); }
  | LPAREN expr RPAREN        { $$ = std::move($2); }
  | expr PLUS expr            { $$ = st::makeBinary(st::BinOp::Add, std::move($1), std::move($3), @2); }
  | expr MINUS expr           { $$ = st::makeBinary(st::BinOp::Sub, std::move($1), std::move($3), @2); }
  | expr STAR expr            { $$ = st::makeBinary(st::BinOp::Mul, std::move($1), std::move($3), @2); }
  | expr SLASH expr           { $$ = st::makeBinary(st::BinOp::Div, std::move($1), std::move($3), @2); }
  | expr MOD expr             { $$ = st::makeBinary(st::BinOp::Mod, std::move($1), std::move($3), @2); }
  | expr AND expr             { $$ = st::makeBinary(st::BinOp::And, std::move($1), std::move($3), @2); }
  | expr OR expr              { $$ = st::makeBinary(st::BinOp::Or,  std::move($1), std::move($3), @2); }
  | expr XOR expr             { $$ = st::makeBinary(st::BinOp::Xor, std::move($1), std::move($3), @2); }
  | expr EQ expr              { $$ = st::makeBinary(st::BinOp::Eq, std::move($1), std::move($3), @2); }
  | expr NE expr              { $$ = st::makeBinary(st::BinOp::Ne, std::move($1), std::move($3), @2); }
  | expr LT expr              { $$ = st::makeBinary(st::BinOp::Lt, std::move($1), std::move($3), @2); }
  | expr LE expr              { $$ = st::makeBinary(st::BinOp::Le, std::move($1), std::move($3), @2); }
  | expr GT expr              { $$ = st::makeBinary(st::BinOp::Gt, std::move($1), std::move($3), @2); }
  | expr GE expr              { $$ = st::makeBinary(st::BinOp::Ge, std::move($1), std::move($3), @2); }
  | NOT expr                  { $$ = st::makeUnary(st::UnOp::Not, std::move($2), @1); }
  | MINUS expr %prec UMINUS   { $$ = st::makeUnary(st::UnOp::Neg, std::move($2), @1); }
  | PLUS expr %prec UMINUS    { $$ = std::move($2); }
  ;

arg_list
  : /* empty */    { /* default-constructed */ }
  | arg_list_ne    { $$ = std::move($1); }
  ;

arg_list_ne
  : expr                      { $$.push_back(std::move($1)); }
  | arg_list_ne COMMA expr    { $$ = std::move($1); $$.push_back(std::move($3)); }
  ;

%%

void yy::parser::error(const st::Loc &loc, const std::string &msg) {
  drv.syntaxError(loc, msg);
}
