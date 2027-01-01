// Syntax tree. Nodes are plain data; the lowering pass gives them meaning.
#pragma once
#include "support/Diag.h"
#include <memory>
#include <string>
#include <vector>

namespace c30 {

struct Expr;
struct Stmt;
struct TypeExpr;
struct Pattern;
struct Decl;
using ExprP = std::unique_ptr<Expr>;
using StmtP = std::unique_ptr<Stmt>;
using TypeExprP = std::unique_ptr<TypeExpr>;
using PatternP = std::unique_ptr<Pattern>;
using DeclP = std::unique_ptr<Decl>;

// Ownership qualifiers, RFC-0004 §4 and RFC-0020 §4. `raw` is an extension:
// the RFCs name raw pointers but give no way to spell one where the default
// would be @borrowed or @owned.
struct Quals {
  bool owned = false, borrowed = false, mut = false, nullable = false, raw = false;
  bool move = false; // closures only, RFC-0017 §4.2
  bool any() const { return owned || borrowed || mut || nullable || raw || move; }
};

struct TypeExpr {
  enum Kind { Path, Ptr, Array, Slice, Fn, Closure, Unit, Computed, Number } kind = Path;
  Loc loc;
  Quals quals;
  std::vector<std::string> path;
  std::vector<TypeExprP> args; // generic arguments, or fn parameters
  TypeExprP elem;              // pointee, element, or fn return type
  ExprP expr;                  // array size, computed type (RFC-0016 §8), or Number
};

struct PathSeg {
  std::string name;
  std::vector<TypeExprP> args;
};

struct Arg {
  std::string label;
  ExprP value;
};

struct FieldInit {
  std::string name;
  ExprP value;
  Loc loc;
};

struct CaptureItem { // RFC-0017 §5.5
  std::string mode, name;
  Loc loc;
};

struct MatchArm {
  PatternP pat;
  ExprP guard;
  ExprP expr;  // exactly one of expr / body is set
  StmtP body;
};

struct Expr {
  enum Kind {
    Int, Float, Bool, Char, Str, Null, Unit,
    Path, Unary, Binary, Assign, IncDec, Call, Member, Index, SliceOf, Cast,
    StructLit, ArrayLit, Match, Try, Move, Ref, Deref, SizeOf, AlignOf, Closure
  } kind;
  Loc loc;
  std::string op;     // operator, member name, or literal suffix
  std::string str;
  uint64_t ival = 0;
  double fval = 0;
  bool flag = false;  // Bool value; Member: '->'; IncDec: prefix; Ref: mutable
  std::vector<PathSeg> path;
  ExprP a, b, c;
  std::vector<Arg> args;           // Call arguments, ArrayLit elements
  TypeExprP type;                  // Cast, SizeOf, StructLit (null: from context)
  std::vector<FieldInit> fields;
  std::vector<MatchArm> arms;
  // Closure: `op` is the prefix (move, copy, mut), `flag` says that a capture
  // list was given. The body is fn->body, or fn->value for `|x| x + 1`.
  std::vector<CaptureItem> captures;
  DeclP fn;
  ~Expr();
  Expr() = default;
  Expr(Expr &&) = default;
  Expr &operator=(Expr &&) = default;
};

struct Pattern {
  enum Kind { Wild, Lit, Range, Name, Variant, Struct, Or, Ref } kind;
  Loc loc;
  std::vector<std::string> path; // Name (one or more segments), Variant, Struct
  bool byRef = false;
  ExprP lo, hi;
  std::vector<PatternP> subs;
  std::vector<std::string> fieldNames; // Struct, parallel to subs
};

struct Stmt {
  enum Kind {
    Let, ExprS, Block, Unsafe, If, IfLet, While, WhileLet, DoWhile, For, ForIn,
    Return, Break, Continue, Defer, Guard, GuardLet, GuardBind,
    ComptimeIf, ComptimeBlock, ComptimeFor
  } kind;
  Loc loc;
  enum Mut { LetM, VarM, BareM, ConstM, ComptimeM } mut = BareM;
  std::string name; // Let, ForIn, GuardBind
  Loc nameLoc;
  TypeExprP type;
  ExprP e, e2;      // init/condition/value; For: step
  PatternP pat;
  StmtP init, s1, s2;
  std::vector<StmtP> body;
  bool onErr = false;
  bool spawns = false; // starts scoped threads, which end with this block
};

struct Param {
  std::string label, name;
  TypeExprP type;
  bool isComptime = false;
  Loc loc;
};

struct GenericParam {
  std::string name;
  std::vector<std::string> bounds;
  bool isNumber = false; // `comptime usize N`
  TypeExprP def;         // what it is when left out; types only
  Loc loc;
};

struct Attr {
  std::string name;
  std::vector<Arg> args;
  Loc loc;
};

struct Field { // struct field, raw union member, enum or tagged union variant
  std::string name;
  TypeExprP type;
  bool isConst = false, isPrivate = false;
  std::vector<TypeExprP> payload;
  ExprP value;
  Loc loc;
};

// The function of every @dynamic protocol that releases an owned value.
inline const char *const kRelease = "$release";

struct ImportDecl {
  std::string name;
  std::string header; // import legacy "...";
  Loc loc;
};

struct Decl {
  enum Kind {
    Fn, Struct, Enum, Union, RawUnion, Alias, Const, Static, Protocol, Impl,
    ComptimeIf, ComptimeBlock, Init
  } kind;
  Loc loc, nameLoc;
  uint32_t start = 0, end = 0; // with attributes and modifiers
  bool shared = false;         // part of the module's interface
  std::string name;
  bool exported = false, isExtern = false, isComptime = false, isUnsafe = false, variadic = false;
  bool threadLocal = false;    // Static
  bool opaque = false;         // Struct, RawUnion: only its name is known, because C defines it
  std::vector<Attr> attrs;
  std::vector<GenericParam> generics;
  std::vector<Param> params;
  TypeExprP type;            // return type, alias target, const type, enum base, impl target
  std::vector<Field> fields;
  std::string protocol;      // Impl: protocol name, empty for inherent impls
  std::vector<DeclP> members; // Protocol, Impl; ComptimeIf: then-branch
  std::vector<DeclP> elseMembers;
  std::vector<ImportDecl> imports, elseImports; // ComptimeIf
  int chosen = 0;            // ComptimeIf: 1 for the first branch, 2 for the other, 0 if not known yet
  ExprP value;
  StmtP body;

  const Attr *attr(const char *n) const {
    for (auto &a : attrs)
      if (a.name == n)
        return &a;
    return nullptr;
  }
};

inline Expr::~Expr() = default;

struct ModuleAST {
  uint32_t file = 0;
  std::string name; // dotted; empty when the file has no module declaration
  Loc nameLoc;
  std::vector<ImportDecl> imports;
  std::vector<DeclP> decls;
};

} // namespace c30
