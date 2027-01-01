// The formatter, 'c30c fmt' (RFC-0021 §12).
#pragma once
#include "syntax/Parser.h"

namespace c30 {
// Lays out a file in the canonical style. Returns false after reporting errors
// if the file cannot be parsed.
bool format(Diag &diag, uint32_t file, std::string &out);
} // namespace c30
