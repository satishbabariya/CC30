// Mid-level IR: a control-flow graph over typed places. Ownership analysis,
// compile-time execution and code generation all work on this form.
#pragma once
#include "sema/Type.h"
#include <memory>
#include <string>
#include <vector>

namespace c30 {

struct FnInst;

// A compile-time value.
struct Value {
  enum Kind : uint8_t { Undef, Int, Float, Str, Agg, Null, Unit, Fn, TypeV, Ref, Global } k = Undef;
  __int128 i = 0; // Int, Bool, Enum
  double f = 0;
  std::string s;
  std::vector<Value> elems;  // struct fields, array elements, variant payload
  int variant = -1;          // tagged unions
  FnInst *fn = nullptr;
  Type *type = nullptr;      // TypeV; for a pointer to a @dynamic protocol, what it really points to
  Value *ref = nullptr;      // Ref: only while evaluating
  Decl *global = nullptr;
  static Value integer(__int128 v) { Value r; r.k = Int; r.i = v; return r; }
  static Value real(double v) { Value r; r.k = Float; r.f = v; return r; }
  static Value str(std::string v) { Value r; r.k = Str; r.s = std::move(v); return r; }
  static Value of(Kind k) { Value r; r.k = k; return r; }
  static Value typeValue(Type *t) { Value r; r.k = TypeV; r.type = t; return r; }
  std::string key() const; // unique spelling, used to key instantiations
};

// Bindings of generic parameters inside one function instance.
struct GenericEnv {
  std::vector<std::pair<std::string, Type *>> types;
  std::vector<std::pair<std::string, std::pair<Value, Type *>>> consts;
  Type *self = nullptr;
  Type *findType(const std::string &n) const {
    for (size_t i = types.size(); i--;)
      if (types[i].first == n)
        return types[i].second;
    return nullptr;
  }
  const std::pair<Value, Type *> *findConst(const std::string &n) const {
    for (size_t i = consts.size(); i--;)
      if (consts[i].first == n)
        return &consts[i].second;
    return nullptr;
  }
};

namespace mir {

struct Proj {
  enum Kind : uint8_t { Field, Deref, Index, Downcast } k;
  int i; // field number, index local, or variant number
  bool operator==(const Proj &o) const { return k == o.k && i == o.i; }
};

struct Place {
  int local = -1;
  std::vector<Proj> proj;
  Place with(Proj::Kind k, int i = 0) const {
    Place p = *this;
    p.proj.push_back({k, i});
    return p;
  }
};

struct Operand {
  // Consume becomes Copy or Move once the type is known to be copyable.
  enum Kind : uint8_t { Const, Consume, Copy, Move } k = Const;
  Place place;
  Value cv;
  Type *ty = nullptr;
};

enum class CastK : uint8_t {
  Numeric, // int/float/bool/enum conversions
  ToEnum,  // checked integer to enum
  Ptr,     // reinterpretation of a pointer
  Closure, // closure to a less capable kind
  Dynamic, // pointer to a value to a pointer to a @dynamic protocol
  ToNullable,
  ToNonNull, // must be proven non-null by the ownership pass
  ArrayToSlice,
  Bits
};

enum class Overflow : uint8_t { Trap, Wrap, Saturate };

struct Rvalue {
  enum Kind : uint8_t { Use, Bin, Un, Cast, Ref, RefRange, Agg, Discr } k = Use;
  std::string op;    // Bin, Un
  Operand a, b;      // Bin; RefRange: bounds
  Type *ty = nullptr;
  Place place;       // Ref, RefRange, Discr
  bool mut = false;  // Ref, RefRange
  bool reborrow = false; // Ref of *p that copies p without reading through it
  CastK cast = CastK::Numeric;
  Overflow overflow = Overflow::Trap;
  int variant = -1;  // Agg
  std::vector<Operand> ops;
  // Agg of a closure: its code. Null until finalize() for a function or a
  // borrowed closure that is wrapped as a closure of another type.
  FnInst *fn = nullptr;
  bool capture = false; // Ref: made by a closure that borrows a variable
  bool lend = false;    // Ref of a closure: copies it instead of pointing to it
};

// Memory orderings (RFC-0008 §5), weakest first.
extern const char *const kOrderings[5];

struct Callee {
  enum Kind : uint8_t { Fn, Pointer, Closure, Release /* a closure */, Printf, Panic, StaticAssert, Atomic /* Inst::msg names it */ } k = Fn;
  Decl *decl = nullptr;
  Module *mod = nullptr;
  Decl *impl = nullptr;
  GenericEnv env;
  FnInst *inst = nullptr; // filled in once the generic arguments are resolved
  int order = 0; // Atomic: index in kOrderings
  Operand ptr; // Pointer; Closure: a borrow of it, or the closure itself if it runs once; Release
};

struct Inst {
  enum Kind : uint8_t { Assign, Call, Dead, Assert, Zero, Live /* dest must hold a value */ } k;
  Loc loc;
  bool isUnsafe = false;
  Place dest;
  Rvalue rv;
  Callee callee;
  std::vector<Operand> args; // Call; Assert: condition
  std::string msg;           // Assert: trap message; Printf: format
};

struct Term {
  enum Kind : uint8_t { None, Goto, Br, Switch, Return, Unreachable } k = None;
  Loc loc;
  int t = -1, f = -1; // Goto/Br targets, Switch default in f
  Operand cond;       // Br, Switch
  std::vector<std::pair<int64_t, int>> cases; // Switch: variant -> block
  // Facts the analyses may use on the outgoing edges:
  bool isUnsafe = false;
  bool onNull = false;   // Br: `place` is null on the true edge, non-null on the false edge
  bool onFlag = false;   // Br: `place` was not moved on the true edge, moved on the false edge
  bool onVariant = false; // Switch: tests which variant `place` holds
  Place place;
};

struct Block {
  std::vector<Inst> stmts;
  Term term;
};

struct Local {
  std::string name; // empty for temporaries
  Type *ty;
  Loc loc;
  bool isParam = false, isLet = false;
  bool isGuard = false; // holds a lock while it exists
  uint32_t from = 0, to = 0; // named ones: where the source can use it
};

struct Body {
  std::vector<Local> locals; // locals[0] is the return slot
  std::vector<Block> blocks;
  unsigned params = 0;       // locals[1..params]
  Loc end;
  int captures = -1;         // local that holds what a closure captured
  std::vector<bool> capturedByRef; // one per captured variable
};

} // namespace mir

// A function with all generic and comptime parameters fixed.
struct FnInst {
  Decl *decl = nullptr;
  Module *mod = nullptr;
  Decl *impl = nullptr;
  GenericEnv env;
  std::string name;     // for diagnostics
  std::string linkName;
  std::vector<Type *> params; // runtime parameters only
  Type *ret = nullptr;
  mir::Body body;
  FnInst *user = nullptr; // the first function that calls it, and where
  Loc usedAt;
  int generation = 0; // length of the chain of generic calls that led here
  bool lowering = false, lowered = false, failed = false, checked = false;
  bool usedAtRuntime = false;
  // Closures take what they captured as an extra last parameter.
  Type *captures = nullptr;
  FnInst *release = nullptr; // frees the captures; null if there is nothing to do
};

class TypeCtx;
// Type of a place, resolving nominal types as needed.
Type *placeType(TypeCtx &tc, const mir::Body &b, const mir::Place &p, size_t len = ~size_t(0));
std::string dump(TypeCtx &tc, const FnInst &f);
// "buf->data" style spelling of a place for diagnostics.
std::string placeName(TypeCtx &tc, const mir::Body &b, const mir::Place &p);

} // namespace c30
