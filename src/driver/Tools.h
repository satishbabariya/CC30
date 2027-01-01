// Commands that do not compile anything.
#pragma once
#include <string>
#include <vector>

namespace c30 {
// 'c30c fmt' (RFC-0021 §12). Returns the exit status.
int formatCommand(const std::vector<std::string> &args);
// 'c30c doc' (RFC-0021 §11).
int docCommand(const std::vector<std::string> &args);
} // namespace c30
