// Types (RFC-0003). Types are interned: equal types are pointer-equal once
// inference variables have been resolved.
#pragma once
#include "syntax/AST.h"
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace c30 {

enum class TK : uint8_t {
  Error, Infer, Never, Void, Bool, Int, Float, String, Null, Meta,
  Struct, Union, RawUnion, Enum, Alias, Ptr, Slice, Array, Unsized, Fn, Closure,
  Dynamic, // some type that implements a @dynamic protocol; only exists behind pointers
  Number // the value of a generic parameter `comptime usize N`, in `count`
};

// `Unspec` only appears while a local declaration such as `i32* p = ...` is
// being checked; RFC-0004 §5 infers its ownership from the initializer.
enum class Own : uint8_t { Raw, Owned, Borrowed, Unspec };

// What a closure may do with what it captured (RFC-0017 §4.2).
enum class ClosureKind : uint8_t {
  Shared, // closure(...): only reads it, so the closure can be copied freely
  Mut,    // @mut closure(...): may change it; one caller at a time
  Owned,  // @owned closure(...): owns part of it, released with drop()
  Once    // @move closure(...): gives it away, so it runs once; borrows nothing
};

struct Type;
struct Module;

struct FieldT {
  std::string name;
  Type *type;
  bool isConst, isPrivate;
};
struct VariantT {
  std::string name;
  std::vector<Type *> payload;
  __int128 value = 0;
};

struct Type {
  TK k = TK::Error;
  // Int / Float
  uint8_t bits = 0;
  bool isSigned = false, isSize = false;
  // Ptr / Slice; closures use the same flags to tell their kinds apart
  Own own = Own::Raw;
  bool mut = false, nullable = false;
  Type *elem = nullptr; // Ptr, Slice, Array, Unsized; Fn and Closure return type
  uint64_t count = 0;   // Array
  std::vector<Type *> args; // generic arguments, Fn and Closure parameters, or the length of an Array while it is unknown
  // Nominal types
  Decl *decl = nullptr;
  Module *mod = nullptr;
  bool completed = false, completing = false;
  std::vector<FieldT> fields;
  std::vector<VariantT> variants;
  Type *base = nullptr; // Enum representation, Alias target
  // Infer
  Type *bound = nullptr;
  unsigned id = 0;

  bool isPtrLike() const { return k == TK::Ptr || k == TK::Slice; }
  ClosureKind closure() const {
    return own == Own::Owned ? (nullable ? ClosureKind::Once : ClosureKind::Owned) : mut ? ClosureKind::Mut : ClosureKind::Shared;
  }
  bool isInt() const { return k == TK::Int; }
  bool isNominal() const {
    return k == TK::Struct || k == TK::Union || k == TK::RawUnion || k == TK::Enum || k == TK::Alias;
  }
};


// A closure is { code, release, captures }, always of the same size.
const uint64_t kCaptureSize = 48, kCaptureOffset = 16;

struct Layout {
  uint64_t size = 0, align = 1;
};

class TypeCtx {
public:
  // `pointerSize` is that of the target, in bytes.
  explicit TypeCtx(unsigned pointerSize);

  const unsigned pointerSize;
  const uint64_t maxSize; // no object may be larger
  Type *error, *never, *voidT, *boolT, *string, *null, *meta;
  Type *i8, *i16, *i32, *i64, *u8, *u16, *u32, *u64, *usize, *isize, *f32, *f64;

  // Fills in the fields/variants/base of a nominal type; set by Program.
  std::function<void(Type *)> completer;
  Decl *atomicDecl = nullptr, *mutexDecl = nullptr; // set by Program

  // What @aligned(n) asks for, or 0 when it is not valid.
  static uint64_t alignment(const Attr &a);

  Type *prim(const std::string &name) const; // null when unknown
  Type *ptr(Type *elem, Own own, bool mut, bool nullable);
  Type *slice(Type *elem, Own own, bool mut);
  Type *array(Type *elem, uint64_t n);
  Type *array(Type *elem, Type *length); // `length` may still have to be inferred
  Type *unsized(Type *elem);
  Type *number(uint64_t n);
  Type *fn(std::vector<Type *> params, Type *ret);
  Type *closure(std::vector<Type *> params, Type *ret, ClosureKind k);
  Type *nominal(TK k, Decl *d, Module *m, std::vector<Type *> args);
  Type *infer();
  Type *withOwn(Type *t, Own own, bool mut); // Ptr or Slice
  Type *withNull(Type *t, bool nullable);    // Ptr

  Type *complete(Type *t); // ensures fields/variants are present, returns t
  Type *shallow(Type *t); // follows bound inference variables
  Type *resolve(Type *t);       // deep version of shallow
  bool hasInfer(Type *t);

  // Structural unification. Leaves no bindings behind on failure.
  bool unify(Type *a, Type *b);
  size_t mark() const { return trail_.size(); }
  void rollback(size_t mark);

  // A pointer to a @dynamic protocol: { address, table of functions }.
  bool isFat(Type *t) { return strip(t)->k == TK::Ptr && shallow(strip(t)->elem)->k == TK::Dynamic; }
  bool isAtomic(Type *t) { return shallow(t)->k == TK::Struct && shallow(t)->decl == atomicDecl; }
  // Can threads use a variable of this type at the same time?
  bool isShared(Type *t);
  bool hasAtomic(Type *t); // by value
  bool isCopy(Type *t);
  // Does a value of this type hold @owned pointers that must be released?
  bool needsFree(Type *t);
  bool isBytes(Type *t) { return (t = strip(t))->k == TK::String || (t->k == TK::Slice && strip(t->elem) == u8); }
  bool hasBorrow(Type *t); // does it contain borrowed pointers?
  bool zeroValid(Type *t); // is all-zero a valid value?
  bool zeroable(Type *t);  // ... that also owns nothing?
  // Can memory of type `to` hold a borrow of something inside a `from`?
  bool canPointInto(Type *to, Type *from, bool through = false, bool other = false); // `through` also follows the borrows in `from`; `other`: closures can carry it
  // Given only a borrow of a `from`, can safe code make a `to` that needs this
  // borrow? Not if all it can hold are copies of the shared borrows in `from`.
  bool mayLend(Type *from, Type *to);
  bool leadsTo(Type *t, Type *part); // can a `part` be changed through a `t`?
  bool stores(Type *t);    // can a borrow be stored through a value of this type?
  bool runs(Type *t);      // does it contain closures that may change what they captured?
  Layout layout(Type *t);
  Type *strip(Type *t); // Alias -> underlying type
  std::string str(Type *t);
  std::string mangle(Type *t);

private:
  Type *intern(Type proto);
  bool unify1(Type *a, Type *b);
  bool occurs(Type *var, Type *in);
  Type *make(TK k, uint8_t bits = 0, bool sgn = false, bool size = false);
  std::unordered_map<std::string, std::unique_ptr<Type>> table_;
  std::vector<std::unique_ptr<Type>> vars_;
  std::vector<Type *> trail_;
};

} // namespace c30
