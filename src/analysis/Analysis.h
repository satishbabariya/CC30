// Safety checks on MIR.
#pragma once
#include "sema/Program.h"

namespace c30 {
// Initialization, moves, leaks and null checks (RFC-0004, RFC-0005 §9).
void checkOwnership(Program &p, FnInst &f);
// Aliasing and lifetimes (RFC-0004 §7, RFC-0020).
void checkBorrows(Program &p, FnInst &f);
} // namespace c30
