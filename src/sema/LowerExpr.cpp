// Lowering: expressions, calls and conversions.
#include "sema/Lower.h"
#include <algorithm>
#include <cstring>

namespace c30 {
using namespace mir;

static const std::set<std::string> kBuiltins = {"printf",    "panic",     "assert",        "assert_eq", "assert_ne",
                                                "assert_ok", "assert_err", "static_assert", "bitcast",   "drop",
                                                "needs_free", "has_borrow", "can_drop", "format",    "arch",          "os",        "feature"};

void Lowerer::mismatch(Type *want, Type *have, Loc l, const char *what) {
  if (tc.shallow(want)->k == TK::Error || tc.shallow(have)->k == TK::Error)
    return;
  auto &r = d.error(l, "E0304", "expected " + tc.str(want) + ", found " + tc.str(have));
  if (what)
    r.label = what;
  Type *w = tc.strip(want), *h = tc.strip(have);
  bool wn = w->k == TK::Int || w->k == TK::Float, hn = h->k == TK::Int || h->k == TK::Float;
  if (wn && hn)
    r.help("there are no implicit conversions; write '(" + tc.str(want) + ")' in front of the value");
}

// Implicit conversions. Numbers never convert (RFC-0003 §14); pointers may
// only lose capabilities.
Lowerer::Val Lowerer::coerce(Val v, Type *to, Loc l, const char *what) {
  Type *from = tc.shallow(v.ty);
  to = tc.shallow(to);
  if (from == to)
    return v;
  if (from->k == TK::Error || to->k == TK::Error || from->k == TK::Never) {
    v.ty = to;
    if (from->k == TK::Never)
      v.op = constant({}, to);
    return v;
  }
  if (tc.isAtomic(to) && !tc.isAtomic(from) && from->k != TK::Infer) { // its first value
    v = coerce(v, to->args[0], l, what);
    if (tc.shallow(v.ty)->k == TK::Error)
      return v;
    Rvalue r;
    r.k = Rvalue::Agg;
    r.ops = {v.op};
    return fromRvalue(r, to, l);
  }
  auto convert = [&](CastK k) {
    Rvalue r;
    r.k = Rvalue::Cast;
    r.cast = k;
    r.a = v.op;
    Mutability m = v.m;
    v = fromRvalue(r, to, l);
    v.m = m;
    return v;
  };
  // Constant strings end with a zero byte in memory, as C functions expect.
  if (from->k == TK::String && v.op.k == Operand::Const && to->k == TK::Ptr && to->own == Own::Raw && tc.strip(to->elem) == tc.u8) {
    PlaceV data;
    data.p = toPlace(v, l).with(Proj::Field, 0);
    data.ty = to;
    return use(data, l);
  }
  if (from->k == TK::Null) {
    if (to->k == TK::Infer) {
      d.error(l, "E0301", "unable to infer a pointer type from 'null'");
      return errorVal();
    }
    if (to->k == TK::Ptr && to->nullable)
      return constVal(Value::of(Value::Null), to);
    if (to->k == TK::Ptr) {
      d.error(l, "E0405", "null given where " + tc.str(to) + " is required")
          .help("a pointer that may be null has type " + tc.str(tc.withNull(to, true)));
      return errorVal();
    }
    mismatch(to, from, l, what);
    return errorVal();
  }
  // The bytes of a string can be lent like those of an array.
  if (from->k == TK::String && to->k == TK::Slice && to->own == Own::Borrowed && !to->mut && tc.unify(to->elem, tc.u8))
    return convert(CastK::Ptr);
  if (from->k == TK::Ptr && tc.isFat(to) && !tc.isFat(from)) {
    Type *t = tc.shallow(from->elem);
    Decl *protocol = tc.shallow(tc.strip(to)->elem)->decl;
    if (tc.hasInfer(t)) {
      d.error(l, "E0301", "unable to infer which type should become " + tc.str(to)).note("the compiler got as far as " + tc.str(from));
      return errorVal();
    }
    if (!P.implements(t, protocol)) {
      mismatch(to, from, l, what);
      d.last().note(protocol->nameLoc, tc.str(t) + " does not implement this protocol");
      return errorVal();
    }
    // Everything else about the pointer converts as usual.
    v = coerce(v, tc.ptr(t, to->own, to->mut, to->nullable), l, what);
    if (tc.shallow(v.ty)->k == TK::Error)
      return v;
    if (tc.hasBorrow(t)) {
      d.error(l, "E0509", tc.str(t) + " contains borrows, which " + tc.str(to) + " would hide")
          .help("use a generic function with the bound '<T: " + protocol->name + ">' instead");
      return errorVal();
    }
    if (to->own == Own::Owned && !canRelease(t)) {
      d.error(l, "E0509", "the compiler does not know how to release " + tc.str(t) + " through " + tc.str(to))
          .help("give the type a 'fn drop(Self self)' method");
      return errorVal();
    }
    return convert(CastK::Dynamic);
  }
  // Literals keep the type they were given, so nothing else to do for them.
  if (from->isPtrLike() && to->isPtrLike()) {
    // &array to a slice
    if (from->k == TK::Ptr && to->k == TK::Slice && from->own == Own::Borrowed && to->own == Own::Borrowed) {
      Type *arr = tc.strip(from->elem);
      if (arr->k == TK::Array && tc.unify(arr->elem, to->elem)) {
        if (to->mut && !from->mut) {
          d.error(l, "E2004", "a mutable borrow is required").help("write '&mut' instead of '&'");
          return errorVal();
        }
        return convert(CastK::ArrayToSlice);
      }
    }
    if (from->k == to->k && (tc.shallow(from->elem) == tc.shallow(to->elem) || tc.unify(from->elem, to->elem))) {
      bool nullOk = from->k == TK::Slice || to->nullable || !from->nullable;
      if (from->own == Own::Raw) {
        if (to->own != Own::Raw) {
          d.error(l, "E0413", "a raw pointer does not convert to " + tc.str(to) + " implicitly")
              .help("write '(" + tc.str(to) + ")' in an 'unsafe' block to vouch for it");
          return errorVal();
        }
        return v;
      }
      if (to->own == Own::Raw) {
        if (from->own == Own::Owned) {
          d.error(l, "E0413", "converting an owned pointer to a raw one gives up its ownership")
              .help("cast explicitly, or borrow it first with '&*'");
          return errorVal();
        }
        needUnsafe(l, "using a borrow as a raw pointer");
        return convert(CastK::Ptr);
      }
      if (to->own == Own::Owned) {
        if (from->own != Own::Owned) {
          d.error(l, "E0414", "expected an owned pointer, found " + tc.str(from))
              .note("a borrow does not carry the right to free or keep the value");
          return errorVal();
        }
      } else if (from->own == Own::Owned || (from->mut && !to->mut)) { // borrow for the duration of the use
        if (to->mut && v.m == Mutability::Shared) {
          d.error(l, "E2004", "cannot borrow through a shared reference as mutable");
          return errorVal();
        }
        Rvalue r;
        r.k = Rvalue::Ref;
        r.reborrow = true;
        r.mut = to->mut;
        r.place = toPlace(v, l).with(Proj::Deref);
        Mutability m = v.m;
        v = fromRvalue(r, from->k == TK::Slice ? to : tc.withNull(to, from->nullable), l);
        v.m = m;
        from = tc.shallow(v.ty);
        if (from == to)
          return v;
      } else if (to->mut && !from->mut) {
        d.error(l, "E2004", "a mutable borrow is required, found " + tc.str(from))
            .help("borrow with '&mut', and declare parameters '@mut @borrowed'");
        return errorVal();
      }
      if (from->k == TK::Ptr && from->nullable != to->nullable)
        return convert(nullOk ? CastK::ToNullable : CastK::ToNonNull);
      return v;
    }
  }
  if (to->k == TK::Closure && (from->k == TK::Fn || from->k == TK::Closure))
    return toClosure(v, to, l, what);
  if (tc.unify(from, to)) {
    v.ty = v.op.ty = to;
    return v;
  }
  mismatch(to, from, l, what);
  if (to->k == TK::Fn && from->k == TK::Closure)
    d.last().help("only a closure that captures nothing can be used as a function pointer");
  return errorVal();
}

Lowerer::Val Lowerer::exprTo(const Expr &e, Type *to, const char *what) {
  return coerce(expr(e, to), to, e.loc, what);
}

Lowerer::Val Lowerer::expr(const Expr &e, Type *want) {
  if (want && tc.isAtomic(want)) // usually given its first value
    want = tc.shallow(want)->args[0];
  if (want && tc.isFat(want)) // usually converted from a pointer to another type
    want = nullptr;
  Val v = expr1(e, want);
  v.op.ty = v.ty;
  return v;
}

// --- names ---

Lowerer::PathRes Lowerer::resolvePath(const Expr &e, Type *want, bool quiet) {
  PathRes r;
  auto &path = e.path;
  const std::string &first = path[0].name;
  auto unknown = [&](const std::string &n) {
    if (quiet)
      return r;
    if (hidden.count(n) && path.size() == 1)
      d.error(e.loc, "E1604", "'" + n + "' is not known at compile time");
    else
      P.explainMissing(d.error(e.loc, "E0319", "unknown name '" + n + "'"), mod, n);
    r.type = tc.error;
    return r;
  };
  auto method = [&](Type *t, const PathSeg &seg) {
    t = tc.shallow(t);
    if (t->k == TK::Error) {
      r.type = tc.error;
      return r;
    }
    if (t->k == TK::Int && (seg.name == "MAX" || seg.name == "MIN")) { // RFC-0021 §10.1
      __int128 hi = ((__int128)1 << (t->bits - t->isSigned)) - 1;
      r.k = PathRes::Const;
      r.value = Value::integer(seg.name == "MAX" ? hi : t->isSigned ? -hi - 1 : 0);
      r.type = t;
      return r;
    }
    if (t->k == TK::Enum || t->k == TK::Union) {
      tc.complete(t);
      for (size_t i = 0; i < t->variants.size(); i++)
        if (t->variants[i].name == seg.name) {
          r.k = PathRes::Variant;
          r.type = t;
          r.variant = i;
          return r;
        }
    }
    if (P.findMethod(t, seg.name, r.fn)) {
      std::vector<Type *> own;
      for (size_t i = r.fn.impl->generics.size(); i < r.fn.env.types.size(); i++)
        own.push_back(r.fn.env.types[i].second);
      explicitArgs(own, seg.args, *r.fn.decl, e.loc);
      if (!quiet && r.fn.impl->kind == Decl::Impl && r.fn.impl->protocol.empty() && !r.fn.decl->exported && r.fn.mod != mod)
        d.error(e.loc, "E0602", "method '" + seg.name + "' is private to module '" + r.fn.mod->name + "'")
            .help("mark it 'export' to use it from other modules");
      r.k = PathRes::Fn;
      return r;
    }
    if (std::string why = P.unmetBound(); !quiet) {
      auto &x = d.error(e.loc, "E0320", "'" + tc.str(t) + "' has no " + (t->k == TK::Enum || t->k == TK::Union ? "variant or " : "") +
                                  "function named '" + seg.name + "'");
      if (!why.empty())
        x.note(why);
    }
    r.type = tc.error;
    return r;
  };
  if (path.size() == 1) {
    int v = lookupVar(first);
    if (v >= 0) {
      r.k = PathRes::Local;
      r.local = v;
      r.type = B.locals[v].ty;
      return r;
    }
    if (outer_ && isVar(first)) {
      r.k = PathRes::Capture;
      r.local = capture(first, e.loc);
      r.type = captured_[r.local].inside.ty;
      return r;
    }
    if (auto *c = env.findConst(first)) {
      r.k = PathRes::Const;
      r.value = c->first;
      r.type = c->second;
      return r;
    }
  }
  // A type of any spelling, then a module qualifier, then plain names.
  size_t at = 0;
  Module *owner = mod;
  Decl *decl = nullptr;
  Type *t = first == "Self" && env.self ? env.self : env.findType(first);
  if (t && path.size() == 1 && tc.shallow(t)->k == TK::Number) {
    r.k = PathRes::Const;
    r.value = Value::integer(tc.shallow(t)->count);
    r.type = tc.usize;
    return r;
  }
  if (!t)
    t = tc.prim(first);
  if (!t && path.size() > 1) {
    size_t used = 0;
    if (Module *m = P.findImport(mod, path, used)) {
      at = used;
      decl = P.lookupIn(m, mod, path[at].name, e.loc, quiet);
      if (!decl) {
        unknown(path[at].name + "' in module '" + m->name);
        if (!quiet)
          P.explainMissing(d.last(), m, path[at].name);
        return r;
      }
      owner = P.ownerOf(decl);
    }
  }
  if (!t && !decl) {
    decl = P.lookup(mod, first, owner, e.loc, quiet);
    if (path.size() == 1 && (!decl || owner->isPrelude || owner->isLegacy) && kBuiltins.count(first) && !(mod->isPrelude && decl)) {
      r.k = PathRes::Builtin;
      r.name = first;
      return r;
    }
    if (!decl && path.size() == 1) { // Ok, Err, Some, None
      for (auto *u : {"Result", "Option"}) {
        Decl *ud = P.prelude()->symbols.at(u);
        for (size_t i = 0; i < ud->fields.size(); i++)
          if (ud->fields[i].name == first) {
            Type *w = want ? tc.strip(want) : nullptr;
            r.k = PathRes::Variant;
            r.variant = i;
            r.type = w && w->decl == ud ? w
                                        : P.nominalType(ud, P.prelude(), {}, {mod, &env, PtrDefault::Raw, true}, e.loc);
            return r;
          }
      }
    }
    if (!decl)
      return unknown(first);
  }
  if (decl) {
    switch (decl->kind) {
    case Decl::Struct: case Decl::Enum: case Decl::Union: case Decl::RawUnion: case Decl::Alias:
      t = P.nominalType(decl, owner, path[at].args, {mod, &env, PtrDefault::Required, true, true}, e.loc);
      break;
    case Decl::Fn: {
      r.k = PathRes::Fn;
      r.fn = P.genericRef(decl, owner);
      std::vector<Type *> own;
      for (auto &g : r.fn.env.types)
        own.push_back(g.second);
      explicitArgs(own, path[at].args, *decl, e.loc);
      break;
    }
    case Decl::Const: {
      auto c = P.constant(decl, owner);
      r.k = PathRes::Global;
      r.decl = decl;
      r.mod = owner;
      r.value = c.first;
      r.type = c.second;
      break;
    }
    case Decl::Static:
      r.k = PathRes::Static;
      r.decl = decl;
      r.mod = owner;
      r.type = P.resolveType(*decl->type, {owner, nullptr, PtrDefault::Required, false});
      break;
    default:
      if (!quiet)
        d.error(e.loc, "E0321", "'" + decl->name + "' cannot be used as a value");
      r.type = tc.error;
      return r;
    }
  }
  if (t) {
    if (at + 1 == path.size()) {
      r.k = PathRes::TypeName;
      r.type = t;
      return r;
    }
    if (at + 2 == path.size())
      return method(t, path[at + 1]);
  } else if (at + 1 == path.size()) {
    return r;
  }
  r.k = PathRes::None;
  std::string full;
  for (auto &s : path)
    full += (full.empty() ? "" : "::") + s.name;
  return unknown(full);
}

Lowerer::Val Lowerer::variantValue(Type *u, int idx, const Expr *callE, Type *want, Loc l) {
  Type *w = want ? tc.strip(want) : nullptr;
  if (w && w->decl == tc.shallow(u)->decl)
    u = w;
  u = tc.shallow(u);
  tc.complete(u);
  auto &v = u->variants[idx];
  if (u->k == TK::Enum) {
    if (callE)
      d.error(l, "E0322", "enum variant '" + v.name + "' does not take a value");
    return constVal(Value::integer(v.value), u);
  }
  size_t given = callE ? callE->args.size() : 0;
  if (given != v.payload.size()) {
    d.error(l, "E0322", "variant '" + v.name + "' takes " + std::to_string(v.payload.size()) + " value" +
                            (v.payload.size() == 1 ? "" : "s") + ", but " + std::to_string(given) + " given");
    return errorVal();
  }
  Rvalue r;
  r.k = Rvalue::Agg;
  r.variant = idx;
  bool bad = false;
  for (size_t i = 0; i < given; i++) {
    Val x = exprTo(*callE->args[i].value, v.payload[i], nullptr);
    bad |= tc.shallow(x.ty)->k == TK::Error;
    r.ops.push_back(i + 1 < given ? pinned(x, l).op : x.op);
  }
  return bad ? errorVal() : fromRvalue(std::move(r), u, l);
}

Lowerer::Val Lowerer::pathValue(const Expr &e, Type *want) {
  PathRes r = resolvePath(e, want);
  switch (r.k) {
  case PathRes::Const:
    return constVal(r.value, r.type);
  case PathRes::Global:
    if (tc.strip(r.type)->k == TK::Array || tc.strip(r.type)->k == TK::Struct)
      break;
    return constVal(r.value, r.type);
  case PathRes::Local: case PathRes::Capture: case PathRes::Static:
    break;
  case PathRes::Variant:
    return variantValue(r.type, r.variant, nullptr, want, e.loc);
  case PathRes::TypeName:
    return constVal(Value::typeValue(r.type), tc.meta);
  case PathRes::Builtin:
    d.error(e.loc, "E0321", "'" + r.name + "' can only be called");
    return errorVal();
  case PathRes::Fn: {
    if (!r.fn.decl->body && !r.fn.decl->isExtern && r.fn.mod->isPrelude) {
      d.error(e.loc, "E0321", "'" + r.fn.decl->name + "' can only be called");
      return errorVal();
    }
    for (auto &t : r.fn.env.types)
      if (tc.hasInfer(t.second)) {
        d.error(e.loc, "E0301", "a generic function needs explicit type arguments to be used as a value");
        return errorVal();
      }
    for (auto &t : r.fn.env.types)
      t.second = tc.resolve(t.second);
    if (r.fn.decl->isExtern || r.fn.decl->isUnsafe)
      needUnsafe(e.loc, "taking the address of an unsafe function");
    for (auto &p : r.fn.decl->params)
      if (p.isComptime) {
        d.error(e.loc, "E0323", "a function with comptime parameters cannot be used as a value");
        return errorVal();
      }
    Signature s = P.signature(r.fn);
    Value v = Value::of(Value::Fn);
    v.fn = P.instance(r.fn);
    return constVal(v, tc.fn(s.params, s.ret));
  }
  case PathRes::None:
    return errorVal();
  }
  return use(place(e), e.loc);
}

// --- places ---

static bool isPlaceKind(const Expr &e) {
  return e.kind == Expr::Path || e.kind == Expr::Member || e.kind == Expr::Index || e.kind == Expr::Deref;
}

Lowerer::PlaceV Lowerer::deref(PlaceV base, Loc l) {
  Type *t = tc.shallow(base.ty);
  if (t->k == TK::Error)
    return {base.p, tc.error};
  if (t->k != TK::Ptr) {
    d.error(l, "E0324", tc.str(t) + " is not a pointer");
    return {base.p, tc.error};
  }
  if (tc.shallow(t->elem)->k == TK::Void) {
    d.error(l, "E0325", "cannot dereference a pointer to void");
    return {base.p, tc.error};
  }
  if (t->own == Own::Raw)
    needUnsafe(l, "dereferencing a raw pointer");
  PlaceV r{base.p.with(Proj::Deref), t->elem};
  r.at = l;
  r.captured = base.captured;
  // A shared borrow anywhere on the way makes everything behind it read-only.
  if ((t->own == Own::Borrowed && !t->mut) || (base.m == Mutability::Shared && t->own != Own::Raw)) {
    r.m = Mutability::Shared;
    r.why = base.why;
  }
  return r;
}

// Turns containers with as_slice/as_mut_slice into the slice they hold, and
// slices into their contents.
Lowerer::PlaceV Lowerer::sliceable(PlaceV b, bool forWrite, Loc l) {
  Type *t = tc.strip(b.ty);
  if (t->k == TK::Slice) {
    PlaceV r{b.p.with(Proj::Deref), tc.unsized(t->elem)};
    if (t->own == Own::Raw)
      needUnsafe(l, "using a raw slice");
    if ((t->own == Own::Borrowed && !t->mut) || (b.m == Mutability::Shared && t->own != Own::Raw))
      r.m = Mutability::Shared;
    return r;
  }
  if (t->k != TK::Struct)
    return b;
  FnRef f;
  const char *adapter = forWrite ? "as_mut_slice" : "as_slice";
  if (!P.findMethod(b.ty, adapter, f))
    return b;
  Type *ret = P.signature(f).ret;
  if (f.decl->params.size() != 1 || f.decl->params[0].name != "self" || tc.strip(ret)->k != TK::Slice) {
    d.error(l, "E0326", std::string("'") + adapter + "' must take only 'self' and return an array<T> to be used for indexing");
    return {b.p, tc.error};
  }
  if (f.decl->isUnsafe)
    needUnsafe(l, "calling an unsafe function");
  if (forWrite && !checkWritable(b, l, true))
    return {b.p, tc.error};
  Val self = refTo(b, forWrite, l);
  Inst i{};
  i.k = Inst::Call;
  i.loc = l;
  i.callee.decl = f.decl;
  i.callee.mod = f.mod;
  i.callee.impl = f.impl;
  i.callee.env = f.env;
  i.args.push_back(self.op);
  int id = temp(ret, l);
  i.dest.local = id;
  emit(std::move(i));
  PlaceV s;
  s.p.local = id;
  s.ty = ret;
  return sliceable(s, forWrite, l);
}

Operand Lowerer::elementCount(const PlaceV &p, Loc) {
  Type *t = tc.strip(p.ty);
  if (t->k == TK::Array)
    return constant(Value::integer(t->count), tc.usize);
  Operand o;
  o.k = Operand::Copy;
  o.ty = tc.usize;
  o.place = p.p;
  if (t->k == TK::Unsized)
    o.place.proj.pop_back(); // the slice itself
  o.place = o.place.with(Proj::Field, 1);
  return o;
}

Lowerer::PlaceV Lowerer::indexPlace(const Expr &e, bool forWrite) {
  PlaceV b = place(*e.a, forWrite);
  Type *t = tc.strip(b.ty);
  bool raw = t->k == TK::Ptr;
  if (raw && t->own != Own::Raw) {
    Type *in = tc.strip(t->elem);
    d.error(e.loc, "E0326", "cannot index " + tc.str(b.ty))
        .help(in->k == TK::Array || in->k == TK::Struct ? "dereference it first: '(*p)[i]'"
                                                        : "use an array<T>, which knows its length");
    return {b.p, tc.error};
  }
  if (raw) {
    needUnsafe(e.loc, "indexing a raw pointer");
    if (!P.checkComplete(t->elem, e.loc))
      return {b.p, tc.error};
  } else {
    b = sliceable(b, forWrite, e.a->loc);
  }
  t = tc.strip(b.ty);
  if (t->k == TK::Error)
    return b;
  if (!raw && t->k != TK::Array && t->k != TK::Unsized && t->k != TK::String) {
    d.error(e.loc, "E0326", "cannot index " + tc.str(b.ty));
    return {b.p, tc.error};
  }
  Val i = expr(*e.b, tc.usize);
  Type *it = tc.strip(i.ty);
  if (it->k != TK::Int) {
    if (it->k == TK::Infer && tc.unify(it, tc.usize))
      it = tc.usize;
    else {
      if (it->k != TK::Error)
        d.error(e.b->loc, "E0327", "an index must be an integer, found " + tc.str(i.ty));
      return {b.p, tc.error};
    }
  }
  if (i.op.k == Operand::Const && i.op.cv.k == Value::Int && t->k == TK::Array &&
      (i.op.cv.i < 0 || i.op.cv.i >= (__int128)t->count)) {
    d.error(e.b->loc, "E0328", "index " + i.op.cv.key() + " is out of bounds for " + tc.str(b.ty));
    return {b.p, tc.error};
  }
  auto cast = [&](Operand from, Type *fromTy, Type *to) {
    int l = rawLocal(to, e.loc);
    Rvalue r;
    r.ty = to;
    r.a = std::move(from);
    if (fromTy != to)
      r.k = Rvalue::Cast;
    if (r.a.k == Operand::Const) {
      r.k = Rvalue::Use;
      r.a.ty = to;
    }
    Place p;
    p.local = l;
    assign(p, r, e.loc);
    return l;
  };
  // Widen to usize; negative values become huge and fail the bounds check. An
  // index that is wider than usize is checked before it loses bits.
  bool wide = !raw && it->bits > tc.usize->bits;
  int checked = wide ? cast(i.op, it, tc.u64) : -1;
  int idx = wide ? cast(copyOf(checked), tc.u64, tc.usize) : cast(i.op, it, raw ? tc.isize : tc.usize);
  if (!raw) {
    int ok = rawLocal(tc.boolT, e.loc);
    Rvalue c;
    c.k = Rvalue::Bin;
    c.op = "<";
    c.a = copyOf(wide ? checked : idx);
    c.b = elementCount(b, e.loc);
    if (wide)
      c.b = copyOf(cast(c.b, tc.usize, tc.u64));
    c.ty = tc.boolT;
    Place op;
    op.local = ok;
    assign(op, c, e.loc);
    assertion(copyOf(ok), "index out of bounds", e.loc);
  }
  PlaceV res = b;
  res.p = b.p.with(Proj::Index, idx);
  res.ty = t->k == TK::String ? tc.u8 : t->elem;
  if (raw)
    res.m = Mutability::Mut;
  if (t->k == TK::String)
    res.m = Mutability::Shared;
  return res;
}

// Gives the generic parameters `to` the types written in `name<args>`.
void Lowerer::explicitArgs(const std::vector<Type *> &to, const std::vector<TypeExprP> &args, const Decl &of, Loc l) {
  if (args.empty())
    return;
  if (args.size() != to.size()) {
    d.error(l, "E0310", "'" + of.name + "' takes " + std::to_string(to.size()) + " generic arguments, but " +
                            std::to_string(args.size()) + " given");
    return;
  }
  for (size_t i = 0; i < args.size(); i++) {
    TypeScope in{mod, &env, PtrDefault::Required, true};
    in.numbers = true;
    Type *t = P.resolveType(*args[i], in);
    if (!P.rightKind(of.generics[i], tc.shallow(t), args[i]->loc))
      t = tc.error;
    if (!tc.unify(to[i], t))
      mismatch(to[i], t, args[i]->loc, nullptr);
  }
}

// Structs from C headers may have members without a name, whose fields C treats
// as fields of the struct itself.
bool Lowerer::unnamedMember(const PlaceV &in, const std::string &name, PlaceV &out, Loc l) {
  Type *t = tc.strip(in.ty);
  if (!t->isNominal() || !t->mod->isLegacy)
    return false;
  tc.complete(t);
  for (size_t i = 0; i < t->fields.size(); i++) {
    auto &f = t->fields[i];
    bool unnamed = f.name.rfind("anon", 0) == 0 && f.name.size() > 4 && f.name.find_first_not_of("0123456789", 4) == std::string::npos;
    PlaceV v = in;
    v.p = in.p.with(Proj::Field, i);
    v.ty = tc.shallow(f.type);
    bool found = f.name == name;
    if (found)
      out = v;
    else if (unnamed)
      found = unnamedMember(v, name, out, l);
    if (found && t->k == TK::RawUnion)
      needUnsafe(l, "accessing a raw union field");
    if (found)
      return true;
  }
  return false;
}

Lowerer::PlaceV Lowerer::place(const Expr &e, bool forWrite) {
  switch (e.kind) {
  case Expr::Path: {
    PathRes r = resolvePath(e, nullptr);
    if (r.k == PathRes::Local) {
      PlaceV v;
      v.p.local = r.local;
      v.ty = tc.shallow(r.type);
      v.why = B.locals[r.local].name;
      v.at = B.locals[r.local].loc;
      if (B.locals[r.local].isLet)
        v.m = Mutability::LetBinding;
      return v;
    }
    if (r.k == PathRes::Capture) {
      PlaceV v = captured_[r.local].inside;
      v.ty = tc.shallow(v.ty);
      return v;
    }
    // Only the value of a variable of this thread can be used safely: a borrow
    // could overlap with one that another function holds. What is made for
    // sharing between threads can only be borrowed.
    bool local = r.k == PathRes::Static && r.decl->threadLocal;
    Type *st0 = r.type ? tc.strip(r.type) : tc.error;
    bool scalar = st0->k == TK::Int || st0->k == TK::Float || st0->k == TK::Bool || st0->k == TK::Enum || st0->k == TK::Fn ||
                  (st0->k == TK::Ptr && st0->own == Own::Raw);
    bool shared = r.k == PathRes::Static && !local && !inUnsafe() && tc.isShared(r.type);
    if (r.k == PathRes::Static && !(local && scalar) && !shared)
      needUnsafe(e.loc, local ? "using a thread-local variable of type " + tc.str(r.type) : "using a mutable static variable");
    if (r.k == PathRes::Static || (r.k == PathRes::Global && r.type->k != TK::Error)) {
      Value g = Value::of(Value::Global);
      g.global = r.decl;
      bool st = r.k == PathRes::Static && !shared;
      Val ptr = constVal(g, tc.ptr(r.type, st ? Own::Raw : Own::Borrowed, false, false));
      PlaceV v;
      v.p = toPlace(ptr, e.loc).with(Proj::Deref);
      v.ty = r.type;
      v.why = r.decl->name;
      v.at = r.decl->nameLoc;
      if (!st)
        v.m = Mutability::Shared;
      v.threadLocal = local;
      return v;
    }
    break;
  }
  case Expr::Deref: {
    return deref(place(*e.a, forWrite), e.loc);
  }
  case Expr::Member: {
    PlaceV b = place(*e.a, forWrite);
    Type *t = tc.strip(b.ty);
    if (t->k == TK::Error)
      return {b.p, tc.error};
    if (e.flag) {
      b = deref(b, e.loc);
      t = tc.strip(b.ty);
      if (t->k == TK::Error)
        return b;
    } else if (t->k == TK::Ptr) {
      d.error(e.loc, "E0329", tc.str(t) + " is a pointer").help("use '->' to reach its members");
      return {b.p, tc.error};
    }
    if (t->k == TK::Slice || t->k == TK::String) {
      if (e.op == "length" || e.op == "data") {
        PlaceV v{b.p.with(Proj::Field, e.op == "length"), nullptr, Mutability::ConstField, e.op, e.loc};
        v.ty = e.op == "length" ? tc.usize : tc.ptr(t->k == TK::String ? tc.u8 : t->elem, Own::Raw, false, true);
        return v;
      }
    } else if (t->k == TK::Array && e.op == "length") {
      PlaceV v;
      v.ty = tc.usize;
      v.p = toPlace(constVal(Value::integer(t->count), tc.usize), e.loc);
      v.m = Mutability::ConstField;
      v.why = "length";
      return v;
    } else if (t->k == TK::Struct || t->k == TK::RawUnion) {
      tc.complete(t);
      for (size_t i = 0; i < t->fields.size(); i++)
        if (t->fields[i].name == e.op) {
          if (isHidden(t, i)) {
            privateField(t, i, e.loc);
            return {b.p, tc.error};
          }
          if (t->k == TK::RawUnion)
            needUnsafe(e.loc, "accessing a raw union field");
          PlaceV v = b;
          v.p = b.p.with(Proj::Field, i);
          v.ty = tc.shallow(t->fields[i].type);
          v.temp = b.temp;
          if (t->fields[i].isConst) {
            v.m = Mutability::ConstField;
            v.why = e.op;
            v.at = t->decl->fields[i].loc;
          }
          return v;
        }
      if (!P.checkComplete(t, e.loc))
        return {b.p, tc.error};
      if (PlaceV v; unnamedMember(b, e.op, v, e.loc))
        return v;
    } else if (t->k == TK::Union) {
      d.error(e.loc, "E0330", "the contents of a tagged union can only be reached by matching")
          .help("use 'match', 'if let' or 'guard let'");
      return {b.p, tc.error};
    }
    d.error(e.loc, "E0318", tc.str(b.ty) + " has no field '" + e.op + "'");
    return {b.p, tc.error};
  }
  case Expr::Index:
    return indexPlace(e, forWrite);
  default:
    break;
  }
  Val v = e.kind == Expr::Path ? pathValue(e, nullptr) : expr(e);
  PlaceV r;
  r.p = toPlace(v, e.loc);
  r.ty = tc.shallow(v.ty);
  r.temp = true;
  return r;
}

// Reads a place. A mutable borrow is not used up by passing it on: it is
// reborrowed for as long as the new pointer lives (RFC-0020 §11).
Lowerer::Val Lowerer::use(const PlaceV &p, Loc l) {
  Type *t = tc.shallow(p.ty);
  if (t->k == TK::Unsized) {
    d.error(l, "E0331", "the contents of a slice cannot be used as a value").help("borrow it with '&'");
    return errorVal();
  }
  if (!P.checkComplete(t, l))
    return errorVal();
  if (t->isPtrLike() && t->own == Own::Borrowed && t->mut && !p.temp) {
    Rvalue r;
    r.k = Rvalue::Ref;
    r.reborrow = true;
    r.mut = p.m != Mutability::Shared;
    r.place = p.p.with(Proj::Deref);
    return fromRvalue(r, r.mut ? t : tc.withOwn(t, Own::Borrowed, false), l);
  }
  if (t->k == TK::Closure && t->closure() == ClosureKind::Mut && !p.temp) { // lent, like a mutable borrow
    Rvalue r;
    r.k = Rvalue::Ref;
    r.mut = r.lend = true;
    r.place = p.p;
    if (p.m == Mutability::Shared)
      d.error(l, "E2004", "cannot use a '@mut closure' through a shared reference");
    return fromRvalue(r, t, l);
  }
  Operand o;
  o.k = Operand::Consume;
  o.place = p.p;
  o.ty = t;
  return {o, t, p.m};
}

bool Lowerer::checkWritable(const PlaceV &p, Loc l, bool borrow) {
  switch (p.m) {
  case Mutability::Mut:
    return true;
  case Mutability::LetBinding:
    if (borrow)
      d.error(l, "E2003", "cannot borrow '" + p.why + "' as mutable, as it is declared as 'let'")
          .note(p.at, "'" + p.why + "' declared as immutable here")
          .help("consider changing 'let' to 'var' if mutation is intended");
    else
      d.error(l, "E0401", "cannot assign to immutable binding '" + p.why + "'")
          .note(p.at, "binding declared as immutable here")
          .help("consider using 'var' if mutation is intended");
    return false;
  case Mutability::Shared:
    d.error(l, "E2004", borrow ? "cannot borrow through a shared reference as mutable"
                               : "cannot assign through a shared reference")
        .help(!p.captured.empty() ? "a closure that changes '" + p.captured + "' must be written 'mut |...| ...'"
                                  : "only '@mut @borrowed' and '@owned' pointers give write access");
    return false;
  case Mutability::ConstField:
    d.error(l, "E0409", "'" + p.why + "' is constant and cannot be changed after initialization");
    return false;
  }
  return false;
}

Lowerer::Val Lowerer::refTo(const PlaceV &p, bool mut, Loc l) {
  Type *t = tc.shallow(p.ty);
  if (t->k == TK::Error)
    return errorVal();
  if (p.threadLocal)
    needUnsafe(l, "borrowing a thread-local variable");
  Rvalue r;
  r.k = Rvalue::Ref;
  r.mut = mut;
  r.place = p.p;
  Type *rt = t->k == TK::Unsized ? tc.slice(t->elem, Own::Borrowed, mut) : tc.ptr(t, Own::Borrowed, mut, false);
  return fromRvalue(r, rt, l);
}

Lowerer::Val Lowerer::sliceExpr(const Expr &e, bool mut) {
  PlaceV b = place(*e.a, mut);
  b = sliceable(b, mut, e.a->loc);
  Type *t = tc.strip(b.ty);
  if (t->k != TK::Array && t->k != TK::Unsized && t->k != TK::String) {
    if (t->k != TK::Error)
      d.error(e.loc, "E0326", "cannot slice " + tc.str(b.ty));
    return errorVal();
  }
  if (mut && t->k == TK::String) {
    d.error(e.loc, "E2004", "strings are immutable");
    return errorVal();
  }
  if (mut && !checkWritable(b, e.loc, true))
    return errorVal();
  Rvalue r;
  r.k = Rvalue::RefRange;
  r.mut = mut;
  r.place = b.p;
  auto bound = [&](const Expr *x, Operand def) {
    if (!x)
      return def;
    Val v = expr(*x, tc.usize);
    Type *t = tc.strip(v.ty);
    if (t->k != TK::Int || t == tc.usize)
      return pinned(coerce(v, tc.usize, x->loc, "slice bound"), x->loc).op;
    // Like an index: negative values become huge and fail the bounds check.
    auto cast = [&](Val from, Type *to) {
      Rvalue r;
      r.k = Rvalue::Cast;
      r.a = from.op;
      return fromRvalue(r, to, x->loc);
    };
    if (t->bits <= tc.usize->bits)
      return cast(v, tc.usize).op;
    Val wide = cast(v, tc.u64), low = cast(wide, tc.usize);
    auto keep = [](Val v) {
      v.op.k = Operand::Copy;
      return v;
    };
    Val same = binaryVals("==", cast(keep(low), tc.u64), keep(wide), x->loc);
    assertion(same.op, "slice out of bounds", x->loc);
    return low.op;
  };
  r.a = bound(e.b.get(), constant(Value::integer(0), tc.usize));
  r.b = bound(e.c.get(), elementCount(b, e.loc));
  auto le = [&](Operand x, Operand y) {
    int ok = rawLocal(tc.boolT, e.loc);
    Rvalue c;
    c.k = Rvalue::Bin;
    c.op = "<=";
    c.a = std::move(x);
    c.b = std::move(y);
    c.ty = tc.boolT;
    Place p;
    p.local = ok;
    assign(p, c, e.loc);
    assertion(copyOf(ok), "slice out of bounds", e.loc);
  };
  auto dup = [](Operand o) {
    if (o.k == Operand::Consume)
      o.k = Operand::Copy;
    return o;
  };
  le(dup(r.a), dup(r.b));
  if (e.c)
    le(dup(r.b), elementCount(b, e.loc));
  return fromRvalue(r, t->k == TK::String ? tc.string : tc.slice(t->elem, Own::Borrowed, mut), e.loc);
}

Lowerer::Val Lowerer::refExpr(const Expr &e, Type *want) {
  if (e.a->kind == Expr::SliceOf)
    return sliceExpr(*e.a, e.flag);
  if (e.a->kind == Expr::Path) {
    PathRes r = resolvePath(*e.a, nullptr, true);
    if (r.k == PathRes::Fn) {
      d.error(e.loc, "E0332", "a function name is already a pointer").help("remove the '&'");
      return errorVal();
    }
  }
  PlaceV p;
  Type *to = want ? tc.strip(want) : nullptr, *elem = to && to->isPtrLike() ? tc.shallow(to->elem) : nullptr;
  if (e.a->kind == Expr::ArrayLit && elem && elem->k != TK::Infer && !e.a->args.empty()) { // `&[1, 2]` as an array<u8>
    Val v = expr(*e.a, to->k == TK::Slice ? tc.array(elem, e.a->args.size()) : elem);
    p.p = toPlace(v, e.loc);
    p.ty = tc.shallow(v.ty);
    p.temp = true;
  } else {
    p = place(*e.a, e.flag);
  }
  if (tc.shallow(p.ty)->k == TK::Error || (e.flag && !checkWritable(p, e.loc, true)))
    return errorVal();
  // In unsafe code `T* p = &x` makes a raw pointer that may write.
  Type *w = want ? tc.shallow(want) : nullptr;
  if (w && w->k == TK::Ptr && w->own == Own::Raw && inUnsafe()) {
    Val v = refTo(p, p.m == Mutability::Mut, e.loc);
    Rvalue r;
    r.k = Rvalue::Cast;
    r.cast = CastK::Ptr;
    r.a = v.op;
    return fromRvalue(r, tc.ptr(p.ty, Own::Raw, false, true), e.loc);
  }
  return refTo(p, e.flag, e.loc);
}

// --- evaluation order ---

bool Lowerer::simple(const Expr &e) {
  switch (e.kind) {
  case Expr::Int: case Expr::Float: case Expr::Bool: case Expr::Char: case Expr::Str: case Expr::Null:
  case Expr::Unit: case Expr::Path: case Expr::SizeOf: case Expr::AlignOf:
    return true;
  case Expr::Member: case Expr::Unary: case Expr::Cast: case Expr::Deref:
    return simple(*e.a);
  case Expr::Binary: case Expr::Index:
    return simple(*e.a) && simple(*e.b);
  default:
    return false;
  }
}

Lowerer::Val Lowerer::pinned(Val v, Loc l) {
  if (v.op.k == Operand::Const || (v.op.place.proj.empty() && B.locals[v.op.place.local].name.empty()))
    return v;
  Rvalue r;
  r.a = v.op;
  Mutability m = v.m;
  v = fromRvalue(r, v.ty, l);
  v.m = m;
  return v;
}

// --- literals and operators ---

Lowerer::Val Lowerer::literalInt(const Expr &e, bool neg, Type *want) {
  Type *t = nullptr;
  Type *w = want ? tc.strip(want) : nullptr;
  if (e.kind == Expr::Int && e.op.empty() && w && w->k == TK::Float) { // f64 x = 0;
    double f = w->bits == 32 ? (double)(float)e.ival : (double)e.ival;
    if (f < 0x1p127 && (unsigned __int128)f == (unsigned __int128)e.ival)
      return constVal(Value::real(neg && f ? -f : f), tc.shallow(want));
  }
  if (!e.op.empty())
    t = tc.prim(e.op);
  else if (w && w->k == TK::Int)
    t = tc.shallow(want);
  else if (e.kind == Expr::Char)
    t = e.ival < 0x80 ? tc.u8 : tc.u32;
  else
    t = tc.i32;
  Type *b = tc.strip(t);
  __int128 v = neg ? -(__int128)e.ival : (__int128)e.ival;
  __int128 hi = ((__int128)1 << (b->bits - b->isSigned)) - 1, lo = b->isSigned ? -hi - 1 : 0;
  if (v < lo || v > hi) {
    d.error(e.loc, "E0309", Value::integer(v).key() + " does not fit in " + tc.str(t))
        .note("its range is " + Value::integer(lo).key() + " to " + Value::integer(hi).key());
    return errorVal();
  }
  return constVal(Value::integer(v), t);
}

Lowerer::Val Lowerer::unary(const Expr &e, Type *want) {
  if (e.op == "-" && e.a->kind == Expr::Int)
    return literalInt(*e.a, true, want);
  if (e.op == "!")
    return boolValue(e);
  Val a = expr(*e.a, want);
  Type *t = tc.strip(a.ty);
  bool ok = e.op == "-" ? (t->k == TK::Int && t->isSigned) || t->k == TK::Float : t->k == TK::Int;
  if (!ok) {
    if (t->k != TK::Error)
      d.error(e.loc, "E0333", "'" + e.op + "' cannot be applied to " + tc.str(a.ty));
    return errorVal();
  }
  if (a.op.k == Operand::Const) {
    Value out;
    std::string trap;
    if (foldUnary(tc, e.op, a.op.cv, t, overflow_, out, trap))
      return constVal(out, a.ty);
    d.error(e.loc, "E0511", trap);
    return errorVal();
  }
  Rvalue r;
  r.k = Rvalue::Un;
  r.op = e.op;
  r.a = a.op;
  r.overflow = overflow_;
  return fromRvalue(r, a.ty, e.loc);
}

// && || ! and comparisons with null are lowered as control flow.
Lowerer::Val Lowerer::boolValue(const Expr &e) {
  int res = rawLocal(tc.boolT, e.loc), t = newBlock(), f = newBlock(), end = newBlock();
  Place p;
  p.local = res;
  cond(e, t, f);
  for (int v : {1, 0}) {
    setBlock(v ? t : f);
    Rvalue r;
    r.a = constant(Value::integer(v), tc.boolT);
    r.ty = tc.boolT;
    assign(p, r, e.loc);
    jump(end, e.loc);
  }
  setBlock(end);
  Operand o;
  o.k = Operand::Consume;
  o.place = p;
  o.ty = tc.boolT;
  return {o, tc.boolT};
}

static bool isLiteral(const Expr &e) {
  if (e.kind == Expr::Unary && e.op != "!")
    return isLiteral(*e.a);
  if (e.kind == Expr::Binary)
    return isLiteral(*e.a) && isLiteral(*e.b);
  return ((e.kind == Expr::Int || e.kind == Expr::Float) && e.op.empty()) || e.kind == Expr::Char;
}
static bool isComparison(const std::string &op) {
  return op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=";
}

Lowerer::Val Lowerer::binary(const Expr &e, Type *want) {
  const std::string &op = e.op;
  if (op == "&&" || op == "||" ||
      ((op == "==" || op == "!=") && (e.a->kind == Expr::Null) != (e.b->kind == Expr::Null)))
    return boolValue(e);
  bool shift = op == "<<" || op == ">>";
  Type *w = isComparison(op) ? nullptr : want;
  // An untyped literal takes the type of the other side.
  if (!shift && isLiteral(*e.a) && !isLiteral(*e.b)) {
    Val b = expr(*e.b, w);
    Val a = expr(*e.a, b.ty);
    return binaryVals(op, a, b, e.loc);
  }
  Val a = expr(*e.a, w);
  if (!simple(*e.b))
    a = pinned(a, e.a->loc);
  Type *at = tc.strip(a.ty);
  Val b = expr(*e.b, at->k == TK::Ptr ? tc.isize : a.ty);
  return binaryVals(op, a, b, e.loc);
}

Lowerer::Val Lowerer::binaryVals(const std::string &op, Val a, Val b, Loc l) {
  Type *ta = tc.strip(a.ty), *tb = tc.strip(b.ty);
  if (ta->k == TK::Error || tb->k == TK::Error)
    return errorVal();
  bool cmp = isComparison(op), eq = op == "==" || op == "!=", shift = op == "<<" || op == ">>";
  Rvalue r;
  r.k = Rvalue::Bin;
  r.op = op;
  r.a = a.op;
  r.b = b.op;
  r.overflow = overflow_;
  auto copy = [](Operand &o) {
    if (o.k == Operand::Consume)
      o.k = Operand::Copy;
  };
  copy(r.a);
  copy(r.b);
  // Pointers: equality in safe code, arithmetic on raw pointers in unsafe code.
  if (ta->k == TK::Ptr) {
    if (tb->k == TK::Ptr && tc.unify(ta->elem, tb->elem)) {
      if (eq)
        return fromRvalue(r, tc.boolT, l);
      if (op == "-" && ta->own == Own::Raw && tb->own == Own::Raw) {
        needUnsafe(l, "pointer arithmetic");
        if (!P.checkComplete(ta->elem, l))
          return errorVal();
        return fromRvalue(r, tc.isize, l);
      }
    }
    if (tb->k == TK::Int && (op == "+" || op == "-")) {
      if (ta->own != Own::Raw) {
        d.error(l, "E0334", "pointer arithmetic is only allowed on raw pointers").help("index an array<T> instead");
        return errorVal();
      }
      needUnsafe(l, "pointer arithmetic");
      if (!P.checkComplete(ta->elem, l))
        return errorVal();
      return fromRvalue(r, a.ty, l);
    }
  }
  if (eq && tc.isBytes(ta) && tc.isBytes(tb) && (ta->k == TK::Slice || tb->k == TK::Slice)) {
    // Compares what they contain, as for strings.
    if ((ta->k == TK::Slice && ta->own == Own::Raw) || (tb->k == TK::Slice && tb->own == Own::Raw))
      needUnsafe(l, "comparing a raw slice");
    return fromRvalue(r, tc.boolT, l);
  }
  if (!shift && tc.shallow(a.ty) != tc.shallow(b.ty) && !tc.unify(a.ty, b.ty)) {
    auto &x = d.error(l, "E0304", "mismatched types " + tc.str(a.ty) + " and " + tc.str(b.ty) + " for '" + op + "'");
    if (ta->k == TK::Int && tb->k == TK::Int)
      x.help("there are no implicit conversions; cast one side");
    return errorVal();
  }
  ta = tc.strip(a.ty);
  bool num = ta->k == TK::Int || ta->k == TK::Float;
  bool ok = eq    ? num || ta->k == TK::Bool || ta->k == TK::Enum || ta->k == TK::String || ta->k == TK::Fn
            : cmp ? num
            : op == "%" || shift ? ta->k == TK::Int && tb->k == TK::Int
            : op == "&" || op == "|" || op == "^" ? ta->k == TK::Int || ta->k == TK::Bool
                                                  : num;
  if (!ok) {
    d.error(l, "E0333", "'" + op + "' cannot be applied to " + tc.str(a.ty));
    return errorVal();
  }
  Type *rt = cmp ? tc.boolT : tc.shallow(a.ty);
  if (a.op.k == Operand::Const && b.op.k == Operand::Const && ta->k != TK::Fn) {
    Value out;
    std::string trap;
    if (foldBinary(tc, op, a.op.cv, b.op.cv, ta, overflow_, out, trap))
      return constVal(out, rt);
    if (!trap.empty()) { // certain to trap, so reject it now (RFC-0005 §4)
      d.error(l, "E0511", trap);
      return errorVal();
    }
  }
  if ((shift || op == "/" || op == "%") && b.op.k == Operand::Const && ta->k == TK::Int) {
    __int128 n = b.op.cv.i;
    if (shift && (n < 0 || n >= ta->bits)) {
      d.error(l, "E0511", "shift amount " + b.op.cv.key() + " is out of range for " + tc.str(a.ty));
      return errorVal();
    }
    if (!shift && n == 0) {
      d.error(l, "E0511", "division by zero");
      return errorVal();
    }
  }
  return fromRvalue(r, rt, l);
}

Lowerer::Val Lowerer::assignExpr(const Expr &e) {
  Val unit = constVal(Value::of(Value::Unit), tc.voidT);
  if (e.op.empty()) {
    // The value is computed before the target, so `*next(&mut it) = f()` and
    // `x = g(&x)` behave as written.
    Type *want = nullptr;
    bool indexed = false;
    for (const Expr *x = e.a.get(); x; x = x->a.get())
      indexed |= x->kind == Expr::Index;
    std::optional<PlaceV> early;
    if (simple(*e.a) && !indexed) { // naming the target has no effects, so do it first to learn its type
      early = place(*e.a, true);
      want = early->ty;
    } else if (simple(*e.a)) { // `v[0] = v[1]`: indexing borrows v, so only peek at the type
      auto blocks = B.blocks;
      auto locals = B.locals.size();
      auto reach = reach_;
      int cur = cur_;
      auto acts = scopes_.back().actions;
      size_t errs = d.errors();
      want = place(*e.a, true).ty;
      if (d.errors() != errs)
        return unit;
      B.blocks = std::move(blocks);
      B.locals.resize(locals, {"", tc.error, {}});
      reach_ = std::move(reach);
      cur_ = cur;
      scopes_.back().actions = std::move(acts);
    }
    Val v = expr(*e.b, want);
    if (!simple(*e.a))
      v = pinned(v, e.b->loc);
    PlaceV p = early ? *early : place(*e.a, true);
    if (tc.shallow(p.ty)->k == TK::Error)
      return unit;
    if (p.temp) {
      d.error(e.a->loc, "E0335", "cannot assign to this expression");
      return unit;
    }
    if (!checkWritable(p, e.loc, false))
      return unit;
    v = coerce(v, p.ty, e.b->loc, "assigned value");
    if (tc.shallow(v.ty)->k == TK::Error)
      return unit;
    Rvalue a;
    a.a = v.op;
    a.ty = p.ty;
    assign(p.p, a, e.loc);
    return unit;
  }
  bool shift = e.op == "<<" || e.op == ">>";
  PlaceV p = place(*e.a, true);
  if (tc.shallow(p.ty)->k == TK::Error || !checkWritable(p, e.loc, false))
    return unit;
  if (p.temp) {
    d.error(e.a->loc, "E0335", "cannot assign to this expression");
    return unit;
  }
  Val b = expr(*e.b, shift ? nullptr : p.ty);
  Val v = binaryVals(e.op, use(p, e.a->loc), b, e.loc);
  if (tc.shallow(v.ty)->k == TK::Error)
    return unit;
  Rvalue a;
  a.a = v.op;
  a.ty = p.ty;
  assign(p.p, a, e.loc);
  return unit;
}

Lowerer::Val Lowerer::incDec(const Expr &e) {
  PlaceV p = place(*e.a, true);
  Type *t = tc.strip(p.ty);
  if (t->k == TK::Error || !checkWritable(p, e.loc, false))
    return errorVal();
  if (t->k != TK::Int && !(t->k == TK::Ptr && t->own == Own::Raw)) {
    d.error(e.loc, "E0333", "'" + e.op + "' cannot be applied to " + tc.str(p.ty));
    return errorVal();
  }
  Val before = use(p, e.loc);
  if (!e.flag)
    before = pinned(before, e.loc);
  Val v = binaryVals(e.op.substr(1), before, constVal(Value::integer(1), t->k == TK::Ptr ? tc.isize : p.ty), e.loc);
  Rvalue a;
  a.a = v.op;
  a.ty = p.ty;
  assign(p.p, a, e.loc);
  return e.flag ? v : before;
}

Lowerer::Val Lowerer::cast(const Expr &e) {
  Type *to = typeOf(*e.type, PtrDefault::Raw);
  Type *b = tc.strip(to);
  Val v = expr(*e.a, b->isPtrLike() ? to : nullptr);
  Type *from = tc.shallow(v.ty), *a = tc.strip(from);
  if (a->k == TK::Error || b->k == TK::Error)
    return errorVal();
  if (from == to)
    return v;
  auto conv = [&](CastK k) {
    Rvalue r;
    r.k = Rvalue::Cast;
    r.cast = k;
    r.a = v.op;
    return fromRvalue(r, to, e.loc);
  };
  auto numeric = [](Type *t) { return t->k == TK::Int || t->k == TK::Float; };
  if ((numeric(b) && (numeric(a) || a->k == TK::Bool || a->k == TK::Enum)) || (b->k == TK::Enum && a->k == TK::Int) ||
      (a->k == TK::Bool && b->k == TK::Bool)) {
    CastK k = b->k == TK::Enum ? CastK::ToEnum : CastK::Numeric;
    if (v.op.k == Operand::Const) {
      Value out;
      std::string trap;
      if (foldCast(tc, v.op.cv, a, b, k, out, trap))
        return constVal(out, to);
      d.error(e.loc, "E0511", trap);
      return errorVal();
    }
    return conv(k);
  }
  // Views between strings and bytes.
  if (a->k == TK::String && b->k == TK::Slice && tc.shallow(b->elem) == tc.u8 && !b->mut && b->own != Own::Owned) {
    to = tc.slice(tc.u8, Own::Borrowed, false);
    return conv(CastK::Ptr);
  }
  if (a->k == TK::Slice && b->k == TK::String && tc.shallow(a->elem) == tc.u8) {
    needUnsafe(e.loc, "treating bytes as a string, which must be valid UTF-8 and never change,");
    return conv(CastK::Ptr);
  }
  if (a->k == TK::Ptr && tc.isFat(b) && !tc.isFat(a)) { // finds the functions first
    v = coerce(v, tc.ptr(b->elem, a->own, a->mut, a->nullable), e.loc);
    a = tc.strip(v.ty);
    if (a->k == TK::Error || v.ty == to)
      return v;
  }
  bool pa = a->k == TK::Ptr || a->k == TK::Null, pb = b->k == TK::Ptr;
  if (tc.isFat(b) && (a->k == TK::Int || (tc.isFat(a) && tc.shallow(a->elem) != tc.shallow(b->elem)))) {
    d.error(e.loc, "E0336", "cannot cast " + tc.str(from) + " to " + tc.str(to)).help("cast to a pointer to the type behind it first");
    return errorVal();
  }
  if ((pa && pb) || (a->k == TK::Slice && b->k == TK::Slice && tc.unify(a->elem, b->elem)) ||
      (pa && b->k == TK::Int && b->bits >= tc.usize->bits) || (a->k == TK::Int && a->bits == tc.usize->bits && pb)) {
    needUnsafe(e.loc, "casting pointers");
    if (a->k == TK::Null)
      return constVal(Value::of(Value::Null), to);
    return conv(CastK::Ptr);
  }
  d.error(e.loc, "E0336", "cannot cast " + tc.str(from) + " to " + tc.str(to));
  return errorVal();
}

Lowerer::Val Lowerer::structLit(const Expr &e, Type *want) {
  Type *t = want ? tc.shallow(want) : nullptr;
  if (e.type) {
    Type *named = P.resolveType(*e.type, {mod, &env, PtrDefault::Raw, true, true});
    if (named->k == TK::Error)
      return errorVal();
    if (!(t && t->decl == named->decl && tc.unify(named, t)))
      t = named;
  }
  if (!t || t->k == TK::Infer) {
    d.error(e.loc, "E0301", "unable to infer which struct this is").help("write the type name in front of '{'");
    return errorVal();
  }
  Type *s = tc.strip(t);
  Rvalue r;
  r.k = Rvalue::Agg;
  if (s->k == TK::Slice) { // array<T> { .data = p, .length = n }
    needUnsafe(e.loc, "building a slice from its parts");
    if (e.fields.size() != 2 || e.fields[0].name != "data" || e.fields[1].name != "length") {
      d.error(e.loc, "E0337", "a slice is built from '.data' and '.length', in that order");
      return errorVal();
    }
    Val p = pinned(exprTo(*e.fields[0].value, tc.ptr(s->elem, Own::Raw, false, true), "data"), e.loc);
    r.ops = {p.op, exprTo(*e.fields[1].value, tc.usize, "length").op};
    return fromRvalue(r, t, e.loc);
  }
  // In a struct from a C header the rest is zero, as in C.
  bool rest = s->mod && s->mod->isLegacy && tc.zeroable(s);
  auto zeroed = [&] {
    Inst i{};
    i.k = Inst::Zero;
    i.loc = e.loc;
    i.dest.local = temp(t, e.loc);
    Place p = i.dest;
    emit(std::move(i));
    return p;
  };
  auto value = [&](Place p) {
    Operand o;
    o.k = Operand::Consume;
    o.place = p;
    o.ty = t;
    return Val{o, t};
  };
  if (s->k == TK::RawUnion && rest && e.fields.empty())
    return value(zeroed());
  if (s->k == TK::RawUnion || s->k != TK::Struct) {
    if (s->k == TK::RawUnion && e.fields.size() == 1) {
      tc.complete(s);
      for (size_t i = 0; i < s->fields.size(); i++)
        if (s->fields[i].name == e.fields[0].name) {
          if (isHidden(s, i)) {
            privateField(s, i, e.fields[0].loc);
            return errorVal();
          }
          r.variant = i;
          r.ops = {exprTo(*e.fields[0].value, s->fields[i].type, nullptr).op};
          return fromRvalue(r, t, e.loc);
        }
    }
    d.error(e.loc, "E0337", s->k == TK::RawUnion ? "a raw union literal sets exactly one of its fields"
                                                 : tc.str(t) + " is not a struct");
    return errorVal();
  }
  tc.complete(s);
  for (size_t i = 0; i < s->fields.size(); i++)
    if (isHidden(s, i)) {
      privateField(s, i, e.loc);
      return errorVal();
    }
  std::vector<std::optional<Operand>> ops(s->fields.size());
  bool bad = false;
  for (size_t n = 0; n < e.fields.size(); n++) {
    auto &f = e.fields[n];
    size_t i = 0;
    while (i < s->fields.size() && s->fields[i].name != f.name)
      i++;
    if (i == s->fields.size() || ops[i]) {
      d.error(f.loc, "E0318", i == s->fields.size() ? tc.str(t) + " has no field '" + f.name + "'"
                                                    : "field '" + f.name + "' is set twice");
      bad = true;
      continue;
    }
    Val v = exprTo(*f.value, s->fields[i].type, nullptr);
    bad |= tc.shallow(v.ty)->k == TK::Error;
    ops[i] = n + 1 < e.fields.size() ? pinned(v, f.loc).op : v.op;
  }
  std::string missing;
  for (size_t i = 0; i < ops.size(); i++)
    if (!ops[i])
      missing += (missing.empty() ? "'" : ", '") + s->fields[i].name + "'";
  if (!missing.empty() && !bad && rest) {
    Place p = zeroed();
    for (size_t i = 0; i < ops.size(); i++)
      if (ops[i]) {
        Rvalue x;
        x.a = *ops[i];
        x.ty = s->fields[i].type;
        assign(p.with(Proj::Field, i), x, e.loc);
      }
    return value(p);
  }
  if (!missing.empty() && !bad)
    d.error(e.loc, "E0338", "missing field " + missing + " in " + tc.str(t)).note("every field must be initialized");
  if (bad || !missing.empty())
    return errorVal();
  for (auto &o : ops)
    r.ops.push_back(*o);
  return fromRvalue(r, t, e.loc);
}

Lowerer::Val Lowerer::arrayLit(const Expr &e, Type *want) {
  Type *w = want ? tc.strip(want) : nullptr;
  Type *elem = w && w->k == TK::Array ? tc.shallow(w->elem) : nullptr;
  Rvalue r;
  r.k = Rvalue::Agg;
  bool bad = false;
  for (size_t i = 0; i < e.args.size(); i++) {
    auto &x = *e.args[i].value;
    Val v = expr(x, elem);
    if (!elem)
      elem = tc.shallow(v.ty);
    if (tc.shallow(v.ty) != elem && !tc.isAtomic(elem) && !tc.shallow(v.ty)->isPtrLike() && tc.shallow(v.ty)->k != TK::Null &&
        !tc.unify(v.ty, elem)) {
      d.error(x.loc, "E0339", "conflicting element types " + tc.str(elem) + " and " + tc.str(v.ty));
      return errorVal();
    }
    v = coerce(v, elem, x.loc, "array element");
    bad |= tc.shallow(v.ty)->k == TK::Error;
    r.ops.push_back(i + 1 < e.args.size() ? pinned(v, x.loc).op : v.op);
  }
  if (!elem) {
    d.error(e.loc, "E0301", "unable to infer the element type of an empty array");
    return errorVal();
  }
  if (bad)
    return errorVal();
  uint64_t n = r.ops.size();
  if (w && w->k == TK::Array && n == 1 && w->args.empty() && w->count != 1) { // `u8[256] b = [0]` fills (RFC-0019 §5.1)
    if (!tc.isCopy(elem)) {
      d.error(e.loc, "E0340", "only copyable values can fill an array");
      return errorVal();
    }
    n = w->count;
  }
  return fromRvalue(r, tc.array(elem, n), e.loc);
}

Lowerer::Val Lowerer::tryExpr(const Expr &e) {
  Val v = expr(*e.a);
  Type *t = tc.strip(v.ty), *ret = tc.shallow(F.ret);
  if (t->k == TK::Error)
    return v;
  if (t->k != TK::Union || t->decl != P.resultDecl()) {
    d.error(e.loc, "E0702", "'?' needs a Result, found " + tc.str(v.ty));
    return errorVal();
  }
  if (inDefer_) {
    d.error(e.loc, "E0403", "'?' is not allowed in deferred code");
    return errorVal();
  }
  if (ret->k != TK::Union || ret->decl != P.resultDecl()) {
    d.error(e.loc, "E0702", "'?' can only be used in a function that returns Result");
    return errorVal();
  }
  if (!tc.unify(t->args[1], ret->args[1])) {
    d.error(e.loc, "E0710", "this error has type " + tc.str(t->args[1]) + ", but the function returns " +
                                tc.str(ret->args[1]))
        .help("convert it with 'match', since no RFC defines automatic error conversion");
    return errorVal();
  }
  tc.complete(t);
  Rvalue hold;
  hold.a = v.op;
  Place p = fromRvalue(hold, v.ty, e.loc).op.place;
  int disc = rawLocal(tc.i32, e.loc), ok = newBlock(), err = newBlock();
  Rvalue r;
  r.k = Rvalue::Discr;
  r.place = p;
  r.ty = tc.i32;
  Place dp;
  dp.local = disc;
  assign(dp, r, e.loc);
  Term &x = terminate(Term::Switch, e.loc);
  x.cond = copyOf(disc);
  x.cases = {{0, ok}};
  x.f = err;
  x.onVariant = true;
  x.place = p;
  edge(ok);
  edge(err);
  auto payload = [&](int variant) {
    Operand o;
    o.k = Operand::Consume;
    o.place = p.with(Proj::Downcast, variant).with(Proj::Field, 0);
    o.ty = t->args[variant];
    return o;
  };
  setBlock(err);
  Rvalue out;
  out.k = Rvalue::Agg;
  out.variant = 1;
  out.ops = {payload(1)};
  out.ty = ret;
  Place rp;
  rp.local = 0;
  assign(rp, out, e.loc);
  cleanup(0, Exit::Err, e.loc);
  terminate(Term::Return, e.loc);
  setBlock(ok);
  return pinned({payload(0), tc.shallow(t->args[0])}, e.loc);
}

// --- calls ---

Lowerer::Val Lowerer::call(const Expr &e, Type *want) {
  const Expr &f = *e.a;
  if (f.kind == Expr::Path) {
    PathRes r = resolvePath(f, want);
    switch (r.k) {
    case PathRes::Builtin:
      return builtinCall(r.name, e, want);
    case PathRes::Variant:
      return variantValue(r.type, r.variant, &e, want, e.loc);
    case PathRes::Fn:
      if (r.fn.mod->isPrelude && r.fn.decl->name == "free" && e.args.size() == 1) { // free() also takes owned arrays
        Val v = expr(*e.args[0].value);
        if (tc.shallow(v.ty)->k == TK::Slice)
          r.fn = P.genericRef(P.prelude()->symbols.at("free_array"), P.prelude());
        Type *pt = P.signature(r.fn).params[0];
        Type *vt = tc.shallow(v.ty);
        if (tc.isFat(vt) && vt->own == Own::Owned) {
          d.error(e.loc, "E0415", "what " + tc.str(vt) + " points to may own other values").help("'drop(...)' releases those and the memory");
          return errorVal();
        }
        if (Type *o = vt->isPtrLike() ? tc.strip(vt->elem) : vt; o->isNominal() && o->decl->opaque) {
          d.error(e.loc, "E0415", "only C knows how to release " + tc.str(o)).help("call the function of the C library that does");
          return errorVal();
        }
        if (vt->isPtrLike() && vt->own != Own::Owned) {
          d.error(e.args[0].value->loc, "E0415", "only @owned pointers may be freed, found " + tc.str(vt));
          return errorVal();
        }
        v = coerce(v, pt, e.args[0].value->loc);
        if (tc.shallow(v.ty)->k == TK::Error)
          return errorVal();
        Inst i{};
        i.k = Inst::Call;
        i.loc = e.loc;
        i.callee.decl = r.fn.decl;
        i.callee.mod = r.fn.mod;
        i.callee.env = r.fn.env;
        i.args.push_back(v.op);
        i.dest.local = rawLocal(tc.voidT, e.loc);
        emit(std::move(i));
        return constVal(Value::of(Value::Unit), tc.voidT);
      }
      if (r.fn.mod->isPrelude && !r.fn.impl && !r.fn.decl->body && !r.fn.decl->isExtern)
        return r.fn.decl->name == "spawn_scoped" ? spawnScoped(e) : atomicCall(r.fn.decl->name, e);
      return finishCall(r.fn, e, nullptr, want);
    case PathRes::None:
      return errorVal();
    case PathRes::TypeName:
      if (r.type->k != TK::Error)
        d.error(f.loc, "E0341", "'" + tc.str(r.type) + "' is a type, not a function");
      return errorVal();
    case PathRes::Local: case PathRes::Capture: case PathRes::Static:
      return callPlace(place(f), e);
    default:
      return callPointer(expr(f), e);
    }
  }
  if (f.kind == Expr::Member) {
    PlaceV obj = place(*f.a);
    Type *t = tc.shallow(obj.ty);
    if (t->k == TK::Error)
      return errorVal();
    if (f.flag)
      obj = deref(obj, f.loc);
    else if (t->k == TK::Ptr) {
      d.error(f.loc, "E0329", tc.str(t) + " is a pointer").help("use '->' to call its methods");
      return errorVal();
    }
    t = tc.shallow(obj.ty);
    if (t->k == TK::Error)
      return errorVal();
    Type *s = tc.strip(t);
    if (s->k == TK::Struct)
      for (auto &fl : tc.complete(s)->fields)
        if (fl.name == f.op && (tc.strip(fl.type)->k == TK::Fn || tc.strip(fl.type)->k == TK::Closure))
          return callPlace(place(f), e);
    FnRef m;
    if (!P.findMethod(t, f.op, m)) {
      std::string why = P.unmetBound();
      auto &x = d.error(f.loc, "E0320", tc.str(t) + " has no method '" + f.op + "'");
      if (!why.empty())
        x.note(why);
      return errorVal();
    }
    if (m.impl->kind == Decl::Impl && m.impl->protocol.empty() && !m.decl->exported && m.mod != mod)
      d.error(f.loc, "E0602", "method '" + f.op + "' is private to module '" + m.mod->name + "'")
          .help("mark it 'export' to use it from other modules");
    if (m.decl->params.empty() || m.decl->params[0].name != "self") {
      d.error(f.loc, "E0342", "'" + f.op + "' does not take 'self'").help("call it as '" + tc.str(t) + "::" + f.op + "(...)'");
      return errorVal();
    }
    if (m.mod->isPrelude && !m.decl->body)
      return lockCall(e, obj);
    if (!f.path.empty()) {
      std::vector<Type *> own;
      for (size_t i = m.impl->generics.size(); i < m.env.types.size(); i++)
        own.push_back(m.env.types[i].second);
      explicitArgs(own, f.path[0].args, *m.decl, f.loc);
    }
    return finishCall(m, e, &obj, want);
  }
  return isPlaceKind(f) ? callPlace(place(f), e) : callPointer(expr(f), e);
}

// Arguments of a call through a function pointer or closure.
bool Lowerer::callArgs(Type *t, const Expr &e, std::vector<Operand> &out) {
  if (e.args.size() != t->args.size()) {
    d.error(e.loc, "E0343", "expected " + std::to_string(t->args.size()) + " arguments, found " +
                                std::to_string(e.args.size()));
    return false;
  }
  bool ok = true;
  for (size_t n = 0; n < e.args.size(); n++) {
    if (!e.args[n].label.empty())
      d.error(e.args[n].value->loc, "E0344", "calls through a function pointer or closure do not use labels");
    Val v = exprTo(*e.args[n].value, t->args[n], nullptr);
    ok &= tc.shallow(v.ty)->k != TK::Error;
    out.push_back(pinned(v, e.loc).op);
  }
  return ok;
}

Lowerer::Val Lowerer::callResult(Inst i, Type *ret) {
  ret = tc.shallow(ret);
  i.dest.local = temp(ret, i.loc);
  Operand o;
  o.k = Operand::Consume;
  o.place = i.dest;
  o.ty = ret;
  emit(std::move(i));
  return {o, ret};
}

Lowerer::Val Lowerer::callPlace(const PlaceV &p, const Expr &e) {
  if (tc.strip(p.ty)->k == TK::Closure)
    return callClosure(p, e);
  return callPointer(use(p, e.a->loc), e);
}

// The closure is borrowed after the arguments are computed, so that they may
// call it as well.
Lowerer::Val Lowerer::callClosure(const PlaceV &p, const Expr &e) {
  Type *t = tc.strip(p.ty);
  Inst i{};
  i.k = Inst::Call;
  i.loc = e.loc;
  i.callee.k = Callee::Closure;
  if (!callArgs(t, e, i.args))
    return errorVal();
  ClosureKind k = t->closure();
  if (k == ClosureKind::Once) {
    i.callee.ptr = use(p, e.a->loc).op;
  } else {
    bool mut = k != ClosureKind::Shared;
    // A 'let' may hold such a closure: calling it does not replace it.
    if (mut && p.m == Mutability::Shared) {
      auto &r = d.error(e.a->loc, "E2004", "calling a " + tc.str(t) + " needs exclusive access to it");
      if (!p.captured.empty())
        r.help("a closure that calls '" + p.captured + "' must be written 'mut |...| ...'");
      else
        r.help("reach it through a variable, '@owned' or '@mut @borrowed' pointer");
      return errorVal();
    }
    i.callee.ptr = refTo(p, mut, e.a->loc).op;
  }
  return callResult(std::move(i), t->elem);
}

Lowerer::Val Lowerer::callPointer(Val fn, const Expr &e) {
  Type *t = tc.strip(fn.ty);
  if (t->k == TK::Error)
    return errorVal();
  if (t->k == TK::Closure) {
    PlaceV p;
    p.p = toPlace(fn, e.a->loc);
    p.ty = fn.ty;
    p.temp = true;
    return callClosure(p, e);
  }
  if (t->k != TK::Fn) {
    d.error(e.a->loc, "E0341", tc.str(fn.ty) + " is not callable");
    return errorVal();
  }
  Inst i{};
  i.k = Inst::Call;
  i.loc = e.loc;
  i.callee.k = Callee::Pointer;
  i.callee.ptr = pinned(fn, e.loc).op;
  return callArgs(t, e, i.args) ? callResult(std::move(i), t->elem) : errorVal();
}

Lowerer::Val Lowerer::core(const char *name, std::vector<Val> args, Loc l) {
  FnRef f = P.genericRef(P.prelude()->symbols.at(name), P.prelude());
  Signature s = P.signature(f);
  Inst i{};
  i.k = Inst::Call;
  i.loc = l;
  i.callee.decl = f.decl;
  i.callee.mod = f.mod;
  i.callee.env = f.env;
  for (size_t n = 0; n < args.size(); n++) {
    Val v = coerce(args[n], s.params[n], l);
    if (tc.shallow(v.ty)->k == TK::Error)
      return errorVal();
    i.args.push_back(v.op);
  }
  return callResult(std::move(i), s.ret);
}

// load, store, exchange, fetch_... and compare_exchange (RFC-0008 §4.2)
Lowerer::Val Lowerer::atomicCall(const std::string &op, const Expr &e) {
  if (comptime_) {
    d.error(e.loc, "E1601", "atomic operations only work at run time");
    return errorVal();
  }
  size_t values = op == "load" ? 0 : op == "compare_exchange" ? 2 : 1;
  if (e.args.size() < values + 1 || e.args.size() > values + 2) {
    d.error(e.loc, "E0343", "'" + op + "' takes an atomic" + (values == 0 ? "" : values == 1 ? ", a value" : ", the expected and the new value") +
                                " and optionally a memory ordering");
    return errorVal();
  }
  int order = 4;
  if (e.args.size() == values + 2) {
    const Expr &o = *e.args.back().value;
    auto *at = std::end(kOrderings);
    if (o.kind == Expr::Path && (o.path.size() == 1 || (o.path.size() == 2 && o.path[0].name == "Ordering")))
      at = std::find(std::begin(kOrderings), std::end(kOrderings), o.path.back().name);
    order = at - kOrderings;
    if (order == 5) {
      d.error(o.loc, "E0802", "expected a memory ordering").help("one of Relaxed, Acquire, Release, AcquireRelease and SequentiallyConsistent");
      return errorVal();
    }
    if ((op == "load" && (order == 2 || order == 3)) || (op == "store" && (order == 1 || order == 3))) {
      d.error(o.loc, "E0802", "a " + op + " cannot have " + kOrderings[order] + " ordering")
          .help(op == "load" ? "use Acquire" : "use Release");
      return errorVal();
    }
    if (order == 0)
      needUnsafe(o.loc, "Relaxed ordering");
  }
  const Expr &a = *e.args[0].value;
  Val ptr;
  if (isPlaceKind(a)) {
    PlaceV p = place(a);
    ptr = tc.isAtomic(p.ty) ? refTo(p, false, a.loc) : use(p, a.loc);
  } else {
    ptr = expr(a);
  }
  Type *pt = tc.shallow(ptr.ty);
  if (pt->k == TK::Error)
    return errorVal();
  if (pt->k != TK::Ptr || !tc.isAtomic(pt->elem)) {
    d.error(a.loc, "E0304", "'" + op + "' needs an atomic value, found " + tc.str(pt));
    return errorVal();
  }
  Type *at = tc.shallow(pt->elem), *t = tc.shallow(at->args[0]);
  if (op.rfind("fetch_", 0) == 0) {
    Type *s = tc.strip(t);
    bool bits = op == "fetch_and" || op == "fetch_or" || op == "fetch_xor";
    if (s->k != TK::Int && !(bits && s->k == TK::Bool)) {
      d.error(e.loc, "E0304", "'" + op + "' does not work on " + tc.str(at));
      return errorVal();
    }
  }
  if (pt->own == Own::Raw)
    needUnsafe(a.loc, "using a raw pointer");
  else
    ptr = coerce(ptr, tc.ptr(at, Own::Borrowed, false, false), a.loc);
  Inst i{};
  i.k = Inst::Call;
  i.loc = e.loc;
  i.callee.k = Callee::Atomic;
  i.callee.order = order;
  i.msg = op;
  i.args.push_back(pinned(ptr, a.loc).op);
  std::vector<Val> vals;
  for (size_t n = 1; n <= values; n++) {
    vals.push_back(pinned(exprTo(*e.args[n].value, t, "argument"), e.loc));
    if (tc.shallow(vals.back().ty)->k == TK::Error)
      return errorVal();
    i.args.push_back(vals.back().op);
  }
  Val old = callResult(std::move(i), op == "store" ? tc.voidT : t);
  return op == "compare_exchange" ? core("exchanged", {old, vals[0]}, e.loc) : old;
}

// `let guard = m.lock();`: the lock is released when the block ends.
Lowerer::Val Lowerer::lockCall(const Expr &e, const PlaceV &m) {
  if (&e != letInit_) {
    d.error(e.loc, "E0804", "the result of 'lock()' must be given a name, which says how long the lock is held")
        .help("write 'let guard = ...lock();', or use 'with(|value| ...)' to hold it for one expression");
    return errorVal();
  }
  if (!e.args.empty()) {
    d.error(e.loc, "E0343", "'lock' takes no arguments");
    return errorVal();
  }
  if (!inUnsafe())
    for (auto &s : scopes_)
      for (auto &a : s.actions)
        if (a.unlock) {
          d.error(e.loc, "E0805", "this function already holds a lock here; taking a second one could deadlock")
              .note(B.locals[a.local].loc, "locked here")
              .help("end the block that holds the first lock, or take both in an 'unsafe' block and always in the same order");
          return errorVal();
        }
  Val g = core("lock_begin", {refTo(m, false, e.loc)}, e.loc);
  // It must outlive the scope of the initializer.
  auto &outer = scopes_[scopes_.size() - 2].actions;
  Action a;
  a.local = g.op.place.local;
  B.locals[a.local].isGuard = true;
  auto &inner = scopes_.back().actions;
  inner.erase(std::find_if(inner.begin(), inner.end(), [&](const Action &x) { return x.local == a.local; }));
  outer.push_back(a);
  a.unlock = true;
  outer.push_back(a);
  PlaceV p;
  p.p = g.op.place;
  p.ty = g.ty;
  return core("lock_enter", {refTo(p, true, e.loc), constVal(Value::integer(inUnsafe()), tc.boolT),
                             constVal(Value::str(d.str(e.loc)), tc.string)}, e.loc);
}

Lowerer::Val Lowerer::spawnScoped(const Expr &e) {
  Val unit = constVal(Value::of(Value::Unit), tc.voidT);
  if (e.args.size() != 1) {
    d.error(e.loc, "E0343", "'spawn_scoped' takes one closure");
    return unit;
  }
  if (comptime_) {
    d.error(e.loc, "E1601", "threads cannot be started at compile time");
    return unit;
  }
  size_t s = scopes_.size();
  while (s && scopes_[s - 1].threads < 0)
    s--;
  if (s && s <= deferScopes_) { // the threads of those blocks are joined before this runs
    d.error(e.loc, "E0806", "a deferred 'spawn_scoped' needs a block of its own").help("write 'defer { spawn_scoped(...); }'");
    return unit;
  }
  if (!s) {
    d.error(e.loc, "E0806", "'spawn_scoped' needs a block that the thread ends with").help("write '{ spawn_scoped(...); }'");
    return unit;
  }
  Type *want = tc.closure({}, tc.voidT, ClosureKind::Mut);
  Val c = expr(*e.args[0].value, want);
  Type *t = tc.shallow(c.ty);
  if (!(t->k == TK::Closure && t->closure() == ClosureKind::Once)) // one that gives something away is fine too
    c = coerce(c, want, e.args[0].value->loc, "argument");
  if (tc.shallow(c.ty)->k == TK::Error)
    return unit;
  PlaceV scope;
  scope.p.local = scopes_[s - 1].threads;
  scope.ty = B.locals[scope.p.local].ty;
  return core("scope_start", {refTo(scope, true, e.loc), c}, e.loc);
}

Lowerer::Val Lowerer::finishCall(FnRef f, const Expr &e, const PlaceV *self, Type *want) {
  Decl &dc = *f.decl;
  if (dc.isExtern)
    needUnsafe(e.loc, "calling a foreign function");
  else if (dc.isUnsafe)
    needUnsafe(e.loc, "calling an unsafe function");
  if (auto *a = dc.attr("deprecated")) {
    std::string note, since;
    for (auto &x : a->args) {
      if (x.value->kind != Expr::Str)
        continue;
      if (x.label == "since")
        since = " since " + x.value->str;
      if (x.label == "note" || x.label.empty())
        note = x.value->str;
    }
    auto &w = d.warn(e.loc, "DEPR-001", "'" + dc.name + "' is deprecated" + since);
    if (!note.empty())
      w.help(note);
  }
  // A comptime function called from run-time code is evaluated on the spot.
  if (dc.isComptime && !comptime_) {
    Value v;
    Type *t = nullptr;
    if (!evalHere(e, nullptr, v, &t))
      return errorVal();
    return constVal(std::move(v), t);
  }
  if (comptime_ && !dc.isComptime && !isConstructor(f.mod, dc)) {
    d.error(e.loc, "E1601", "cannot call non-comptime function '" + dc.name + "' in comptime context")
        .note(dc.loc, "declare it 'comptime fn' if it can run during compilation");
    return errorVal();
  }
  size_t first = self ? 1 : 0;
  size_t fixed = dc.params.size() - first;
  if (e.args.size() < fixed || (e.args.size() > fixed && !dc.variadic)) {
    d.error(e.loc, "E0343", "'" + dc.name + "' takes " + std::to_string(fixed) + " argument" + (fixed == 1 ? "" : "s") +
                                ", but " + std::to_string(e.args.size()) + " given")
        .note(dc.loc, "declared here");
    return errorVal();
  }
  // Compile-time arguments come first, because types may mention them.
  for (size_t n = 0; n < fixed; n++) {
    auto &p = dc.params[n + first];
    if (!p.isComptime)
      continue;
    Type *t = P.resolveType(*p.type, {f.mod, &f.env, PtrDefault::Borrowed, false});
    Value v;
    if (t->k == TK::Error || !evalHere(*e.args[n].value, t, v))
      return errorVal();
    f.env.consts.push_back({p.name, {std::move(v), t}});
  }
  Signature sig = P.signature(f);
  if (want && tc.hasInfer(sig.ret) && tc.shallow(sig.ret)->k != TK::Infer && tc.shallow(want)->k != TK::Infer)
    tc.unify(sig.ret, want);
  Inst i{};
  i.k = Inst::Call;
  i.loc = e.loc;
  bool bad = sig.ret->k == TK::Error;
  std::vector<Operand> args;
  for (size_t n = 0; n < e.args.size(); n++) {
    auto &a = e.args[n];
    if (n < fixed) {
      auto &p = dc.params[n + first];
      if (a.label != p.label && !(a.label.empty() && f.mod->isPrelude)) {
        auto &x = p.label.empty() ? d.error(a.value->loc, "E0344", "parameter '" + p.name + "' has no label")
                  : a.label.empty() ? d.error(a.value->loc, "E0344", "this argument needs the label '" + p.label + ":'")
                                    : d.error(a.value->loc, "E0344", "expected label '" + p.label + ":', found '" + a.label + ":'");
        x.note(p.loc, "declared here");
      }
      if (p.isComptime)
        continue;
      // C may be told that there is no callback. CC30 never sees such a pointer.
      Type *to = sig.params[n + first];
      bool none = dc.isExtern && a.value->kind == Expr::Null && tc.strip(to)->k == TK::Fn;
      Val v = none ? constVal(Value::of(Value::Null), to) : exprTo(*a.value, to, "argument");
      bad |= tc.shallow(v.ty)->k == TK::Error;
      // `v.push(v[0])` reads v before it is borrowed for the call.
      bool later = self && v.op.k != Operand::Const && (!v.op.place.proj.empty() || v.op.place.local == self->p.local);
      for (size_t k = n + 1; k < e.args.size(); k++)
        later |= !simple(*e.args[k].value);
      args.push_back(later ? pinned(v, a.value->loc).op : v.op);
      continue;
    }
    // Variadic arguments follow C's default promotions.
    Val v = expr(*a.value);
    if (v.op.k == Operand::Const && tc.shallow(v.ty)->k == TK::String)
      v = coerce(v, tc.ptr(tc.u8, Own::Raw, false, true), a.value->loc, "argument");
    v = pinned(v, a.value->loc);
    Type *t = tc.strip(v.ty);
    bad |= t->k == TK::Error;
    Type *up = t->k == TK::Float && t->bits == 32 ? tc.f64
               : (t->k == TK::Int && t->bits < 32) || t->k == TK::Bool ? tc.i32 : nullptr;
    if (up) {
      Rvalue r;
      r.k = Rvalue::Cast;
      r.a = v.op;
      v = fromRvalue(r, up, a.value->loc);
    } else if (t->k != TK::Int && t->k != TK::Float && (t->k != TK::Ptr || tc.isFat(t)) && t->k != TK::Error) {
      d.error(a.value->loc, "E0345", tc.str(v.ty) + " cannot be passed to a C variadic function");
      bad = true;
    }
    args.push_back(v.op);
  }
  if (self) { // last, so that `v.push(v.len())` reads v before borrowing it
    Type *pt = tc.shallow(sig.params[0]);
    Val v;
    if (pt->k == TK::Ptr) {
      if (pt->own == Own::Owned) { // `client->disconnect()` consumes the pointer itself
        PlaceV base = *self;
        if (base.p.proj.empty() || base.p.proj.back().k != Proj::Deref) {
          d.error(e.loc, "E0414", "'" + dc.name + "' needs an owned pointer to its receiver");
          return errorVal();
        }
        base.p.proj.pop_back();
        base.ty = placeType(tc, B, base.p);
        v = coerce(use(base, e.a->loc), pt, e.a->loc);
      } else {
        if (pt->mut && !checkWritable(*self, e.a->loc, true))
          return errorVal();
        v = refTo(*self, pt->mut, e.a->loc);
      }
    } else {
      v = coerce(use(*self, e.a->loc), pt, e.a->loc);
    }
    bad |= tc.shallow(v.ty)->k == TK::Error;
    args.insert(args.begin(), v.op);
  }
  if (bad)
    return errorVal();
  if (std::any_of(dc.generics.begin(), dc.generics.end(), [](auto &g) { return g.isNumber; }) ||
      (f.impl && std::any_of(f.impl->generics.begin(), f.impl->generics.end(), [](auto &g) { return g.isNumber; }))) {
    Signature now = P.signature(f); // lengths such as `N + 1` can be computed now
    for (size_t n = 0; n < now.params.size(); n++)
      if (!tc.unify(now.params[n], sig.params[n])) {
        mismatch(now.params[n], sig.params[n], n < first ? e.loc : e.args[n - first].value->loc, "argument");
        return errorVal();
      }
    if (!tc.unify(now.ret, sig.ret)) {
      mismatch(sig.ret, now.ret, e.loc, "result");
      return errorVal();
    }
  }
  i.callee.decl = f.decl;
  i.callee.mod = f.mod;
  i.callee.impl = f.impl;
  i.callee.env = f.env;
  i.args = std::move(args);
  i.dest.local = temp(sig.ret, e.loc);
  Place p = i.dest;
  emit(std::move(i));
  Operand o;
  o.k = Operand::Consume;
  o.place = p;
  o.ty = tc.shallow(sig.ret);
  return {o, o.ty};
}

// Checks a printf-style format against its arguments. The conversion only
// chooses a notation; the size always comes from the argument's type.
Lowerer::Val Lowerer::formatted(const Expr &e, size_t from, Callee::Kind k, bool keep) {
  Val unit = keep ? errorVal() : constVal(Value::of(Value::Unit), tc.voidT);
  if (e.args.size() <= from || e.args[from].value->kind != Expr::Str) {
    d.error(e.loc, "E0346", "the format must be a string literal");
    return unit;
  }
  const Expr &fe = *e.args[from].value;
  const std::string &fmt = fe.str;
  if (fmt.find('\0') != std::string::npos) {
    d.error(fe.loc, "E0346", "a format cannot contain '\\0'").help("the output would end there; print one with '%c'");
    return unit;
  }
  Inst inst{};
  inst.k = Inst::Call;
  inst.loc = e.loc;
  inst.callee.k = k;
  size_t arg = from + 1;
  for (size_t i = 0; i < fmt.size(); i++) {
    if (fmt[i] != '%') {
      if (fmt[i] == '\1') // a marker of our own, see below
        inst.msg += '\1';
      inst.msg += fmt[i];
      continue;
    }
    size_t j = i + 1;
    if (j < fmt.size() && fmt[j] == '%') {
      inst.msg += "%%";
      i = j;
      continue;
    }
    std::string flags;
    while (j < fmt.size() && (strchr("-+ 0#.", fmt[j]) || isdigit((unsigned char)fmt[j])))
      flags += fmt[j++];
    while (j < fmt.size() && strchr("lhzjt", fmt[j])) // sizes are taken from the argument
      j++;
    char c = j < fmt.size() ? fmt[j] : 0;
    if (!c || !strchr("diuxXocfFeEgGsp", c)) {
      d.error(fe.loc, "E0347", "unknown format conversion '" + fmt.substr(i, j + 1 - i) + "'");
      return unit;
    }
    i = j;
    if (arg >= e.args.size()) {
      d.error(fe.loc, "E0348", "the format needs more arguments than the " + std::to_string(e.args.size() - from - 1) + " given");
      return unit;
    }
    const Expr &ae = *e.args[arg++].value;
    Val v = expr(ae);
    if (v.op.k == Operand::Consume) // formatting only looks at the value
      v.op.k = Operand::Copy;
    v = pinned(v, ae.loc);
    Type *t = tc.strip(v.ty);
    if (t->k == TK::Infer && tc.unify(t, tc.i32))
      t = tc.i32;
    bool isInt = t->k == TK::Int || t->k == TK::Enum || t->k == TK::Bool;
    bool cstr = c == 's' && t->k == TK::Ptr && t->own == Own::Raw && tc.strip(t->elem) == tc.u8;
    if (cstr)
      needUnsafe(ae.loc, "reading a string through a raw pointer");
    bool ok = cstr                    ? true
              : strchr("diuxXo", c)   ? isInt
              : c == 'c'              ? t->k == TK::Int
              : c == 's'              ? t->k == TK::String || t->k == TK::Bool || (t->k == TK::Slice && tc.shallow(t->elem) == tc.u8)
              : c == 'p'              ? t->k == TK::Ptr
                                      : t->k == TK::Float;
    if (t->k == TK::Error)
      return unit;
    if (!ok) {
      d.error(ae.loc, "E0349", std::string("'%") + c + "' cannot format " + tc.str(v.ty))
          .help(isInt ? "use '%d' for integers" : t->k == TK::Float ? "use '%f' for floating-point numbers"
                                                 : t->k == TK::String ? "use '%s' for strings" : "there is no format for this type");
      return unit;
    }
    // '\1' stands for the length modifier, filled in by code generation.
    inst.msg += "%" + flags + '\1' + c;
    if (v.op.k == Operand::Consume)
      v.op.k = Operand::Copy;
    inst.args.push_back(v.op);
  }
  if (arg < e.args.size()) {
    d.error(e.args[arg].value->loc, "E0348", "this argument is not used by the format");
    return unit;
  }
  Type *result = keep ? tc.slice(tc.u8, Own::Raw, false) : tc.voidT;
  inst.dest.local = rawLocal(result, e.loc);
  Operand o;
  o.k = Operand::Copy;
  o.place = inst.dest;
  o.ty = result;
  emit(std::move(inst));
  return keep ? Val{o, result} : unit;
}

void Lowerer::panicWith(std::string fmt, std::vector<Operand> args, Loc l) {
  Inst i{};
  i.k = Inst::Call;
  i.loc = l;
  i.callee.k = Callee::Panic;
  i.msg = std::move(fmt);
  i.args = std::move(args);
  i.dest.local = rawLocal(tc.voidT, l);
  emit(std::move(i));
  terminate(Term::Unreachable, l);
  setBlock(newBlock());
}

static std::string escapePercent(const std::string &s) {
  std::string r;
  for (char c : s)
    r += c == '%' || c == '\1' ? std::string(2, c) : std::string(1, c);
  return r;
}

Lowerer::Val Lowerer::builtinCall(const std::string &n, const Expr &e, Type *want) {
  Val unit = constVal(Value::of(Value::Unit), tc.voidT);
  auto count = [&](size_t lo, size_t hi) {
    if (e.args.size() >= lo && e.args.size() <= hi)
      return true;
    d.error(e.loc, "E0343", "'" + n + "' takes " + std::to_string(lo) + (hi > lo ? " to " + std::to_string(hi) : "") +
                                " argument" + (lo == 1 && hi == 1 ? "" : "s"));
    return false;
  };
  for (auto &a : e.args)
    if (!a.label.empty())
      d.error(a.value->loc, "E0344", "'" + n + "' does not use labels");
  if (n == "arch" || n == "os" || n == "feature") { // RFC-0006
    if (!count(1, 1))
      return errorVal();
    const Expr &a = *e.args[0].value;
    if (n == "feature") {
      if (a.kind != Expr::Str) {
        d.error(a.loc, "E0343", "'feature' takes the name of a feature as a string");
        return errorVal();
      }
      return constVal(Value::integer(P.opts.features.count(a.str)), tc.boolT);
    }
    auto &core = P.prelude()->symbols;
    Decl *kinds = core.at(n == "arch" ? "Architecture" : "OS");
    for (size_t k = 0; k < kinds->fields.size(); k++)
      if (a.kind == Expr::Path && a.path.size() == 1 && kinds->fields[k].name == a.path[0].name)
        return constVal(Value::integer(P.constant(core.at(n == "arch" ? "ARCH" : "TARGET_OS"), P.prelude()).first.i == (__int128)k), tc.boolT);
    std::string all;
    for (auto &f : kinds->fields)
      all += (all.empty() ? "" : ", ") + f.name;
    d.error(a.loc, "E0343", "this is not the name of " + std::string(n == "arch" ? "an architecture" : "an operating system")).help("one of " + all);
    return errorVal();
  }
  if (n == "format") { // RFC-0009 §5.3
    if (comptime_) {
      d.error(e.loc, "E1601", "cannot call 'format' in comptime context").note("a String lives on the heap");
      return errorVal();
    }
    Val text = formatted(e, 0, Callee::Printf, true);
    return tc.shallow(text.ty)->k == TK::Error ? text : core("formatted", {text}, e.loc);
  }
  if (n == "printf") {
    if (comptime_) {
      d.error(e.loc, "E1601", "cannot call 'printf' in comptime context").note("comptime functions cannot perform I/O");
      return unit;
    }
    return formatted(e, 0, Callee::Printf);
  }
  if (n == "panic") {
    formatted(e, 0, Callee::Panic);
    terminate(Term::Unreachable, e.loc);
    setBlock(newBlock());
    return constVal({}, tc.never);
  }
  if (n == "static_assert") {
    if (!count(1, 2))
      return unit;
    Value c, m;
    if (comptime_) { // checked when the surrounding compile-time code runs
      Val cv = exprTo(*e.args[0].value, tc.boolT, nullptr);
      Val mv = e.args.size() > 1 ? exprTo(*e.args[1].value, tc.string, nullptr)
                                 : constVal(Value::str(source(e.args[0].value->loc)), tc.string);
      if (tc.shallow(cv.ty)->k == TK::Error || tc.shallow(mv.ty)->k == TK::Error)
        return unit;
      Inst i{};
      i.k = Inst::Call;
      i.loc = e.loc;
      i.callee.k = Callee::StaticAssert;
      i.args = {cv.op, mv.op};
      i.dest.local = rawLocal(tc.voidT, e.loc);
      emit(std::move(i));
      return unit;
    }
    if (!evalHere(*e.args[0].value, tc.boolT, c))
      return unit;
    m = Value::str(source(e.args[0].value->loc));
    if (e.args.size() > 1 && !evalHere(*e.args[1].value, tc.string, m))
      return unit;
    if (!c.i)
      d.error(e.loc, "E1611", "static assertion failed: " + m.s);
    return unit;
  }
  if (n == "assert") {
    if (!count(1, 2))
      return unit;
    int ok = newBlock(), bad = newBlock();
    cond(*e.args[0].value, ok, bad);
    setBlock(bad);
    std::string msg = "assertion failed: " + escapePercent(source(e.args[0].value->loc));
    if (e.args.size() > 1 && e.args[1].value->kind == Expr::Str)
      msg += ": " + escapePercent(e.args[1].value->str);
    panicWith(msg, {}, e.loc);
    setBlock(ok);
    return unit;
  }
  if (n == "assert_eq" || n == "assert_ne") {
    if (!count(2, 2))
      return unit;
    const Expr &ae = *e.args[0].value, &be = *e.args[1].value;
    bool swap = isLiteral(ae) && !isLiteral(be);
    auto copy = [](Val v) {
      if (v.op.k == Operand::Consume)
        v.op.k = Operand::Copy;
      return v;
    };
    Val x = copy(pinned(copy(expr(swap ? be : ae)), e.loc));
    Val y = copy(pinned(copy(expr(swap ? ae : be, x.ty)), e.loc));
    if (swap)
      std::swap(x, y);
    Val c = binaryVals(n == "assert_eq" ? "==" : "!=", x, y, e.loc);
    if (tc.shallow(c.ty)->k == TK::Error)
      return unit;
    int ok = newBlock(), bad = newBlock();
    branch(c.op, ok, bad, e.loc);
    setBlock(bad);
    std::string msg = "assertion failed: " + escapePercent(source(e.loc));
    std::vector<Operand> args;
    Type *t = tc.strip(x.ty);
    std::string conv = t->k == TK::Float ? "g" : t->k == TK::String || t->k == TK::Bool ? "s"
                       : t->k == TK::Int || t->k == TK::Enum ? "d" : "";
    if (!conv.empty()) {
      msg += std::string("\n  left:  %\1") + conv + "\n  right: %\1" + conv;
      args = {x.op, y.op};
    }
    panicWith(msg, args, e.loc);
    setBlock(ok);
    return unit;
  }
  if (n == "assert_ok" || n == "assert_err") {
    if (!count(1, 1))
      return unit;
    PlaceV v = place(*e.args[0].value);
    Type *t = tc.strip(v.ty);
    if (t->k != TK::Union || t->decl != P.resultDecl()) {
      if (t->k != TK::Error)
        d.error(e.args[0].value->loc, "E0304", "'" + n + "' needs a Result, found " + tc.str(v.ty));
      return unit;
    }
    int want1 = n == "assert_err", ok = newBlock(), bad = newBlock(), disc = rawLocal(tc.i32, e.loc);
    Rvalue r;
    r.k = Rvalue::Discr;
    r.place = v.p;
    r.ty = tc.i32;
    Place dp;
    dp.local = disc;
    assign(dp, r, e.loc);
    Term &x = terminate(Term::Switch, e.loc);
    x.cond = copyOf(disc);
    x.cases = {{want1, ok}};
    x.f = bad;
    x.onVariant = true;
    x.place = v.p;
    edge(ok);
    edge(bad);
    setBlock(bad);
    panicWith("assertion failed: " + escapePercent(source(e.loc)) + "\n  expected " + (want1 ? "Err, got Ok" : "Ok, got Err"), {}, e.loc);
    setBlock(ok);
    return unit;
  }
  auto typeArg = [&]() -> Type * {
    auto &as = e.a->path[0].args;
    if (as.size() != 1) {
      d.error(e.loc, "E0310", "'" + n + "' needs one type argument: '" + n + "<T>(...)'");
      return tc.error;
    }
    return typeOf(*as[0], PtrDefault::Raw);
  };
  if (n == "needs_free" || n == "has_borrow" || n == "can_drop") {
    Type *t = typeArg();
    return t->k == TK::Error || !count(0, 0)
               ? errorVal()
               : constVal(Value::integer(n == "needs_free" ? tc.needsFree(t) : n == "can_drop" ? canRelease(t) : tc.hasBorrow(t)), tc.boolT);
  }
  if (n == "bitcast") { // RFC-0003 §14.2
    Type *t = typeArg();
    if (t->k == TK::Error || !count(1, 1))
      return errorVal();
    needUnsafe(e.loc, "bitcast");
    Val v = expr(*e.args[0].value);
    if (tc.shallow(v.ty)->k == TK::Error)
      return errorVal();
    auto scalar = [&](Type *x) {
      x = tc.strip(x);
      return x->k == TK::Int || x->k == TK::Float;
    };
    Layout a = tc.layout(v.ty), b = tc.layout(t);
    if (a.size != b.size || !scalar(v.ty) || !scalar(t)) {
      d.error(e.loc, "E0350", "bitcast needs two numeric types of equal size; " + tc.str(v.ty) + " has " +
                                  std::to_string(a.size) + " bytes and " + tc.str(t) + " has " + std::to_string(b.size));
      return errorVal();
    }
    Rvalue r;
    r.k = Rvalue::Cast;
    r.cast = CastK::Bits;
    r.a = v.op;
    return fromRvalue(r, t, e.loc);
  }
  if (n == "drop") { // drop(v) calls v.drop(), or releases each part
    if (!count(1, 1))
      return unit;
    PlaceV v = place(*(e.args[0].value->kind == Expr::Move ? e.args[0].value->a : e.args[0].value));
    if (tc.shallow(v.ty)->k == TK::Error)
      return unit;
    if (Type *c = tc.strip(v.ty); c->k == TK::Closure) {
      if (c->closure() != ClosureKind::Owned) {
        d.error(e.loc, "E0415", "a " + tc.str(c) + (c->closure() == ClosureKind::Once ? " is released by calling it" : " owns nothing to release"));
        return unit;
      }
      Inst i{};
      i.k = Inst::Call;
      i.loc = e.loc;
      i.callee.k = Callee::Release;
      i.callee.ptr = use(v, e.loc).op;
      i.dest.local = rawLocal(tc.voidT, e.loc);
      emit(std::move(i));
      return unit;
    }
    if (Type *t = tc.strip(v.ty); t->k == TK::Array) { // drops each element
      if (!tc.needsFree(t)) {
        if (env.types.empty())
          d.error(e.loc, "E0415", tc.str(t) + " owns nothing to release");
        return unit;
      }
      dropArray(use(v, e.loc), e.loc);
      return unit;
    }
    // Takes over the whole value first, which cancels its deferred cleanup.
    auto releaseAll = [&](Type *t) {
      Rvalue r;
      r.a = use(v, e.loc).op;
      r.ty = t;
      Place whole;
      whole.local = rawLocal(t, e.loc);
      assign(whole, r, e.loc);
      return release(whole, t, e.loc);
    };
    Type *t = tc.strip(v.ty);
    FnRef m;
    bool method = !t->isPtrLike() && (mod->isPrelude ? findDrop(t, m) : P.findMethod(t, "drop", m));
    if (!method && !tc.needsFree(t)) {
      // A generic function does not know whether there is something to do.
      if (env.types.empty() || t->isPtrLike())
        d.error(e.loc, "E0415", tc.str(t) + " owns nothing to release");
      return unit;
    }
    if (!method) {
      if (!canRelease(t) || !releaseAll(t))
        d.error(e.loc, "E0320", tc.str(v.ty) + " has no method 'drop'").help("define 'fn drop(Self self)' for it");
      return unit;
    }
    if (m.decl->params.size() != 1) {
      d.error(e.loc, "E0320", tc.str(v.ty) + " has no method 'drop'").help("define 'fn drop(Self self)' for it");
      return unit;
    }
    Expr fake;
    fake.kind = Expr::Call;
    fake.loc = e.loc;
    fake.a = std::make_unique<Expr>();
    fake.a->loc = e.loc;
    return finishCall(m, fake, &v, want);
  }
  return errorVal();
}

Lowerer::Val Lowerer::expr1(const Expr &e, Type *want) {
  switch (e.kind) {
  case Expr::Int: case Expr::Char:
    return literalInt(e, false, want);
  case Expr::Float: {
    Type *w = want ? tc.strip(want) : nullptr;
    Type *t = !e.op.empty() ? tc.prim(e.op) : w && w->k == TK::Float ? tc.shallow(want) : tc.f64;
    return constVal(Value::real(tc.strip(t)->bits == 32 ? (double)(float)e.fval : e.fval), t);
  }
  case Expr::Bool:
    return constVal(Value::integer(e.flag), tc.boolT);
  case Expr::Str:
    return constVal(Value::str(e.str), tc.string);
  case Expr::Null:
    return constVal(Value::of(Value::Null), tc.null);
  case Expr::Unit:
    return constVal(Value::of(Value::Unit), tc.voidT);
  case Expr::Path:
    return pathValue(e, want);
  case Expr::Unary:
    return unary(e, want);
  case Expr::Binary:
    return binary(e, want);
  case Expr::Assign:
    return assignExpr(e);
  case Expr::IncDec:
    return incDec(e);
  case Expr::Call:
    return call(e, want);
  case Expr::Member: case Expr::Index: case Expr::Deref: {
    PlaceV p = place(e);
    if (tc.shallow(p.ty)->k == TK::Error)
      return errorVal();
    return use(p, e.loc);
  }
  case Expr::SliceOf:
    return sliceExpr(e, false);
  case Expr::Cast:
    return cast(e);
  case Expr::StructLit:
    return structLit(e, want);
  case Expr::ArrayLit:
    return arrayLit(e, want);
  case Expr::Match:
    return matchExpr(e, want, false);
  case Expr::Try:
    return tryExpr(e);
  case Expr::Move: {
    if (!isPlaceKind(*e.a)) {
      d.error(e.loc, "E0416", "'move' needs a variable or field");
      return errorVal();
    }
    PlaceV p = place(*e.a);
    if (tc.shallow(p.ty)->k == TK::Error)
      return errorVal();
    return use(p, e.loc);
  }
  case Expr::Ref:
    return refExpr(e, want);
  case Expr::SizeOf: case Expr::AlignOf: {
    Type *t = typeOf(*e.type, PtrDefault::Raw);
    if (t->k == TK::Error)
      return errorVal();
    if (tc.hasInfer(t)) {
      d.error(e.loc, "E0301", "the size of this type is not known yet");
      return errorVal();
    }
    if (!P.checkComplete(t, e.loc))
      return errorVal();
    Layout l = tc.layout(t);
    if (l.size > tc.maxSize) {
      d.error(e.loc, "E0353", tc.str(t) + " is too large to exist in memory");
      return errorVal();
    }
    return constVal(Value::integer(e.kind == Expr::SizeOf ? l.size : l.align), tc.usize);
  }
  case Expr::Closure:
    return closureExpr(e, want);
  }
  return errorVal();
}

} // namespace c30
