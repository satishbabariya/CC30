// Type checking and lowering to MIR, one function instance at a time.
#pragma once
#include "sema/Program.h"
#include <optional>

namespace c30 {

// Typed pattern, shared by code generation and exhaustiveness checking.
struct Pat {
  enum Kind { Wild, Bind, IntRange, FloatLit, StrLit, Variant, Struct, Deref, Null, Or } k = Wild;
  Type *ty = nullptr;
  Loc loc;
  std::string name;
  bool byRef = false;
  __int128 lo = 0, hi = 0;
  double f = 0;
  int variant = 0;
  std::vector<Pat> subs;
};

// PatternCheck.cpp: is there a value matched by `q` but by no earlier row?
// When `witness` is given it receives a description of such a value.
bool patternUseful(TypeCtx &tc, const std::vector<std::vector<Pat>> &rows, const std::vector<Pat> &q,
                   std::vector<std::string> *witness);

class Lowerer {
public:
  Lowerer(Program &p, FnInst &f);
  void function();
  void exprBody(const Expr &e, Type *want);
  void blockBody(const Stmt &s);
  void stepBody(const std::string &name, Type *t, const Value &v, const Expr &step);
  std::set<std::string> hidden; // runtime names outside a compile-time context

private:
  using Place = mir::Place;
  using Operand = mir::Operand;
  using Rvalue = mir::Rvalue;
  using Inst = mir::Inst;
  using Term = mir::Term;
  using Proj = mir::Proj;

  enum class Mutability { Mut, LetBinding, Shared, ConstField };
  struct Val {
    Operand op;
    Type *ty;
    Mutability m = Mutability::Mut;
  };
  struct PlaceV {
    Place p;
    Type *ty;
    Mutability m = Mutability::Mut;
    std::string why; // name of the binding or field that forbids mutation
    Loc at;
    bool temp = false; // holds an rvalue
    bool threadLocal = false;
    std::string captured; // variable that a closure may only read
  };
  struct Var {
    std::string name;
    int local;
  };
  struct Action { // run when a scope is left, in reverse order
    int local = -1;
    bool unlock = false; // `local` is the guard of a Mutex
    const Stmt *defer = nullptr;
    size_t vars = 0;
    std::vector<std::pair<std::string, std::pair<Value, Type *>>> consts; // visible to `defer`
    std::vector<int> guards;
    int unsafeDepth = 0;
  };
  struct Scope {
    std::vector<Action> actions;
    size_t vars, consts;
    int threads = -1;     // the ThreadScope of a block that starts scoped threads
    Loc end = {};         // where they are joined
  };
  struct Loop {
    int brk, cont;
    size_t depth;
  };
  enum class Exit { Normal, Ok, Err, Unknown };
  struct PathRes {
    enum Kind { None, Local, Capture, Const, Global, Static, Fn, Variant, TypeName, Builtin } k = None;
    int local = -1;
    Value value;
    Type *type = nullptr;
    int variant = 0;
    Decl *decl = nullptr;
    Module *mod = nullptr;
    FnRef fn;
    std::string name;
  };

  // A variable of the enclosing function used inside a closure.
  struct Captured {
    std::string name;
    Val value;     // what the enclosing function stores in the closure
    PlaceV inside; // where the closure's body finds it
    bool byRef;
    Loc loc;
  };

  // blocks and instructions
  int newBlock();
  void setBlock(int b);
  bool reachable() const { return reach_[cur_]; }
  void edge(int to);
  void jump(int to, Loc l);
  void branch(Operand c, int t, int f, Loc l);
  Term &terminate(Term::Kind k, Loc l);
  Inst &emit(Inst i);
  void assign(Place d, Rvalue r, Loc l);
  void assertion(Operand cond, std::string msg, Loc l);
  int rawLocal(Type *t, Loc l, std::string name = "");
  int temp(Type *t, Loc l); // released at the end of the enclosing scope
  Operand copyOf(int local);
  Operand constant(Value v, Type *t);
  Val constVal(Value v, Type *t) { return {constant(std::move(v), t), t}; }
  Val errorVal() { return constVal({}, tc.error); }
  Val fromRvalue(Rvalue r, Type *t, Loc l);
  Place toPlace(const Val &v, Loc l);

  // scopes
  void push();
  void pop();
  void cleanup(size_t depth, Exit e, Loc l);
  void runAction(Action a, Exit e, Loc l);
  void threadScope(const Stmt &block);
  void joinThreads(const Scope &s);
  void declare(const std::string &name, int local);
  int declareLocal(const std::string &name, Type *t, bool isLet, Loc l);
  int lookupVar(const std::string &n) const;
  bool inUnsafe() const { return unsafe_ > 0; }
  void needUnsafe(Loc l, const std::string &what);
  bool isHidden(Type *t, size_t field) const { return t->fields[field].isPrivate && t->mod != mod; }
  bool isVar(const std::string &n) const; // a variable here or around this closure
  int capture(const std::string &name, Loc l);
  bool closureBody(Type *want);
  void finishClosure();
  void ownCaptures();
  bool release(const Place &p, Type *t, Loc l, int depth = 0);
  bool canRelease(Type *t);
  bool canRelease(Type *t, std::set<Type *> &seen, int depth);
  bool findDrop(Type *t, FnRef &m);
  void dropArray(Val items, Loc l);
  void privateField(Type *t, size_t field, Loc l);
  void setFlag(int flag, Loc l);
  void checkStorage(Type *t, Loc l, bool bounds = true);
  bool checkAllocation(const mir::Inst &s);
  void checkAlignment(const mir::Inst &s);

  // statements
  void block(const Stmt &s);
  void stmt(const Stmt &s);
  void let(const Stmt &s);
  void loop(const Expr *cond, const Expr *step, const Stmt &body, bool testFirst);
  void forIn(const Stmt &s);
  void deferStmt(const Stmt &s);
  void guard(const Stmt &s);
  void returnValue(const Expr *e, Loc l);
  void comptimeFor(const Stmt &s);
  void cond(const Expr &e, int t, int f);
  bool constCond(const Expr &e, bool &v);
  bool evalHere(const Expr &e, Type *want, Value &out, Type **ty = nullptr);

  // expressions
  Val expr(const Expr &e, Type *want = nullptr);
  Val expr1(const Expr &e, Type *want);
  Val exprTo(const Expr &e, Type *to, const char *what);
  void explicitArgs(const std::vector<Type *> &to, const std::vector<TypeExprP> &args, const Decl &of, Loc l);
  bool unnamedMember(const PlaceV &in, const std::string &name, PlaceV &out, Loc l);
  PlaceV place(const Expr &e, bool forWrite = false);
  PlaceV deref(PlaceV base, Loc l);
  PlaceV indexPlace(const Expr &e, bool forWrite);
  PlaceV sliceable(PlaceV base, bool forWrite, Loc l);
  Operand elementCount(const PlaceV &p, Loc l);
  Val use(const PlaceV &p, Loc l);
  bool checkWritable(const PlaceV &p, Loc l, bool borrow);
  bool simple(const Expr &e);
  Val pinned(Val v, Loc l); // copies the value out of a variable that later code may change
  PathRes resolvePath(const Expr &e, Type *want, bool quiet = false);
  Val pathValue(const Expr &e, Type *want);
  Val literalInt(const Expr &e, bool neg, Type *want);
  Val unary(const Expr &e, Type *want);
  Val binary(const Expr &e, Type *want);
  Val binaryVals(const std::string &op, Val a, Val b, Loc l);
  Val boolValue(const Expr &e);
  Val assignExpr(const Expr &e);
  Val incDec(const Expr &e);
  Val refExpr(const Expr &e, Type *want);
  Val refTo(const PlaceV &p, bool mut, Loc l);
  Val sliceExpr(const Expr &e, bool mut);
  Val cast(const Expr &e);
  Val structLit(const Expr &e, Type *want);
  Val arrayLit(const Expr &e, Type *want);
  Val tryExpr(const Expr &e);
  Val matchExpr(const Expr &e, Type *want, bool asStmt);
  Val call(const Expr &e, Type *want);
  Val builtinCall(const std::string &name, const Expr &e, Type *want);
  Val core(const char *fn, std::vector<Val> args, Loc l); // calls a library function
  Val atomicCall(const std::string &op, const Expr &e);
  Val lockCall(const Expr &e, const PlaceV &mutex);
  Val spawnScoped(const Expr &e);
  Val finishCall(FnRef f, const Expr &e, const PlaceV *self, Type *want);
  Val callPointer(Val fn, const Expr &e);
  Val callPlace(const PlaceV &p, const Expr &e); // calls what is stored there
  Val callClosure(const PlaceV &p, const Expr &e);
  bool callArgs(Type *fn, const Expr &e, std::vector<Operand> &out);
  Val callResult(Inst i, Type *ret);
  Val closureExpr(const Expr &e, Type *want);
  Val toClosure(Val v, Type *to, Loc l, const char *what);
  Val variantValue(Type *u, int idx, const Expr *callE, Type *want, Loc l);
  Val formatted(const Expr &e, size_t from, mir::Callee::Kind k, bool keep = false);
  void panicWith(std::string fmt, std::vector<Operand> args, Loc l);
  Val coerce(Val v, Type *to, Loc l, const char *what = nullptr);
  Type *adoptOwnership(Type *declared, Type *init);
  Type *typeOf(const TypeExpr &t, PtrDefault d, bool infer = false);
  void mismatch(Type *want, Type *have, Loc l, const char *what);

  // patterns
  Pat pattern(const Pattern &p, Type *t);
  void testPattern(const Pat &p, const Place &at, int fail);
  void bindPattern(const Pat &p, const Place &at, bool move, bool mutableBase);
  bool scrutinee(const Expr &e, Place &p, Type *&t); // returns true when matching consumes the value
  bool binds(const Pat &p) const;

  void finalize();
  std::string source(Loc l) const;

  Program &P;
  FnInst &F;
  mir::Body &B;
  TypeCtx &tc;
  Diag &d;
  Module *mod;
  GenericEnv env;
  int cur_ = 0;
  std::vector<char> reach_;
  std::vector<Var> vars_;
  std::vector<Scope> scopes_;
  std::vector<Loop> loops_;
  std::map<int, int> flags_; // variable -> "not moved yet" flag, for deferred cleanup
  uint32_t scopeEnd_ = 0; // where variables declared now stop being visible
  int unsafe_ = 0;
  const Expr *letInit_ = nullptr; // initializer of the 'let' being lowered
  bool inDefer_ = false, comptime_ = false;
  size_t deferScopes_ = 0; // scopes around the deferred statement being run
  bool returned_ = false; // a 'return' with a value was seen
  mir::Overflow overflow_ = mir::Overflow::Trap;
  // Set while lowering the body of a closure.
  Lowerer *outer_ = nullptr;
  const Expr *closure_ = nullptr;
  size_t outerConsts_ = 0; // constants that were visible around the closure
  std::vector<Captured> captured_;
  std::vector<std::unique_ptr<Lowerer>> closures_; // waiting for this function's types to be settled
};

} // namespace c30
