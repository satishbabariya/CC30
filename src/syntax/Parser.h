#pragma once
#include "syntax/AST.h"
#include "syntax/Lexer.h"

namespace c30 {
// Parses a file. Syntax errors are reported and parsing resumes at the next
// declaration, so one run can report several.
ModuleAST parseModule(Diag &diag, uint32_t file, bool prelude = false, bool legacy = false);
} // namespace c30
