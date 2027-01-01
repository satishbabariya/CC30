// Debug information (DWARF) for the generated code.
#pragma once
#include "sema/Program.h"
#include "llvm/IR/DIBuilder.h"
#include "llvm/IR/IRBuilder.h"

namespace c30 {

// Library functions get no debug information, so a debugger steps over them.
class DebugInfo {
public:
  DebugInfo(Program &p, llvm::Module &m, const std::string &mainFile, bool optimized);

  // Starts a function. Returns false if debuggers should not see it.
  bool begin(const FnInst &f, llvm::Function *fn);
  // Says where each variable is; `slots` are their addresses.
  void variables(const FnInst &f, const std::vector<llvm::Value *> &slots, llvm::BasicBlock *at);
  // The position of code made for `l`; invalid locations repeat the last one.
  llvm::DebugLoc at(Loc l);
  void global(Decl *d, Type *t, llvm::GlobalVariable *g);
  void finish() { D.finalize(); }

private:
  struct Scope { // where the variables declared at `from` are visible
    uint32_t from, to;
    llvm::DIScope *scope;
    int parent;
  };
  llvm::DIType *type(Type *t);
  llvm::DIType *make(Type *t);
  llvm::DIFile *file(uint32_t n);
  unsigned line(Loc l) const;
  llvm::DIScope *scopeAt(uint32_t pos);
  llvm::DIType *record(const std::string &name, Type *t, const std::vector<std::pair<std::string, llvm::DIType *>> &fields,
                       const std::vector<uint64_t> &offsets);

  Program &P;
  TypeCtx &tc;
  llvm::Module &M;
  llvm::DIBuilder D;
  llvm::DICompileUnit *unit_ = nullptr;
  std::map<uint32_t, llvm::DIFile *> files_;
  std::map<Type *, llvm::DIType *> types_;
  // current function
  llvm::DISubprogram *fn_ = nullptr;
  Loc body_;
  std::vector<Scope> scopes_;
  llvm::DebugLoc last_;
};

} // namespace c30
