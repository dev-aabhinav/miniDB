# 0006: Hand-written recursive-descent SQL parser

- **Status:** Accepted
- **Date:** 2026-12-08
- **Milestone:** M0 (implemented in M6)

## Context
The SQL subset is small: `CREATE TABLE`, `CREATE INDEX`, `INSERT`, `SELECT ... WHERE` with
`=, <, >, BETWEEN, AND`, `DELETE` and `EXPLAIN`. Error messages are shown to public users in the
query console.

## Decision
Write a lexer and a recursive-descent parser by hand: one function per grammar rule, producing an AST.

## Alternatives considered
| Option | Why rejected |
|---|---|
| yacc/bison (+ flex) | Powerful for big grammars, but generated C code is hard to read and explain, error messages are poor by default, and it adds build steps. |
| ANTLR | Needs a Java tool at build time and a C++ runtime library; heavy for a ~10-rule grammar. |
| Reuse a library (e.g. the SQLite or Postgres parser) | Would parse far more SQL than we can execute, and the point is to understand parsing. |

## Outcome (M6)
Implemented in `engine/src/sql/lexer.cpp` and `parser.cpp`. The scope grew at the start of M6 (my
decision when asked): joins of two tables, ORDER BY, LIMIT, COUNT(*), UPDATE, OR / NOT / IS NULL /
<= / >= / !=, arithmetic, BEGIN / COMMIT / ROLLBACK, ANALYZE and EXPLAIN ANALYZE. The grammar is still
about twenty small functions; errors read "expected ')', found end of input at line 1, column 27".

## Consequences and trade-offs
- Every line of the parser is readable C++; easy to give precise errors ("expected ')' at column 31").
- Adding much more grammar (joins, subqueries) would make hand-written code grow; acceptable for the scope.

## How I would explain this in an interview
For a small grammar a recursive-descent parser is short, needs no generator, and gives clear error
messages. Each grammar rule is one function, so I can walk through exactly how a query becomes an AST.
Postgres uses bison because its grammar is enormous; mine is a dozen rules.
