// Whole-program state: modules, name lookup, type resolution, constants and
// function instances.
#pragma once
#include "mir/MIR.h"
#include "syntax/AST.h"
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace c30 {

struct Module {
  std::string name; // empty for a file without a module declaration
  std::string path;
  ModuleAST ast;
  bool isPrelude = false;
  bool isLegacy = false; // a C header
  bool isInterface = false; // from a .c30i file: compiled separately
  std::string interface;    // text for its own .c30i file, if wanted
  std::vector<std::string> headerFiles; // of a C header: the files it was read from
  std::map<std::string, std::string> missing; // names of the header that CC30 cannot use, and why
  std::map<std::string, Decl *> symbols;
  std::vector<Module *> imports;
  int state = 0; // import cycle detection
};

// What an unqualified pointer means, RFC-0004 §5.
enum class PtrDefault { Raw, Borrowed, Owned, Local, Required };

struct TypeScope {
  Module *mod;
  const GenericEnv *env = nullptr;
  PtrDefault def = PtrDefault::Raw;
  bool inferArgs = false; // if there are no generic arguments, they become inference variables
  bool inferRest = false; // so do those at the end that were left out, instead of taking their defaults
  bool numbers = false;   // `comptime usize N` may stand here
};

// A function together with (possibly still inferred) generic arguments.
struct FnRef {
  Decl *decl = nullptr;
  Module *mod = nullptr;
  Decl *impl = nullptr;
  GenericEnv env;
};

struct Signature {
  std::vector<Type *> params; // all parameters, comptime ones included
  Type *ret = nullptr;
};

struct Options {
  std::map<std::string, std::string> defines;
  std::set<std::string> features; // --feature=<name>, for feature("name")
  unsigned recursionLimit = 256;  // RFC-0016 §5.3
  uint64_t iterationLimit = 65536; // RFC-0016 §5.4
  bool freestanding = false;
  unsigned pointerSize = 8;             // of the target, in bytes
  std::vector<std::string> includeDirs; // for C headers
  std::vector<std::string> clangFlags;  // also for C headers
  std::string interfaces; // directory of .c30i files; if set, each module is compiled on its own
  std::vector<std::string> sourceDirs; // where imports are looked up after the root
  bool makeInterfaces = false; // fill in Module::interface
};

class Program {
public:
  Program(Diag &d, Options o);

  Diag &diag;
  Options opts;
  TypeCtx tc;

  // Loads the given files, the prelude, and everything they import.
  bool load(const std::vector<std::string> &files, const std::string &root, const std::string &stdlib);
  // Checks every declaration and lowers all non-generic functions plus the
  // generic instances they need.
  void check();

  const std::vector<Module *> &order() const { return order_; } // dependencies first
  const std::vector<std::unique_ptr<FnInst>> &instances() const { return insts_; }
  const std::vector<std::pair<Module *, FnInst *>> &inits() const { return inits_; }
  const std::vector<FnInst *> &tests() const { return tests_; }
  // Is f the function of a @dynamic protocol itself, and not of a type?
  static bool isDynamic(const FnInst &f) { return f.impl && f.impl->kind == Decl::Protocol; }
  const std::vector<Module *> &roots() const { return roots_; } // the files given to load()
  FnInst *mainFn() const { return main_; }
  Module *prelude() const { return prelude_; }
  FnInst *panicHook() const { return panicHook_; } // null if no threads are started

  // --- queries used while lowering ---
  Decl *lookup(Module *from, const std::string &name, Module *&owner, Loc loc, bool quiet = false);
  Module *findImport(Module *from, const std::vector<PathSeg> &path, size_t &used);
  Decl *lookupIn(Module *m, Module *from, const std::string &name, Loc loc, bool quiet = false);
  // Adds why a name that a C header declares cannot be used.
  void explainMissing(DiagRecord &r, Module *from, const std::string &name);
  // Reports an error if values of type t cannot exist because its layout is unknown.
  bool checkComplete(Type *t, Loc l);
  Type *resolveType(const TypeExpr &t, const TypeScope &s);
  Type *nominalType(Decl *d, Module *m, const std::vector<TypeExprP> &args, const TypeScope &s, Loc loc);
  bool rightKind(const GenericParam &g, Type *t, Loc l); // a number for a number, or a type for a type?
  void settle(Type *t); // generic arguments inside t that nothing decided take their defaults
  Signature signature(const FnRef &f);
  FnRef genericRef(Decl *d, Module *m); // fresh inference variables for each parameter
  bool findMethod(Type *recv, const std::string &name, FnRef &out);
  // After findMethod() failed: the bound that ruled out a method of that name.
  const std::string &unmetBound() const { return unmet_; }
  bool implements(Type *t, const std::string &protocol, Module *from);
  bool implements(Type *t, Decl *protocol, FnRef *impl = nullptr); // impl: everything but the function
  // The functions behind a pointer of type `protocol` that points to a t, in
  // the order of the protocol's members. Filled in by the first conversion.
  std::vector<FnInst *> &vtable(Type *t, Decl *protocol) { return vtables_[{t, protocol}]; }
  bool checkBounds(const std::vector<GenericParam> &gs, const GenericEnv &env, Module *m, Loc loc);

  // Can code in other object files call f? Only used when modules are compiled separately.
  bool isShared(const FnInst &f) const;
  FnInst *instance(const FnRef &f);
  bool analyze(FnInst &f); // ownership and borrow checks, once per function
  bool lower(FnInst *f); // false when the body has errors
  // A new instance for a closure expression inside `in`.
  FnInst *closureInst(const FnInst &in, Decl *d, const GenericEnv &env);
  // Code for a closure of type `to` that passes its call on to a captured
  // value of type `from`: a function pointer or a borrowed closure.
  FnInst *forwarder(Type *to, Type *from);
  std::pair<Value, Type *> constant(Decl *d, Module *m);

  // Compile-time evaluation. `hidden` lists runtime names in scope, to explain
  // why they cannot be used.
  bool eval(const Expr &e, Type *want, Module *m, const GenericEnv &env, Value &out, Type **ty = nullptr,
            const std::set<std::string> *hidden = nullptr);
  bool evalBlock(const Stmt &s, Module *m, const GenericEnv &env, const std::set<std::string> *hidden = nullptr);
  // Runs `step` once with the variable `name` set to v, and returns its new value.
  bool evalStep(const std::string &name, Type *t, Value &v, const Expr &step, Module *m, const GenericEnv &env);

  Module *ownerOf(Decl *d) const { return owner_.at(d); }
  Decl *resultDecl() const { return resultDecl_; }

private:
  Module *loadFile(const std::string &path, const std::string &text, const std::string &expectName, Loc from);
  bool visit(Module *m, std::vector<Module *> &stack);
  void follow(Module *m, const std::vector<ImportDecl> &imports, std::vector<Module *> &stack);
  void followChosen(Module *m, std::vector<DeclP> &decls, std::vector<Module *> &stack);
  int choose(Module *m, Decl &d);
  void collect(Module *m, std::vector<DeclP> &decls);
  void resolveComptimeIfs(Module *m, std::vector<DeclP> &decls);
  Module *loadHeader(Module *from, const ImportDecl &i);
  void collectHeaders();
  void completeType(Type *t);
  int completing_ = 0;
  std::map<std::string, Decl *> exports_; // by symbol name
  bool containsByValue(Type *in, Type *what, std::set<Type *> &seen);
  bool waits(const Expr &e, const GenericEnv &env); // does it need a generic number that is not known yet?
  Type *defaultArg(Decl *d, Module *m, const std::vector<Type *> &before, size_t i);
  void checkImpl(Module *m, Decl *d);
  void checkDynamic(Decl *d);
  void checkDecl(Module *m, Decl *d);
  std::unique_ptr<FnInst> synthetic(Module *m, const GenericEnv &env, Type *ret);
  bool runSynthetic(FnInst &f, Value &out);

  std::vector<std::unique_ptr<Module>> modules_;
  std::vector<Module *> order_, roots_;
  std::map<std::string, Module *> headers_;
  std::string root_, stdlib_;
  Module *prelude_ = nullptr;
  Decl *resultDecl_ = nullptr;
  std::unordered_map<Decl *, Module *> owner_;
  std::vector<std::pair<Module *, Decl *>> impls_;
  std::vector<std::unique_ptr<FnInst>> insts_;
  std::unordered_map<std::string, FnInst *> instMap_;
  std::vector<std::unique_ptr<Decl>> captureDecls_;
  std::map<std::pair<Type *, Type *>, FnInst *> forwarders_;
  std::map<std::pair<Type *, Decl *>, std::vector<FnInst *>> vtables_;
  std::map<Decl *, std::pair<Value, Type *>> consts_;
  std::set<Decl *> constActive_;
  std::vector<std::pair<Module *, FnInst *>> inits_;
  std::vector<FnInst *> tests_;
  FnInst *main_ = nullptr, *panicHook_ = nullptr;
  unsigned evalDepth_ = 0;
  std::string unmet_;
};

// The text of a module's .c30i file (Interface.cpp). Marks what is in it as shared.
std::string interfaceOf(Diag &d, Module *m);

// Lowering entry points (Lower.cpp).
void lowerFunction(Program &p, FnInst &f);
void lowerExprBody(Program &p, FnInst &f, const Expr &e, Type *want, const std::set<std::string> *hidden);
void lowerBlockBody(Program &p, FnInst &f, const Stmt &s, const std::set<std::string> *hidden);
void lowerStepBody(Program &p, FnInst &f, const std::string &name, Type *t, const Value &v, const Expr &step);

// Library functions such as Mutex::new also work in the value of a static.
inline bool isConstructor(const Module *m, const Decl &d) { return m->isPrelude && d.name == "new"; }

// Interpreter (Interp.cpp). Reports errors itself.
bool interpret(Program &p, FnInst &f, Value &out);
// Evaluates an operator on constants. Returns false and sets `trap` when the
// operation would trap at run time.
bool foldBinary(TypeCtx &tc, const std::string &op, const Value &a, const Value &b, Type *ty, mir::Overflow mode,
                Value &out, std::string &trap);
bool foldUnary(TypeCtx &tc, const std::string &op, const Value &a, Type *ty, mir::Overflow mode, Value &out,
               std::string &trap);
bool foldCast(TypeCtx &tc, const Value &a, Type *from, Type *to, mir::CastK k, Value &out, std::string &trap);

} // namespace c30
