/* Flex scanner for the Structured Text subset.
 *
 * Emits Bison "complete symbols" (yy::parser::make_XXX) directly, so the token
 * type and its semantic value are constructed together and stay type-safe.
 */

%{
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <string>

#include "st/Driver.h"
#include "st.parser.hpp"

// Runs after each match, before the rule's action. Whitespace and comments are
// matched by rules that return nothing, so yylex loops internally without
// re-entering its prologue -- the token's start must be snapshotted here, per
// match, or it goes stale across skipped input.
#define YY_USER_ACTION                     \
  tokLoc = drv.loc;                        \
  drv.loc.col += yyleng;

namespace {
// Case-insensitive compare: ST keywords are conventionally uppercase but the
// standard treats identifiers and keywords as case-insensitive.
std::string upper(const char *s, int n) {
  std::string r(s, n);
  for (char &c : r) c = static_cast<char>(::toupper(static_cast<unsigned char>(c)));
  return r;
}
}  // namespace
%}

%option noyywrap nounput noinput batch never-interactive
/* No %option prefix: flex would emit `#define yylex st_lex`, which rewrites the
 * `yylex` inside our own YY_DECL and leaves the parser calling an undefined
 * symbol. There is only one scanner in this program, so the default is fine. */

DIGIT   [0-9]
ID      [A-Za-z_][A-Za-z_0-9]*
EXP     [eE][+-]?{DIGIT}+

%x COMMENT

%%

%{
  // Start position of the token being matched; refreshed by YY_USER_ACTION.
  st::Loc tokLoc = drv.loc;
%}

[ \t\r]+          { /* skip */ }
\n                { drv.loc.line++; drv.loc.col = 1; }

"(*"              { BEGIN(COMMENT); }
<COMMENT>"*)"     { BEGIN(INITIAL); }
<COMMENT>\n       { drv.loc.line++; drv.loc.col = 1; }
<COMMENT>.        { /* skip */ }
<COMMENT><<EOF>>  { drv.diags.error(drv.loc, "unterminated (* comment *)"); BEGIN(INITIAL); }

"//"[^\n]*        { /* line comment */ }

  /* --- operators & punctuation --- */
":="              { return yy::parser::make_ASSIGN(tokLoc); }
"<>"              { return yy::parser::make_NE(tokLoc); }
"<="              { return yy::parser::make_LE(tokLoc); }
">="              { return yy::parser::make_GE(tokLoc); }
"<"               { return yy::parser::make_LT(tokLoc); }
">"               { return yy::parser::make_GT(tokLoc); }
"="               { return yy::parser::make_EQ(tokLoc); }
"+"               { return yy::parser::make_PLUS(tokLoc); }
"-"               { return yy::parser::make_MINUS(tokLoc); }
"*"               { return yy::parser::make_STAR(tokLoc); }
"/"               { return yy::parser::make_SLASH(tokLoc); }
"("               { return yy::parser::make_LPAREN(tokLoc); }
")"               { return yy::parser::make_RPAREN(tokLoc); }
";"               { return yy::parser::make_SEMI(tokLoc); }
":"               { return yy::parser::make_COLON(tokLoc); }
","               { return yy::parser::make_COMMA(tokLoc); }

  /* --- string literals (IEC 61131-3 uses single quotes) --- */
'[^'\n]*' {
    return yy::parser::make_STRING_LIT(std::string(yytext + 1, yyleng - 2), tokLoc);
}

'[^'\n]* {
    drv.diags.error(tokLoc, "unterminated string literal");
    return yy::parser::make_STRING_LIT(std::string(), tokLoc);
}

  /* --- numeric literals --- */
{DIGIT}+"."{DIGIT}*{EXP}?  |
{DIGIT}+{EXP}              |
"."{DIGIT}+{EXP}?          {
    return yy::parser::make_REAL_LIT(std::strtod(yytext, nullptr), tokLoc);
}

"16#"[0-9A-Fa-f]+ {
    return yy::parser::make_INT_LIT(
        static_cast<long long>(std::strtoll(yytext + 3, nullptr, 16)), tokLoc);
}

"2#"[01]+ {
    return yy::parser::make_INT_LIT(
        static_cast<long long>(std::strtoll(yytext + 2, nullptr, 2)), tokLoc);
}

{DIGIT}+ {
    errno = 0;
    long long v = std::strtoll(yytext, nullptr, 10);
    if (errno == ERANGE || v > INT_MAX)
      drv.diags.error(tokLoc, std::string("integer literal out of range: ") + yytext);
    return yy::parser::make_INT_LIT(v, tokLoc);
}

  /* --- identifiers & keywords (case-insensitive) --- */
{ID} {
    std::string kw = upper(yytext, yyleng);
    if (kw == "PROGRAM")      return yy::parser::make_PROGRAM(tokLoc);
    if (kw == "END_PROGRAM")  return yy::parser::make_END_PROGRAM(tokLoc);
    if (kw == "FUNCTION")     return yy::parser::make_FUNCTION(tokLoc);
    if (kw == "END_FUNCTION") return yy::parser::make_END_FUNCTION(tokLoc);
    if (kw == "VAR")          return yy::parser::make_VAR(tokLoc);
    if (kw == "VAR_INPUT")    return yy::parser::make_VAR_INPUT(tokLoc);
    if (kw == "VAR_GLOBAL")   return yy::parser::make_VAR_GLOBAL(tokLoc);
    if (kw == "VAR_EXTERNAL") return yy::parser::make_VAR_EXTERNAL(tokLoc);
    if (kw == "QUALIFIED")    return yy::parser::make_QUALIFIED(tokLoc);
    if (kw == "REMOTE")       return yy::parser::make_REMOTE(tokLoc);
    if (kw == "END_VAR")      return yy::parser::make_END_VAR(tokLoc);
    if (kw == "IF")           return yy::parser::make_IF(tokLoc);
    if (kw == "THEN")         return yy::parser::make_THEN(tokLoc);
    if (kw == "ELSIF")        return yy::parser::make_ELSIF(tokLoc);
    if (kw == "ELSE")         return yy::parser::make_ELSE(tokLoc);
    if (kw == "END_IF")       return yy::parser::make_END_IF(tokLoc);
    if (kw == "WHILE")        return yy::parser::make_WHILE(tokLoc);
    if (kw == "DO")           return yy::parser::make_DO(tokLoc);
    if (kw == "END_WHILE")    return yy::parser::make_END_WHILE(tokLoc);
    if (kw == "REPEAT")       return yy::parser::make_REPEAT(tokLoc);
    if (kw == "UNTIL")        return yy::parser::make_UNTIL(tokLoc);
    if (kw == "END_REPEAT")   return yy::parser::make_END_REPEAT(tokLoc);
    if (kw == "FOR")          return yy::parser::make_FOR(tokLoc);
    if (kw == "TO")           return yy::parser::make_TO(tokLoc);
    if (kw == "BY")           return yy::parser::make_BY(tokLoc);
    if (kw == "END_FOR")      return yy::parser::make_END_FOR(tokLoc);
    if (kw == "RETURN")       return yy::parser::make_RETURN(tokLoc);
    if (kw == "EXIT")         return yy::parser::make_EXIT(tokLoc);
    if (kw == "AND")          return yy::parser::make_AND(tokLoc);
    if (kw == "OR")           return yy::parser::make_OR(tokLoc);
    if (kw == "XOR")          return yy::parser::make_XOR(tokLoc);
    if (kw == "NOT")          return yy::parser::make_NOT(tokLoc);
    if (kw == "MOD")          return yy::parser::make_MOD(tokLoc);
    if (kw == "TRUE")         return yy::parser::make_BOOL_LIT(true, tokLoc);
    if (kw == "FALSE")        return yy::parser::make_BOOL_LIT(false, tokLoc);
    if (kw == "BOOL")         return yy::parser::make_TY_BOOL(tokLoc);
    if (kw == "INT" || kw == "DINT") return yy::parser::make_TY_INT(tokLoc);
    if (kw == "REAL")         return yy::parser::make_TY_REAL(tokLoc);
    return yy::parser::make_IDENT(std::string(yytext, yyleng), tokLoc);
}

<<EOF>>           { return yy::parser::make_YYEOF(tokLoc); }

.                 {
    drv.diags.error(tokLoc, std::string("unexpected character '") + yytext + "'");
}

%%

namespace st {

void Driver::beginScan(std::FILE *f) {
  yyrestart(f);
  BEGIN(INITIAL);
}

void Driver::endScan() {
  yylex_destroy();
}

}  // namespace st
