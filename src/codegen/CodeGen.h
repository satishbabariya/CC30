// LLVM IR generation from MIR.
#pragma once
#include "sema/Program.h"

namespace c30 {

struct CodeGenOptions {
  enum Emit { Obj, Asm, LLVMIR } emit = Obj;
  char opt = '0'; // 0 1 2 3 s
  bool testMain = false; // generate an entry point that runs one @test by index
  bool wantMain = true;
  bool debug = false;    // -g
  std::string triple;    // empty: this machine
  enum Sanitize { None, Address, Thread } sanitize = None;
  std::string mainFile;  // for -g
};

// Writes `out`; returns false after printing an error.
bool generate(Program &p, const CodeGenOptions &o, const std::string &out);

} // namespace c30
