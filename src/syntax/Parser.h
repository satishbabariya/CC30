#pragma once
#include "syntax/AST.h"
#include "syntax/Lexer.h"
#include <map>

namespace c30 {
// Parses a file. Syntax errors are reported and parsing resumes at the next
// declaration, so one run can report several.
// `layout` receives how the formatter should lay out each token.
ModuleAST parseModule(Diag &diag, uint32_t file, bool prelude = false, bool legacy = false,
                      struct TokenLayout *layout = nullptr);

enum Mark : uint16_t {
  TightBefore = 1, // no space before this token
  TightAfter = 2,
  SpaceBefore = 4, // although this kind of token usually has none
  Item = 8,        // starts a statement, declaration, field or match arm
  SoftItem = 16,   // starts what an attribute belongs to
  Nested = 32,     // starts a statement without braces inside another
  Body = 64,       // opens a list of items
  OfItem = 128,    // ...that belongs to the statement or declaration around it
  List = 256,      // opens a list that may end with a comma
  Member = 512,    // '.' or '->' of a member
  Else = 1024,     // the 'else' of an 'if' statement
  ArmBlock = 2048, // the block of a match arm
  Inner = 4096,    // a comma between type arguments or closure parameters
};
struct TokenLayout {
  std::vector<uint16_t> marks;    // for each token, some of Mark
  std::map<size_t, size_t> elses; // the 'if' token of each 'else'
};
} // namespace c30
