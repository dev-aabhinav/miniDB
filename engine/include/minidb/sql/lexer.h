#pragma once

// SQL lexer (M6): turns query text into tokens.
//
//   "SELECT name FROM users WHERE id = 7;"
//   -> SELECT  IDENT(name)  FROM  IDENT(users)  WHERE  IDENT(id)  =  INT(7)  ;  END
//
// - Keywords and identifiers are case-insensitive: both are lowercased
//   (`Users` and `users` are the same table). A keyword is just an
//   identifier the parser recognises by its text (`IsKeyword`).
// - Integer literals are 64-bit; one that does not fit is an error here.
// - Strings use single quotes; a quote inside is written twice: 'it''s'.
// - `-- comment` runs to the end of the line.
// Every token remembers where it started (line, column, 1-based), so errors
// can point at it: "expected ')' at line 1, column 31".

#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace minidb {
namespace sql {

enum class TokenType {
    kIdent,     // identifier or keyword (lowercased text)
    kInteger,   // integer literal
    kString,    // string literal (text without quotes, '' unescaped)
    kSymbol,    // ( ) , ; . * + - / = != <> < <= > >=
    kEnd,       // end of input
};

struct Token {
    TokenType type = TokenType::kEnd;
    std::string text;            // lowercased ident, symbol text, string contents
    std::int64_t integer = 0;    // kInteger
    int line = 1;
    int column = 1;

    bool Is(TokenType t, std::string_view s) const { return type == t && text == s; }
    bool IsKeyword(std::string_view kw) const { return Is(TokenType::kIdent, kw); }
    bool IsSymbol(std::string_view s) const { return Is(TokenType::kSymbol, s); }

    // For messages: 'WHERE', 'users', 42, 'text', ')', end of input.
    std::string Describe() const;
};

// A syntax error, with the position it was found at. what() includes the
// position; Line() / Column() give it separately (the dashboard underlines it).
class SqlError : public std::runtime_error {
public:
    SqlError(const std::string& message, int line, int column)
        : std::runtime_error(message + " at line " + std::to_string(line) + ", column " + std::to_string(column)),
          line_(line), column_(column) {}
    int Line() const { return line_; }
    int Column() const { return column_; }

private:
    int line_;
    int column_;
};

// Splits `text` into tokens, ending with one kEnd token. Throws SqlError on
// an unterminated string, an integer that does not fit in 64 bits, or a
// character that cannot start a token.
std::vector<Token> Tokenize(std::string_view text);

}  // namespace sql
}  // namespace minidb
