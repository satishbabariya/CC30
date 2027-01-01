// Tokens and lexer (RFC-0002).
#pragma once
#include "support/Diag.h"
#include <string>
#include <vector>

namespace c30 {

enum class Tok : uint8_t { End, Ident, Keyword, Int, Float, Char, Str, Punct };

struct Token {
  Tok kind = Tok::End;
  Loc loc;
  std::string text;   // identifier, keyword, punctuation, or decoded string
  std::string suffix; // numeric literals: u8, i64, f32, ...
  uint64_t ival = 0;  // integer and character literals
  double fval = 0;
  bool is(const char *s) const {
    return (kind == Tok::Punct || kind == Tok::Keyword) && text == s;
  }
  bool isIdent(const char *s) const { return kind == Tok::Ident && text == s; }
};

// Tokenizes a whole file. Reports errors through `diag`.
std::vector<Token> lex(Diag &diag, uint32_t file, bool legacy = false);
bool isKeyword(const std::string &s);

} // namespace c30
