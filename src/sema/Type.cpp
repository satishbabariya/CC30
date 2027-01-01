#include "sema/Type.h"
#include <algorithm>

namespace c30 {

TypeCtx::TypeCtx(unsigned pointerSize) : pointerSize(pointerSize), maxSize(pointerSize == 8 ? 1ull << 47 : 1ull << 30) {
  error = make(TK::Error);
  never = make(TK::Never);
  voidT = make(TK::Void);
  boolT = make(TK::Bool);
  string = make(TK::String);
  null = make(TK::Null);
  meta = make(TK::Meta);
  i8 = make(TK::Int, 8, true);
  i16 = make(TK::Int, 16, true);
  i32 = make(TK::Int, 32, true);
  i64 = make(TK::Int, 64, true);
  u8 = make(TK::Int, 8);
  u16 = make(TK::Int, 16);
  u32 = make(TK::Int, 32);
  u64 = make(TK::Int, 64);
  usize = make(TK::Int, 8 * pointerSize, false, true);
  isize = make(TK::Int, 8 * pointerSize, true, true);
  f32 = make(TK::Float, 32);
  f64 = make(TK::Float, 64);
}

Type *TypeCtx::make(TK k, uint8_t bits, bool sgn, bool size) {
  Type t;
  t.k = k;
  t.bits = bits;
  t.isSigned = sgn;
  t.isSize = size;
  return intern(std::move(t));
}

Type *TypeCtx::intern(Type t) {
  std::string key;
  auto add = [&](const void *p, size_t n) { key.append((const char *)p, n); };
  uint8_t head[] = {(uint8_t)t.k, t.bits, t.isSigned, t.isSize, (uint8_t)t.own, t.mut, t.nullable};
  add(head, sizeof head);
  add(&t.elem, sizeof t.elem);
  add(&t.count, sizeof t.count);
  add(&t.decl, sizeof t.decl);
  for (auto *a : t.args)
    add(&a, sizeof a);
  auto &slot = table_[key];
  if (!slot)
    slot = std::make_unique<Type>(std::move(t));
  return slot.get();
}

Type *TypeCtx::prim(const std::string &n) const {
  static const std::map<std::string, Type *TypeCtx::*> k = {
      {"i8", &TypeCtx::i8},       {"i16", &TypeCtx::i16},     {"i32", &TypeCtx::i32},    {"i64", &TypeCtx::i64},
      {"u8", &TypeCtx::u8},       {"u16", &TypeCtx::u16},     {"u32", &TypeCtx::u32},    {"u64", &TypeCtx::u64},
      {"usize", &TypeCtx::usize}, {"isize", &TypeCtx::isize}, {"f32", &TypeCtx::f32},    {"f64", &TypeCtx::f64},
      {"bool", &TypeCtx::boolT},  {"void", &TypeCtx::voidT},  {"string", &TypeCtx::string}, {"type", &TypeCtx::meta},
      {"int", &TypeCtx::i32},     {"char", &TypeCtx::u8}}; // C spellings used by several RFC examples
  auto i = k.find(n);
  return i == k.end() ? nullptr : this->*i->second;
}

Type *TypeCtx::ptr(Type *elem, Own own, bool mut, bool nullable) {
  Type t;
  t.k = TK::Ptr;
  t.elem = elem;
  t.own = own;
  t.mut = own == Own::Borrowed && mut;
  t.nullable = own == Own::Raw || nullable;
  return intern(std::move(t));
}
Type *TypeCtx::slice(Type *elem, Own own, bool mut) {
  Type t;
  t.k = TK::Slice;
  t.elem = elem;
  t.own = own;
  t.mut = own == Own::Borrowed && mut;
  return intern(std::move(t));
}
Type *TypeCtx::array(Type *elem, uint64_t n) {
  Type t;
  t.k = TK::Array;
  t.elem = elem;
  t.count = n;
  return intern(std::move(t));
}
Type *TypeCtx::array(Type *elem, Type *length) {
  length = shallow(length);
  if (length->k != TK::Infer)
    return length->k == TK::Number ? array(elem, length->count) : error;
  Type t;
  t.k = TK::Array;
  t.elem = elem;
  t.args = {length};
  return intern(std::move(t));
}
Type *TypeCtx::unsized(Type *elem) {
  Type t;
  t.k = TK::Unsized;
  t.elem = elem;
  return intern(std::move(t));
}
Type *TypeCtx::number(uint64_t n) {
  Type t;
  t.k = TK::Number;
  t.count = n;
  return intern(std::move(t));
}
Type *TypeCtx::fn(std::vector<Type *> params, Type *ret) {
  Type t;
  t.k = TK::Fn;
  t.args = std::move(params);
  t.elem = ret;
  return intern(std::move(t));
}
Type *TypeCtx::closure(std::vector<Type *> params, Type *ret, ClosureKind k) {
  Type t;
  t.k = TK::Closure;
  t.args = std::move(params);
  t.elem = ret;
  t.own = k == ClosureKind::Owned || k == ClosureKind::Once ? Own::Owned : Own::Borrowed;
  t.mut = k == ClosureKind::Mut;
  t.nullable = k == ClosureKind::Once;
  return intern(std::move(t));
}
Type *TypeCtx::nominal(TK k, Decl *d, Module *m, std::vector<Type *> args) {
  Type t;
  t.k = k;
  t.decl = d;
  t.mod = m;
  t.args = std::move(args);
  return intern(std::move(t));
}
Type *TypeCtx::infer() {
  vars_.push_back(std::make_unique<Type>());
  vars_.back()->k = TK::Infer;
  vars_.back()->id = vars_.size();
  return vars_.back().get();
}
Type *TypeCtx::withOwn(Type *t, Own own, bool mut) {
  return t->k == TK::Slice ? slice(t->elem, own, mut) : ptr(t->elem, own, mut, t->own != Own::Raw && t->nullable);
}
Type *TypeCtx::withNull(Type *t, bool n) { return ptr(t->elem, t->own, t->mut, n); }

Type *TypeCtx::complete(Type *t) {
  if (t->isNominal() && !t->completed && !t->completing) {
    t->completing = true;
    completer(t);
    t->completing = false;
    t->completed = true;
  }
  return t;
}

Type *TypeCtx::shallow(Type *t) {
  while (t->k == TK::Infer && t->bound)
    t = t->bound;
  if (t->k == TK::Array && !t->args.empty() && shallow(t->args[0])->k != TK::Infer)
    return array(t->elem, t->args[0]);
  return t;
}

Type *TypeCtx::resolve(Type *t) {
  t = shallow(t);
  if (!t->elem && t->args.empty())
    return t;
  if (t->k == TK::Array && !t->args.empty())
    return array(resolve(t->elem), t->args[0]);
  Type *elem = t->elem ? resolve(t->elem) : nullptr;
  std::vector<Type *> args;
  bool same = elem == t->elem;
  for (auto *a : t->args) {
    args.push_back(resolve(a));
    same &= args.back() == a;
  }
  if (same)
    return t;
  Type n;
  n.k = t->k;
  n.own = t->own;
  n.mut = t->mut;
  n.nullable = t->nullable;
  n.elem = elem;
  n.count = t->count;
  n.args = std::move(args);
  n.decl = t->decl;
  n.mod = t->mod;
  return intern(std::move(n));
}

bool TypeCtx::hasInfer(Type *t) {
  t = shallow(t);
  if (t->k == TK::Infer)
    return true;
  if (t->elem && hasInfer(t->elem))
    return true;
  return std::any_of(t->args.begin(), t->args.end(), [&](Type *a) { return hasInfer(a); });
}

bool TypeCtx::occurs(Type *v, Type *in) {
  in = shallow(in);
  if (in == v)
    return true;
  if (in->elem && occurs(v, in->elem))
    return true;
  return std::any_of(in->args.begin(), in->args.end(), [&](Type *a) { return occurs(v, a); });
}

void TypeCtx::rollback(size_t m) {
  while (trail_.size() > m) {
    trail_.back()->bound = nullptr;
    trail_.pop_back();
  }
}

bool TypeCtx::unify(Type *a, Type *b) {
  size_t m = mark();
  if (unify1(a, b))
    return true;
  rollback(m);
  return false;
}

bool TypeCtx::unify1(Type *a, Type *b) {
  a = shallow(a);
  b = shallow(b);
  if (a == b)
    return true;
  if (b->k == TK::Infer)
    std::swap(a, b);
  if (a->k == TK::Infer) {
    if (occurs(a, b) || b->k == TK::Never || b->k == TK::Null)
      return false;
    a->bound = b;
    trail_.push_back(a);
    return true;
  }
  if (a->k == TK::Error || b->k == TK::Error)
    return true;
  if (a->k == TK::Array && b->k == TK::Array && a->args.size() + b->args.size() > 0) {
    auto length = [&](Type *t) { return t->args.empty() ? number(t->count) : t->args[0]; };
    return unify1(length(a), length(b)) && unify1(a->elem, b->elem);
  }
  if (a->k != b->k || a->decl != b->decl || a->own != b->own || a->mut != b->mut || a->nullable != b->nullable ||
      a->count != b->count || a->bits != b->bits || a->isSigned != b->isSigned || a->isSize != b->isSize ||
      a->args.size() != b->args.size() || !a->elem != !b->elem)
    return false;
  if (a->elem && !unify1(a->elem, b->elem))
    return false;
  for (size_t i = 0; i < a->args.size(); i++)
    if (!unify1(a->args[i], b->args[i]))
      return false;
  return true;
}

Type *TypeCtx::strip(Type *t) {
  t = shallow(t);
  while (t->k == TK::Alias)
    t = shallow(complete(t)->base);
  return t;
}

// Applies `f` to every type stored by value inside t (not through pointers).
template <class F> static bool anyPart(TypeCtx &c, Type *t, F f) {
  t = c.shallow(t);
  if (f(t))
    return true;
  if (t->k == TK::Array)
    return anyPart(c, t->elem, f);
  if (!t->isNominal() || t->completing)
    return false;
  c.complete(t);
  t->completing = true; // guards against recursive by-value types
  bool r = false;
  for (auto &x : t->fields)
    r = r || anyPart(c, x.type, f);
  for (auto &v : t->variants)
    for (auto *p : v.payload)
      r = r || anyPart(c, p, f);
  t->completing = false;
  return r;
}

bool TypeCtx::isCopy(Type *t) {
  return !anyPart(*this, t, [&](Type *x) {
    return (x->isPtrLike() && (x->own == Own::Owned || (x->own == Own::Borrowed && x->mut))) || x->k == TK::Infer || isAtomic(x) ||
           (x->k == TK::Closure && x->closure() != ClosureKind::Shared);
  });
}
bool TypeCtx::hasAtomic(Type *t) {
  return anyPart(*this, t, [&](Type *x) { return isAtomic(x); });
}
bool TypeCtx::isShared(Type *t) {
  t = strip(t);
  if (t->k == TK::Array)
    return isShared(t->elem);
  if (t->k != TK::Struct || isAtomic(t) || t->decl == mutexDecl)
    return t->k == TK::Struct;
  complete(t);
  return !t->fields.empty() && std::all_of(t->fields.begin(), t->fields.end(), [&](FieldT &f) { return isShared(f.type); });
}
bool TypeCtx::needsFree(Type *t) {
  return anyPart(*this, t, [](Type *x) { return (x->isPtrLike() || x->k == TK::Closure) && x->own == Own::Owned; });
}
// Borrows may also sit in memory that the value owns.
bool TypeCtx::hasBorrow(Type *t) {
  return anyPart(*this, t, [&](Type *x) {
    if (x->k == TK::Closure)
      return x->closure() != ClosureKind::Once;
    return x->isPtrLike() && (x->own == Own::Borrowed || (x->own == Own::Owned && hasBorrow(x->elem)));
  });
}
bool TypeCtx::runs(Type *t) {
  return anyPart(*this, t, [&](Type *x) {
    if (x->k == TK::Closure)
      return x->closure() == ClosureKind::Mut || x->closure() == ClosureKind::Owned;
    return x->isPtrLike() && (x->own == Own::Owned || (x->own == Own::Borrowed && x->mut)) && runs(x->elem);
  });
}
bool TypeCtx::stores(Type *t) {
  return anyPart(*this, t, [&](Type *x) {
    return x->isPtrLike() && ((x->own == Own::Borrowed && x->mut && hasBorrow(x->elem)) ||
                              (x->own == Own::Owned && stores(x->elem)));
  });
}
// Adds the types found inside t, following owned pointers and, depending on
// `borrows`, no borrowed ones (0), only mutable ones (1) or all of them (2). `pointees` receives what the borrows lead to.
static void collect(TypeCtx &c, Type *t, int borrows, std::set<Type *> &seen, std::set<Type *> *pointees) {
  t = c.strip(t);
  if (!seen.insert(t).second)
    return;
  if (t->isPtrLike()) {
    if (t->own == Own::Owned || (t->own == Own::Borrowed && borrows >= (t->mut ? 1 : 2))) {
      if (pointees && t->own == Own::Borrowed)
        pointees->insert(c.strip(t->elem));
      collect(c, t->elem, borrows, seen, pointees);
    } else if (t->own == Own::Raw) {
      collect(c, t->elem, borrows, seen, pointees);
    }
    return;
  }
  if (t->k == TK::Array)
    return collect(c, t->elem, borrows, seen, pointees);
  if (!t->isNominal())
    return;
  c.complete(t);
  for (auto *a : t->args) // may be stored in raw memory, as in a HashMap
    collect(c, a, borrows, seen, pointees);
  for (auto &f : t->fields)
    collect(c, f.type, borrows, seen, pointees);
  for (auto &v : t->variants)
    for (auto *p : v.payload)
      collect(c, p, borrows, seen, pointees);
}
bool TypeCtx::canPointInto(Type *to, Type *from, bool through, bool other) {
  std::set<Type *> seen, pointees, inside;
  collect(*this, to, 2, seen, &pointees);
  collect(*this, from, through ? 2 : 0, inside, nullptr);
  if (other && std::any_of(seen.begin(), seen.end(), [](Type *t) { return t->k == TK::Closure; }))
    return true; // the closure may have captured anything
  auto plain = [&](Type *t) { t = strip(t); return t->k == TK::Int || t->k == TK::Void; };
  auto any = [&](Type *t) { // may be or contain anything
    return t->k == TK::Infer || t->k == TK::Dynamic || (other && (t->k == TK::Closure || t->k == TK::Void || t->k == TK::RawUnion)) || t->k == TK::Error ||
           (t->isPtrLike() && t->own == Own::Raw && plain(t->elem)); // as in an Arena
  };
  if (pointees.empty())
    return false;
  if (std::any_of(inside.begin(), inside.end(), any))
    return true;
  return std::any_of(pointees.begin(), pointees.end(), [&](Type *t) { return inside.count(t) || any(t) || (t->k == TK::Int && t->bits == 8 && inside.count(string)); });
}
bool TypeCtx::mayLend(Type *from, Type *to) {
  std::set<Type *> seen, inside;
  collect(*this, to, 2, seen, nullptr);
  collect(*this, from, 1, inside, nullptr);
  auto opaque = [](Type *t) { return t->k == TK::Closure || t->k == TK::Dynamic || t->k == TK::Infer || t->k == TK::Error || (t->isPtrLike() && t->own == Own::Raw); };
  if (std::any_of(seen.begin(), seen.end(), opaque) || std::any_of(inside.begin(), inside.end(), opaque))
    return true;
  // A slice needs several values in a row: a lone u8 cannot become an array<u8>.
  std::set<Type *> rows;
  for (Type *t : inside)
    if (t->k == TK::Array || (t->k == TK::Slice && (t->own != Own::Borrowed || t->mut)) || (t->k == TK::Ptr && t->own == Own::Owned))
      rows.insert(strip(t->elem));
  return std::any_of(seen.begin(), seen.end(), [&](Type *t) {
    if (!t->isPtrLike() || t->own != Own::Borrowed)
      return false;
    Type *e = strip(t->elem);
    return e->k == TK::Void || (t->k == TK::Slice ? rows : inside).count(e);
  });
}
bool TypeCtx::leadsTo(Type *t, Type *part) {
  std::set<Type *> inside;
  collect(*this, t, 1, inside, nullptr);
  return inside.count(strip(part)) || std::any_of(inside.begin(), inside.end(), [](Type *t) { return t->k == TK::Closure || (t->isPtrLike() && t->own == Own::Raw); });
}
bool TypeCtx::zeroValid(Type *t) {
  t = strip(t);
  complete(t);
  if (t->completing)
    return true;
  t->completing = true;
  bool r = true;
  switch (t->k) {
  case TK::Fn: case TK::Closure: case TK::Infer: r = false; break;
  case TK::Ptr: r = t->nullable || t->own == Own::Raw; break;
  case TK::Array: r = zeroValid(t->elem); break;
  case TK::Enum:
    r = std::any_of(t->variants.begin(), t->variants.end(), [](VariantT &v) { return v.value == 0; });
    break;
  case TK::Struct:
    for (auto &f : t->fields)
      r = r && zeroValid(f.type);
    break;
  case TK::Union: // zero selects the first variant
    r = !t->variants.empty();
    if (r)
      for (auto *p : t->variants[0].payload)
        r = r && zeroValid(p);
    break;
  default: break;
  }
  t->completing = false;
  return r;
}
bool TypeCtx::zeroable(Type *t) { return !needsFree(t) && zeroValid(t); }


uint64_t TypeCtx::alignment(const Attr &a) {
  uint64_t n = a.args.size() == 1 && a.args[0].value->kind == Expr::Int ? a.args[0].value->ival : 0;
  return (n & (n - 1)) || n > 65536 ? 0 : n;
}

Layout TypeCtx::layout(Type *t) {
  t = strip(t);
  const unsigned p = pointerSize;
  // Sizes saturate just above maxSize; lowering reports types that reach it.
  auto capped = [this](unsigned __int128 n) { return n > maxSize ? maxSize + 1 : (uint64_t)n; };
  auto alignTo = [this](uint64_t n, uint64_t a) { return n > maxSize ? n : (n + a - 1) / a * a; };
  auto seq = [&](auto &items, auto get, bool packed) {
    Layout l;
    for (auto &i : items) {
      Layout f = layout(get(i));
      if (packed)
        f.align = 1;
      l.size = capped((unsigned __int128)alignTo(l.size, f.align) + f.size);
      l.align = std::max(l.align, f.align);
    }
    return l;
  };
  switch (t->k) {
  case TK::Bool: return {1, 1};
  case TK::Int: case TK::Float: return {t->bits / 8u, t->bits / 8u};
  case TK::String: case TK::Slice: return {2 * p, p};
  case TK::Ptr: return {isFat(t) ? 2 * p : p, p};
  case TK::Fn: return {p, p};
  case TK::Closure: return {kCaptureOffset + kCaptureSize, 8};
  case TK::Array: {
    Layout e = layout(t->elem);
    return {capped((unsigned __int128)e.size * t->count), e.align};
  }
  case TK::Enum: return layout(complete(t)->base);
  case TK::Struct: {
    complete(t);
    Layout l = seq(t->fields, [](FieldT &f) { return f.type; }, t->decl->attr("packed"));
    if (auto *a = t->decl->attr("aligned"))
      l.align = std::max(l.align, alignment(*a));
    l.size = alignTo(l.size, l.align);
    return l;
  }
  case TK::RawUnion: {
    Layout l;
    for (auto &f : complete(t)->fields) {
      Layout x = layout(f.type);
      l.size = std::max(l.size, x.size);
      l.align = std::max(l.align, x.align);
    }
    l.size = alignTo(l.size, l.align);
    return l;
  }
  case TK::Union: { // { i32 tag; union { payloads } } as laid out by C
    Layout in;
    for (auto &v : complete(t)->variants) {
      Layout x = seq(v.payload, [](Type *q) { return q; }, false);
      x.size = alignTo(x.size, x.align);
      in.size = std::max(in.size, x.size);
      in.align = std::max(in.align, x.align);
    }
    Layout l;
    l.align = std::max<uint64_t>(4, in.align);
    l.size = capped(alignTo(capped((unsigned __int128)alignTo(4, in.align) + in.size), l.align));
    return l;
  }
  default: return {0, 1};
  }
}

std::string TypeCtx::str(Type *t) {
  t = shallow(t);
  auto list = [&](std::vector<Type *> &v) {
    std::string s;
    for (auto *a : v)
      s += (s.empty() ? "" : ", ") + str(a);
    return s;
  };
  std::string q;
  if (t->isPtrLike())
    q = t->own == Own::Owned ? "@owned " : t->own == Own::Raw ? "@raw " : t->own == Own::Unspec ? ""
        : t->mut ? "@mut @borrowed " : "@borrowed ";
  switch (t->k) {
  case TK::Error: return "<error>";
  case TK::Infer: return "_";
  case TK::Never: return "never";
  case TK::Void: return "void";
  case TK::Bool: return "bool";
  case TK::Int: return std::string(t->isSigned ? "i" : "u") + (t->isSize ? "size" : std::to_string(t->bits));
  case TK::Float: return "f" + std::to_string(t->bits);
  case TK::String: return "string";
  case TK::Null: return "null";
  case TK::Meta: return "type";
  case TK::Ptr: {
    std::string e = str(t->elem);
    if (auto k = shallow(t->elem)->k; k == TK::Fn || k == TK::Closure)
      e = "(" + e + ")";
    return q + e + "*" + (t->nullable && t->own != Own::Raw ? "?" : "");
  }
  case TK::Slice: return q + "array<" + str(t->elem) + ">";
  case TK::Array: return str(t->elem) + "[" + (t->args.empty() ? std::to_string(t->count) : str(t->args[0])) + "]";
  case TK::Unsized: return str(t->elem) + "[]";
  case TK::Fn: return "fn(" + list(t->args) + ") -> " + str(t->elem);
  case TK::Closure: {
    static const char *const kind[] = {"", "@mut ", "@owned ", "@move "};
    return kind[(int)t->closure()] + ("closure(" + list(t->args) + ") -> ") + str(t->elem);
  }
  case TK::Number: return std::to_string(t->count);
  default: {
    std::vector<Type *> as = t->args; // without those that are what they would be anyway
    while (!as.empty()) {
      auto &def = t->decl->generics[as.size() - 1].def;
      Type *last = shallow(as.back());
      if (!def || def->kind != TypeExpr::Path || !last->decl || !last->args.empty() || def->path.back() != last->decl->name)
        break;
      as.pop_back();
    }
    return t->decl->name + (as.empty() ? "" : "<" + list(as) + ">");
  }
  }
}

std::string TypeCtx::mangle(Type *t) {
  std::string s = str(t), o;
  for (char c : s) {
    if (isalnum((unsigned char)c))
      o += c;
    else if (c == '*')
      o += "p";
    else if (c == '?')
      o += "n";
    else if (!o.empty() && o.back() != '_')
      o += '_';
  }
  while (!o.empty() && o.back() == '_')
    o.pop_back();
  return o;
}

} // namespace c30
