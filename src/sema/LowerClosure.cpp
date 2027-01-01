// Lowering: closures (RFC-0017). The body becomes a function of its own that
// takes the captured variables as an extra last parameter: behind a pointer,
// or by value when the closure gives some of them away and so runs only once.
#include "sema/Lower.h"
#include <algorithm>

namespace c30 {
using namespace mir;

bool Lowerer::isVar(const std::string &n) const {
  int v = lookupVar(n);
  if (v != -1)
    return v >= 0; // -2: a compile-time name hides outer variables
  if (!outer_)
    return false;
  for (size_t i = outerConsts_; i < env.consts.size(); i++)
    if (env.consts[i].first == n)
      return false;
  return outer_->isVar(n);
}

// The index of the captured variable `name`, which is captured on first use.
int Lowerer::capture(const std::string &name, Loc l) {
  for (size_t i = 0; i < captured_.size(); i++)
    if (captured_[i].name == name)
      return i;
  std::string mode = closure_->op;
  if (closure_->flag) {
    for (auto &c : closure_->captures)
      if (c.name == name)
        mode = c.mode, l = c.loc;
    if (mode.empty())
      d.error(l, "E1706", "'" + name + "' is missing from the capture list")
          .help("add 'borrow " + name + "', or another mode, to the list");
  }
  Expr path;
  path.kind = Expr::Path;
  path.loc = l;
  path.path.push_back({name, {}});
  PlaceV src = outer_->place(path);
  Type *t = tc.shallow(src.ty);
  // A 'let' can still give write access to what it points to.
  bool movable = !tc.hasInfer(t) && !tc.isCopy(t);

  Captured c;
  c.name = name;
  c.loc = l;
  c.byRef = mode != "move" && mode != "copy";
  c.inside = src;
  c.inside.temp = false;
  c.inside.p = Place{};
  c.inside.p.local = B.captures;
  c.inside.p = c.inside.p.with(Proj::Deref).with(Proj::Field, captured_.size());
  if (t->k == TK::Error) {
    c.byRef = false;
    c.value = errorVal();
  } else if (c.byRef) {
    bool mut = false;
    if (mode == "mut") {
      mut = src.m == Mutability::Mut || (src.m == Mutability::LetBinding && movable);
      if (closure_->flag && !mut)
        outer_->checkWritable(src, l, true);
    }
    c.value = outer_->refTo(src, mut, l);
    outer_->B.blocks[outer_->cur_].stmts.back().rv.capture = true;
    c.inside.p = c.inside.p.with(Proj::Deref);
    if (!mut && src.m != Mutability::Shared && !(src.m == Mutability::LetBinding && !movable)) {
      c.inside.m = Mutability::Shared;
      c.inside.captured = name;
    }
  } else {
    if (mode == "copy" && movable)
      d.error(l, "E1705", "'" + name + "' of type " + tc.str(t) + " cannot be copied into a closure")
          .help("capture it with 'move' or 'borrow'");
    c.value = outer_->use(src, l);
    if (!(src.m == Mutability::Mut && tc.needsFree(t))) { // only what the closure owns may change
      c.inside.m = Mutability::LetBinding;
      c.inside.why = name;
      c.inside.at = l;
    }
  }
  F.captures->fields.push_back({name, c.value.ty, false, false});
  B.capturedByRef.push_back(c.byRef);
  captured_.push_back(std::move(c));
  return captured_.size() - 1;
}

// Lowers the body. `want` is the function or closure type expected by the
// context, if any.
bool Lowerer::closureBody(Type *want) {
  unsigned before = d.errors();
  const Decl &fn = *closure_->fn;
  push();
  scopeEnd_ = fn.body->loc.end;
  if (want && want->args.size() != fn.params.size())
    d.error(closure_->loc, "E0343", "this closure takes " + std::to_string(fn.params.size()) + " parameter" +
                                        (fn.params.size() == 1 ? "" : "s") + ", but " + tc.str(want) + " is expected");
  for (size_t i = 0; i < fn.params.size(); i++) {
    auto &p = fn.params[i];
    Type *t = p.type ? typeOf(*p.type, PtrDefault::Borrowed)
              : want && i < want->args.size() ? tc.shallow(want->args[i]) : tc.infer();
    B.locals[declareLocal(p.name, t, false, p.loc)].isParam = true;
  }
  B.captures = rawLocal(tc.ptr(F.captures, Own::Borrowed, true, false), closure_->loc, "captures");
  B.params = B.captures;
  Action a;
  a.local = B.captures;
  scopes_.back().actions.push_back(a);
  std::set<std::string> listed;
  for (auto &c : closure_->captures) {
    if (!listed.insert(c.name).second)
      d.error(c.loc, "E1706", "'" + c.name + "' is captured twice");
    else if (outer_->isVar(c.name))
      capture(c.name, c.loc);
    else
      d.error(c.loc, "E0319", "there is no variable '" + c.name + "' to capture");
  }
  B.end = {fn.body->loc.file, fn.body->loc.end - 1, fn.body->loc.end};
  if (!fn.value) {
    threadScope(*fn.body);
    for (auto &s : fn.body->body)
      stmt(*s);
  } else if (tc.shallow(F.ret)->k == TK::Void) { // the value is not wanted
    push();
    expr(*fn.value);
    pop();
  } else {
    returnValue(fn.value.get(), fn.value->loc);
  }
  Type *ret = tc.shallow(F.ret);
  if (ret->k == TK::Infer && !returned_)
    tc.unify(ret, tc.voidT);
  else if (reachable() && ret->k != TK::Infer && ret->k != TK::Void && ret->k != TK::Error)
    d.error(B.end, "E0708", "this closure can reach its end without returning a value")
        .note("it must return " + tc.str(F.ret));
  pop();
  terminate(Term::Return, B.end);
  return d.errors() == before;
}

template <class F> static void eachOperand(Body &b, F f) {
  for (auto &bl : b.blocks) {
    for (auto &s : bl.stmts) {
      f(s.rv.a);
      f(s.rv.b);
      for (auto &o : s.rv.ops)
        f(o);
      for (auto &o : s.args)
        f(o);
      f(s.callee.ptr);
    }
    f(bl.term.cond);
  }
}

// Turns the pointer to the captured variables into the variables themselves.
void Lowerer::ownCaptures() {
  auto fix = [&](Place &p) {
    if (p.local == B.captures && !p.proj.empty())
      p.proj.erase(p.proj.begin());
  };
  eachOperand(B, [&](Operand &o) { fix(o.place); });
  for (auto &b : B.blocks) {
    for (auto &s : b.stmts) {
      fix(s.dest);
      fix(s.rv.place);
    }
    fix(b.term.place);
  }
  for (auto &c : captured_)
    fix(c.inside.p);
  B.locals[B.captures].ty = F.captures;
}

Lowerer::Val Lowerer::closureExpr(const Expr &e, Type *want) {
  Type *w = want ? tc.strip(want) : nullptr;
  if (w && w->k != TK::Fn && w->k != TK::Closure)
    w = nullptr;
  FnInst *f = P.closureInst(F, e.fn.get(), env);
  f->ret = w ? w->elem : tc.infer();
  auto in = std::make_unique<Lowerer>(P, *f);
  in->outer_ = this;
  in->closure_ = &e;
  in->outerConsts_ = env.consts.size();
  in->comptime_ = comptime_;
  in->hidden = hidden;
  in->unsafe_ = unsafe_;
  in->overflow_ = overflow_;
  if (!in->closureBody(w)) {
    f->failed = true;
    return errorVal();
  }
  std::vector<Type *> params;
  for (int i = 1; i < in->B.captures; i++)
    params.push_back(in->B.locals[i].ty);
  if (in->captured_.empty()) { // an ordinary function
    in->B.params--;
    closures_.push_back(std::move(in));
    Value v = Value::of(Value::Fn);
    v.fn = f;
    return constVal(v, tc.fn(params, f->ret));
  }

  auto unique = [&](Type *t) { return tc.needsFree(t) || (!tc.hasInfer(t) && !tc.isCopy(t)); };
  ClosureKind k = ClosureKind::Shared;
  Rvalue r;
  r.k = Rvalue::Agg;
  r.fn = f;
  for (auto &c : in->captured_) {
    r.ops.push_back(c.value.op);
    if (!c.byRef && tc.needsFree(c.value.ty))
      k = ClosureKind::Owned;
    else if (k != ClosureKind::Owned && unique(c.value.ty))
      k = ClosureKind::Mut;
  }
  // Does the body give away something that it captured by value?
  bool once = k == ClosureKind::Owned && w && w->k == TK::Closure && w->closure() == ClosureKind::Once;
  eachOperand(in->B, [&](Operand &o) {
    if (o.k == Operand::Consume && o.place.local == in->B.captures && o.place.proj.size() > 1 &&
        !in->captured_[o.place.proj[1].i].byRef && unique(placeType(tc, in->B, o.place)))
      once = true;
  });
  if (once) {
    k = ClosureKind::Once;
    in->ownCaptures();
  } else {
    in->B.locals[in->B.captures].ty = tc.ptr(f->captures, Own::Borrowed, k != ClosureKind::Shared, false);
  }
  closures_.push_back(std::move(in));
  return fromRvalue(std::move(r), tc.closure(params, f->ret, k), e.loc);
}

// Runs once the enclosing function's types are known.
void Lowerer::finishClosure() {
  unsigned before = d.errors();
  for (auto &f : F.captures->fields)
    f.type = tc.resolve(f.type);
  finalize();
  F.ret = B.locals[0].ty;
  for (unsigned i = 1; i <= B.params; i++)
    F.params.push_back(B.locals[i].ty);
  Layout l = tc.layout(F.captures);
  if (l.size > kCaptureSize || l.align > 8)
    d.error(closure_->loc, "E1704", l.align > 8 ? "a closure cannot capture values aligned to more than 8 bytes"
                                                : "this closure captures " + std::to_string(l.size) +
                                                      " bytes, but there is only room for " + std::to_string(kCaptureSize))
        .note("closures never allocate memory on their own")
        .help("put the variables in a struct and capture a pointer to it");
  bool owns = B.locals[B.captures].ty->k == TK::Ptr && tc.needsFree(F.captures);
  if (owns && d.errors() == before) {
    FnInst *r = P.closureInst(F, F.decl, env);
    r->captures = F.captures;
    r->ret = tc.voidT;
    r->params = {F.captures};
    r->checked = true;
    F.release = r;
    Lowerer g(P, *r);
    g.push();
    Place p;
    p.local = g.rawLocal(F.captures, closure_->loc);
    g.B.params = 1;
    for (size_t i = 0; i < captured_.size(); i++)
      if (!captured_[i].byRef && !g.release(p.with(Proj::Field, i), F.captures->fields[i].type, captured_[i].loc))
        d.error(captured_[i].loc, "E1707", "the closure owns '" + captured_[i].name + "', but the compiler cannot tell how to release a " +
                                               tc.str(F.captures->fields[i].type))
            .help("give the type a 'fn drop(Self self)' method, or release '" + captured_[i].name + "' inside the closure");
    g.terminate(Term::Return, closure_->loc);
    g.finalize();
  }
  F.failed = d.errors() != before;
}

// The type's own 'fn drop(Self self)'. Other methods of that name do not count.
bool Lowerer::findDrop(Type *t, FnRef &m) {
  if (!P.findMethod(t, "drop", m) || m.decl->params.size() != 1)
    return false;
  Signature s = P.signature(m);
  return tc.strip(s.params[0]) == tc.strip(t) && s.ret->k == TK::Void;
}

// Would release() work for a value of type t?
bool Lowerer::canRelease(Type *t) {
  std::set<Type *> seen;
  return canRelease(t, seen, 0);
}

bool Lowerer::canRelease(Type *t, std::set<Type *> &seen, int depth) {
  t = tc.strip(t);
  if (!tc.needsFree(t) || !seen.insert(t).second)
    return true;
  if (depth > 100) // a generic type that contains ever larger versions of itself
    return false;
  if (t->k == TK::Closure)
    return t->closure() != ClosureKind::Once;
  if (t->isPtrLike()) {
    Type *to = tc.strip(t->elem);
    return !(to->decl && to->decl->opaque) && (!tc.needsFree(to) || (t->k == TK::Ptr && canRelease(to, seen, depth + 1)));
  }
  if (t->k == TK::Array)
    return canRelease(t->elem, seen, depth + 1);
  if (FnRef m; findDrop(t, m))
    return !m.decl->isUnsafe; // nobody vouches for an automatic call
  if (t->k != TK::Struct && t->k != TK::Union)
    return false;
  tc.complete(t);
  bool ok = true;
  for (auto &f : t->fields)
    ok = ok && canRelease(f.type, seen, depth + 1);
  for (auto &v : t->variants)
    for (auto *p : v.payload)
      ok = ok && canRelease(p, seen, depth + 1);
  return ok;
}

// Emits code that releases the value of type t stored at p, if the compiler
// knows how.
bool Lowerer::release(const Place &p, Type *t, Loc l, int depth) {
  t = tc.strip(t);
  if (!tc.needsFree(t))
    return true;
  Operand v;
  v.k = Operand::Consume;
  v.place = p;
  v.ty = t;
  Inst i{};
  i.k = Inst::Call;
  i.loc = l;
  auto call = [&](const FnRef &f, Operand arg) {
    i.callee.decl = f.decl;
    i.callee.mod = f.mod;
    i.callee.impl = f.impl;
    i.callee.env = f.env;
    i.args = {std::move(arg)};
    i.dest.local = rawLocal(tc.voidT, l);
    emit(std::move(i));
  };
  if (t->k == TK::Closure) {
    if (t->closure() == ClosureKind::Once)
      return false;
    i.callee.k = Callee::Release;
    i.callee.ptr = v;
    i.dest.local = rawLocal(tc.voidT, l);
    emit(std::move(i));
    return true;
  }
  auto discard = [&] { // in a function of its own
    if (!canRelease(t))
      return false;
    FnRef f = P.genericRef(P.prelude()->symbols.at("discard"), P.prelude());
    f.env.types = {{"T", t}};
    call(f, v);
    return true;
  };
  if (depth > 8)
    return discard();
  if (t->isPtrLike()) {
    bool fat = tc.isFat(t);
    if (tc.needsFree(t->elem) || (fat && t->nullable)) {
      if (t->k == TK::Slice)
        return false;
      int null = rawLocal(tc.boolT, l), some = newBlock(), done = newBlock();
      Rvalue r;
      r.k = Rvalue::Bin;
      r.op = "==";
      r.a = v;
      r.a.k = Operand::Copy;
      r.b = constant(Value::of(Value::Null), t);
      r.ty = tc.boolT;
      Place np;
      np.local = null;
      assign(np, r, l);
      branch(copyOf(null), done, some, l);
      B.blocks[cur_].term.onNull = true;
      B.blocks[cur_].term.place = p;
      setBlock(some);
      bool ok = true;
      if (fat) {
        FnRef f;
        P.findMethod(t->elem, kRelease, f);
        call(f, coerce({v, t}, tc.withNull(t, false), l).op);
      } else {
        ok = release(p.with(Proj::Deref), t->elem, l, depth + 1);
      }
      jump(done, l);
      setBlock(done);
      if (!ok)
        return false;
      if (fat)
        return true;
    }
    if (fat) {
      FnRef f;
      P.findMethod(t->elem, kRelease, f);
      call(f, v);
      return true;
    }
    FnRef f = P.genericRef(P.prelude()->symbols.at(t->k == TK::Slice ? "free_array" : "free"), P.prelude());
    call(f, coerce({v, t}, P.signature(f).params[0], l).op);
    return true;
  }
  if (t->k == TK::Array) {
    if (!canRelease(t->elem))
      return false;
    dropArray({v, t}, l);
    return true;
  }
  if (FnRef m; findDrop(t, m)) {
    if (m.decl->isUnsafe)
      return false;
    call(m, v);
    return true;
  }
  if (depth > 0) // because the type may contain itself
    return discard();
  if (t->k == TK::Union) {
    tc.complete(t);
    int disc = rawLocal(tc.i32, l), done = newBlock();
    Rvalue r;
    r.k = Rvalue::Discr;
    r.place = p;
    r.ty = tc.i32;
    Place dp;
    dp.local = disc;
    assign(dp, r, l);
    bool ok = true;
    for (size_t n = 0; n < t->variants.size(); n++) {
      int yes = newBlock(), no = newBlock();
      Term &x = terminate(Term::Switch, l);
      x.cond = copyOf(disc);
      x.cases = {{(int)n, yes}};
      x.f = no;
      x.onVariant = true;
      x.place = p;
      edge(yes);
      edge(no);
      setBlock(yes);
      for (size_t i = 0; i < t->variants[n].payload.size(); i++)
        ok &= release(p.with(Proj::Downcast, n).with(Proj::Field, i), t->variants[n].payload[i], l, depth + 1);
      jump(done, l);
      setBlock(no);
    }
    jump(done, l);
    setBlock(done);
    return ok;
  }
  if (t->k != TK::Struct)
    return false;
  for (size_t n = 0; n < tc.complete(t)->fields.size(); n++)
    if (!release(p.with(Proj::Field, n), t->fields[n].type, l, depth + 1))
      return false;
  return true;
}

void Lowerer::dropArray(Val items, Loc l) {
  Type *t = tc.strip(items.ty);
  core("drop_array", {items, constVal(Value::of(Value::Null), tc.ptr(t->elem, Own::Raw, false, true)),
                      constVal(Value::integer(t->count), tc.usize)}, l);
}

// Uses a function or closure as a closure of another kind.
Lowerer::Val Lowerer::toClosure(Val v, Type *to, Loc l, const char *what) {
  Type *from = tc.shallow(v.ty);
  ClosureKind k = to->closure();
  if (!tc.unify(tc.closure(from->args, from->elem, k), to)) {
    mismatch(to, from, l, what);
    return errorVal();
  }
  Rvalue r;
  r.k = Rvalue::Agg; // finalize() fills in the code
  r.a = v.op;
  if (from->k == TK::Fn) {
    r.ops = {v.op};
    r.a = {};
    return fromRvalue(r, to, l);
  }
  ClosureKind h = from->closure();
  if (h == k) {
    v.ty = v.op.ty = to;
    return v;
  }
  if (h == ClosureKind::Owned && k == ClosureKind::Mut) { // lend it for the duration of the use
    if (v.m == Mutability::Shared) {
      d.error(l, "E2004", "calling a " + tc.str(from) + " needs exclusive access to it");
      return errorVal();
    }
    PlaceV p;
    p.p = toPlace(v, l);
    p.ty = from;
    r.ops = {refTo(p, true, l).op};
    r.a = {};
    return fromRvalue(r, to, l);
  }
  if (h == ClosureKind::Shared || (h == ClosureKind::Mut && k != ClosureKind::Shared)) {
    r.k = Rvalue::Cast;
    r.cast = CastK::Closure;
    return fromRvalue(r, to, l);
  }
  auto &e = d.error(l, "E0304", "expected " + tc.str(to) + ", found " + tc.str(from));
  if (h == ClosureKind::Once)
    e.note("this closure gives away something it captured, so it can only run once");
  else if (k == ClosureKind::Once)
    e.note("calling this closure once would not release what it owns");
  else
    e.note("this closure may change what it captured").help("use the type '@mut closure(...)' where it is called");
  return errorVal();
}

} // namespace c30
