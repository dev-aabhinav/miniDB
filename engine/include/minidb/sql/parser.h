#pragma once

// SQL parser (M6): hand-written recursive descent (ADR 0006).
//
// One function per grammar rule; each consumes the tokens of its rule and
// returns its piece of the AST. The grammar, informally:
//
//   statement   := [EXPLAIN [ANALYZE]] body [';'] END
//   body        := create_table | create_index | DROP TABLE name | insert | select | update | delete
//                | BEGIN [TRANSACTION] [ISOLATION LEVEL level] | COMMIT | ROLLBACK
//                | ANALYZE [table]
//   create_table:= CREATE TABLE name '(' column_def {',' column_def} ')'
//   column_def  := name (INTEGER | INT | VARCHAR '(' int ')') [NOT NULL]
//   create_index:= CREATE [UNIQUE] INDEX name ON name '(' name {',' name} ')'
//   insert      := INSERT INTO name ['(' name {',' name} ')'] VALUES row {',' row}
//   row         := '(' expr {',' expr} ')'
//   select      := SELECT (('*' | COUNT '(' '*' ')' | expr {',' expr}))
//                  FROM table_ref [[INNER] JOIN table_ref ON expr]
//                  [WHERE expr] [ORDER BY expr [ASC|DESC] {',' ...}] [LIMIT int]
//   table_ref   := name [[AS] name]
//   update      := UPDATE name SET name '=' expr {',' name '=' expr} [WHERE expr]
//   delete      := DELETE FROM name [WHERE expr]
//
//   expr        := and_expr {OR and_expr}                  (lowest precedence)
//   and_expr    := not_expr {AND not_expr}
//   not_expr    := NOT not_expr | predicate
//   predicate   := sum [cmp sum | [NOT] BETWEEN sum AND sum | IS [NOT] NULL]
//   sum         := product {('+' | '-') product}
//   product     := unary {('*' | '/') unary}
//   unary       := '-' unary | primary
//   primary     := int | string | NULL | name ['.' name] | '(' expr ')'
//
// Precedence falls out of the nesting: `a OR b AND c` parses as
// `a OR (b AND c)` because or_expr calls and_expr for its operands.
// Errors are SqlError with the position of the offending token.

#include <string_view>
#include <vector>

#include "minidb/sql/ast.h"
#include "minidb/sql/lexer.h"

namespace minidb {
namespace sql {

// Parses exactly one statement (a trailing ';' is allowed).
Statement Parse(std::string_view text);

// Splits a script into statements at ';' (outside strings) and parses each.
std::vector<Statement> ParseScript(std::string_view text);

}  // namespace sql
}  // namespace minidb
