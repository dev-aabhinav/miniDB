#include "minidb/sql/lexer.h"

#include <cctype>
#include <limits>

namespace minidb {
namespace sql {

std::string Token::Describe() const {
    switch (type) {
        case TokenType::kEnd: return "end of input";
        case TokenType::kInteger: return std::to_string(integer);
        case TokenType::kString: return "'" + text + "'";
        default: return "'" + text + "'";
    }
}


std::vector<Token> Tokenize(std::string_view text) {
    std::vector<Token> out;
    std::size_t i = 0;
    int line = 1;
    int column = 1;

    // Moves past one character, keeping line/column right.
    auto advance = [&]() {
        if (text[i] == '\n') {
            ++line;
            column = 1;
        } else {
            ++column;
        }
        ++i;
    };

    while (true) {
        // Skip whitespace and -- comments.
        while (i < text.size()) {
            if (std::isspace(static_cast<unsigned char>(text[i]))) {
                advance();
            } else if (text[i] == '-' && i + 1 < text.size() && text[i + 1] == '-') {
                while (i < text.size() && text[i] != '\n') advance();
            } else {
                break;
            }
        }

        Token tok;
        tok.line = line;
        tok.column = column;
        if (i >= text.size()) {
            tok.type = TokenType::kEnd;
            out.push_back(tok);
            return out;
        }

        char c = text[i];
        if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
            tok.type = TokenType::kIdent;
            while (i < text.size() &&
                   (std::isalnum(static_cast<unsigned char>(text[i])) || text[i] == '_')) {
                tok.text += static_cast<char>(std::tolower(static_cast<unsigned char>(text[i])));
                advance();
            }
        } else if (std::isdigit(static_cast<unsigned char>(c))) {
            // Accumulate as unsigned to detect overflow before it happens. The
            // value may be up to 2^63 so that "-9223372036854775808" works: the
            // parser applies the minus and checks the final range.
            tok.type = TokenType::kInteger;
            std::uint64_t value = 0;
            const std::uint64_t limit = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1;
            while (i < text.size() && std::isdigit(static_cast<unsigned char>(text[i]))) {
                std::uint64_t digit = static_cast<std::uint64_t>(text[i] - '0');
                if (value > (limit - digit) / 10) {
                    throw SqlError("integer literal too large", tok.line, tok.column);
                }
                value = value * 10 + digit;
                tok.text += text[i];
                advance();
            }
            if (i < text.size() && (std::isalpha(static_cast<unsigned char>(text[i])) || text[i] == '_')) {
                throw SqlError("invalid number '" + tok.text + text[i] + "...'", tok.line, tok.column);
            }
            // Stored as int64: 2^63 wraps to INT64_MIN; only valid after a minus
            // (checked by the parser, which also sees tok.text).
            tok.integer = static_cast<std::int64_t>(value);
        } else if (c == '\'') {
            tok.type = TokenType::kString;
            advance();
            while (true) {
                if (i >= text.size()) {
                    throw SqlError("unterminated string", tok.line, tok.column);
                }
                if (text[i] == '\'') {
                    if (i + 1 < text.size() && text[i + 1] == '\'') {   // '' = one quote
                        tok.text += '\'';
                        advance();
                        advance();
                        continue;
                    }
                    advance();
                    break;
                }
                tok.text += text[i];
                advance();
            }
        } else {
            tok.type = TokenType::kSymbol;
            std::string two = (i + 1 < text.size()) ? std::string(text.substr(i, 2)) : std::string();
            if (two == "!=" || two == "<>" || two == "<=" || two == ">=") {
                tok.text = (two == "<>") ? "!=" : two;   // one spelling for "not equal"
                advance();
                advance();
            } else if (std::string("(),;.*+-/=<>").find(c) != std::string::npos) {
                tok.text = std::string(1, c);
                advance();
            } else {
                throw SqlError(std::string("unexpected character '") + c + "'", tok.line, tok.column);
            }
        }
        out.push_back(tok);
    }
}

}  // namespace sql
}  // namespace minidb
