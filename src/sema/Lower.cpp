// Lowering: function setup, scopes, statements and patterns.
#include "sema/Lower.h"
#include <algorithm>
#include <utility>

namespace c30 {
using namespace mir;

Lowerer::Lowerer(Program &p, FnInst &f) : P(p), F(f), B(f.body), tc(p.tc), d(p.diag), mod(f.mod), env(f.env) {
  comptime_ = f.decl->isComptime;
  if (f.decl->attr("wrap"))
    overflow_ = Overflow::Wrap;
  if (f.decl->attr("saturate"))
    overflow_ = Overflow::Saturate;
  B.locals.push_back({"", f.ret, f.decl->loc});
  cur_ = newBlock();
  reach_[0] = 1;
}

// --- blocks ---

int Lowerer::newBlock() {
  B.blocks.emplace_back();
  reach_.push_back(0);
  return B.blocks.size() - 1;
}
void Lowerer::setBlock(int b) { cur_ = b; }
void Lowerer::edge(int to) {
  if (reach_[cur_])
    reach_[to] = 1;
}
Term &Lowerer::terminate(Term::Kind k, Loc l) {
  Term &t = B.blocks[cur_].term;
  t.k = k;
  t.loc = l;
  t.isUnsafe = inUnsafe();
  return t;
}
void Lowerer::jump(int to, Loc l) {
  terminate(Term::Goto, l).t = to;
  edge(to);
}
void Lowerer::branch(Operand c, int t, int f, Loc l) {
  Term &x = terminate(Term::Br, l);
  x.cond = std::move(c);
  x.t = t;
  x.f = f;
  edge(t);
  edge(f);
}

Inst &Lowerer::emit(Inst i) {
  i.isUnsafe = inUnsafe();
  // Moving a variable cancels its deferred cleanup (RFC-0004 §8.2).
  std::vector<int> moved;
  auto scan = [&](const Operand &o) {
    if (o.k == Operand::Consume && o.place.proj.empty() && flags_.count(o.place.local))
      moved.push_back(flags_[o.place.local]);
  };
  scan(i.rv.a);
  scan(i.rv.b);
  for (auto &o : i.rv.ops)
    scan(o);
  for (auto &o : i.args)
    scan(o);
  scan(i.callee.ptr);
  Loc l = i.loc;
  int at = cur_;
  B.blocks[at].stmts.push_back(std::move(i));
  size_t idx = B.blocks[at].stmts.size() - 1;
  for (int f : moved) {
    Inst s{};
    s.k = Inst::Assign;
    s.loc = l;
    s.dest.local = f;
    s.rv.a = constant(Value::integer(0), tc.boolT);
    s.rv.ty = tc.boolT;
    B.blocks[at].stmts.push_back(std::move(s));
  }
  return B.blocks[at].stmts[idx];
}

void Lowerer::assign(Place dst, Rvalue r, Loc l) {
  Inst i{};
  i.k = Inst::Assign;
  i.loc = l;
  i.dest = std::move(dst);
  i.rv = std::move(r);
  auto flag = i.dest.proj.empty() ? flags_.find(i.dest.local) : flags_.end();
  emit(std::move(i));
  if (flag != flags_.end()) // a new value for the deferred cleanup
    setFlag(flag->second, l);
}

void Lowerer::setFlag(int flag, Loc l) {
  Rvalue r;
  r.a = constant(Value::integer(1), tc.boolT);
  r.ty = tc.boolT;
  Place p;
  p.local = flag;
  assign(p, r, l);
}

void Lowerer::assertion(Operand cond, std::string msg, Loc l) {
  Inst i{};
  i.k = Inst::Assert;
  i.loc = l;
  i.args.push_back(std::move(cond));
  i.msg = std::move(msg);
  emit(std::move(i));
}

int Lowerer::rawLocal(Type *t, Loc l, std::string name) {
  bool named = !name.empty();
  B.locals.push_back({std::move(name), t, l});
  if (named)
    B.locals.back().from = l.end, B.locals.back().to = scopeEnd_;
  return B.locals.size() - 1;
}
int Lowerer::temp(Type *t, Loc l) {
  int id = rawLocal(t, l);
  Action a;
  a.local = id;
  scopes_.back().actions.push_back(a);
  return id;
}
Operand Lowerer::copyOf(int local) {
  Operand o;
  o.k = Operand::Copy;
  o.place.local = local;
  o.ty = B.locals[local].ty;
  return o;
}
Operand Lowerer::constant(Value v, Type *t) {
  Operand o;
  o.k = Operand::Const;
  o.cv = std::move(v);
  o.ty = t;
  return o;
}
Lowerer::Val Lowerer::fromRvalue(Rvalue r, Type *t, Loc l) {
  int id = temp(t, l);
  r.ty = t;
  Place p;
  p.local = id;
  assign(p, std::move(r), l);
  Operand o;
  o.k = Operand::Consume;
  o.place = p;
  o.ty = t;
  return {std::move(o), t};
}
Place Lowerer::toPlace(const Val &v, Loc l) {
  if (v.op.k != Operand::Const)
    return v.op.place;
  Rvalue r;
  r.a = v.op;
  return fromRvalue(std::move(r), v.ty, l).op.place;
}

// --- scopes and cleanup ---

void Lowerer::push() { scopes_.push_back({{}, vars_.size(), env.consts.size()}); }

void Lowerer::pop() {
  if (reachable()) {
    joinThreads(scopes_.back());
    // Reversed copy: running a deferred statement pushes scopes of its own.
    auto acts = scopes_.back().actions;
    for (size_t i = acts.size(); i--;)
      runAction(acts[i], Exit::Normal, acts[i].defer ? acts[i].defer->loc : B.locals[acts[i].local].loc);
  }
  vars_.resize(scopes_.back().vars);
  env.consts.resize(scopes_.back().consts);
  scopes_.pop_back();
}

// Leaves every scope above `depth` without closing them, for early exits.
void Lowerer::cleanup(size_t depth, Exit e, Loc l) {
  for (size_t s = scopes_.size(); s-- > depth;) {
    joinThreads(scopes_[s]);
    auto acts = scopes_[s].actions;
    for (size_t i = acts.size(); i--;)
      runAction(acts[i], e, l);
  }
}

// Gives the scope that was just opened for `block` a place to keep the scoped
// threads it starts.
void Lowerer::threadScope(const Stmt &b) {
  if (!b.spawns || comptime_)
    return;
  int t = core("scope_begin", {}, b.loc).op.place.local;
  scopes_.back().threads = t;
  scopes_.back().end = {b.loc.file, b.loc.end - 1, b.loc.end};
}

// This comes before anything else that leaving the scope does, because the
// threads may be using its variables.
void Lowerer::joinThreads(const Scope &s) {
  if (s.threads < 0)
    return;
  PlaceV t;
  t.p.local = s.threads;
  t.ty = B.locals[s.threads].ty;
  Loc l = s.end;
  push();
  core("scope_join", {refTo(t, true, l), constVal(Value::str(d.str(l)), tc.string)}, l);
  pop();
}

void Lowerer::runAction(Action a, Exit e, Loc l) {
  if (a.unlock) {
    PlaceV g;
    g.p.local = a.local;
    g.ty = B.locals[a.local].ty;
    push();
    core("lock_exit", {refTo(g, true, l)}, l);
    pop();
    return;
  }
  if (!a.defer) {
    Inst i{};
    i.k = Inst::Dead;
    i.loc = l;
    i.dest.local = a.local;
    emit(std::move(i));
    return;
  }
  int done = newBlock();
  if (a.defer->onErr) { // RFC-0004 §8.3
    if (e == Exit::Normal || e == Exit::Ok) {
      jump(done, l);
      setBlock(done);
      return;
    }
    if (e == Exit::Unknown) {
      int disc = rawLocal(tc.i32, l), run = newBlock();
      Rvalue r;
      r.k = Rvalue::Discr;
      r.place.local = 0;
      r.ty = tc.i32;
      Place dp;
      dp.local = disc;
      assign(dp, r, l);
      Term &t = terminate(Term::Switch, l);
      t.cond = copyOf(disc);
      t.cases = {{1, run}};
      t.f = done;
      t.onVariant = true;
      t.place.local = 0;
      edge(run);
      edge(done);
      setBlock(run);
    }
  }
  for (int g : a.guards) {
    int run = newBlock();
    branch(copyOf(flags_[g]), run, done, l);
    Term &t = B.blocks[cur_].term;
    t.onFlag = true;
    t.place.local = g;
    setBlock(run);
  }
  auto vars = vars_;
  auto consts = env.consts;
  env.consts = a.consts;
  auto loops = std::move(loops_);
  loops_.clear();
  vars_.resize(std::min(vars_.size(), a.vars));
  int us = unsafe_;
  bool id = inDefer_;
  size_t around = deferScopes_;
  unsafe_ = a.unsafeDepth;
  inDefer_ = true;
  deferScopes_ = scopes_.size();
  push();
  stmt(*a.defer->s1);
  pop();
  inDefer_ = id;
  deferScopes_ = around;
  unsafe_ = us;
  vars_ = std::move(vars);
  env.consts = std::move(consts);
  loops_ = std::move(loops);
  jump(done, l);
  setBlock(done);
}

void Lowerer::declare(const std::string &name, int local) { vars_.push_back({name, local}); }

int Lowerer::declareLocal(const std::string &name, Type *t, bool isLet, Loc l) {
  int id = rawLocal(t, l, name);
  B.locals[id].isLet = isLet;
  Action a;
  a.local = id;
  scopes_.back().actions.push_back(a);
  declare(name, id);
  return id;
}

int Lowerer::lookupVar(const std::string &n) const {
  for (size_t i = vars_.size(); i--;)
    if (vars_[i].name == n)
      return vars_[i].local;
  return -1;
}

void Lowerer::privateField(Type *t, size_t field, Loc l) {
  d.error(l, "E0602", "field '" + t->fields[field].name + "' of '" + t->decl->name + "' is private to " +
                          (t->mod->isPrelude ? "the standard library" : "module '" + t->mod->name + "'"))
      .help("use the functions that its module exports");
}

void Lowerer::needUnsafe(Loc l, const std::string &what) {
  if (!inUnsafe())
    d.error(l, "E0801", what + " requires 'unsafe'").help("wrap the operation in 'unsafe { ... }'");
}

std::string Lowerer::source(Loc l) const { return d.file(l.file).text.substr(l.begin, l.end - l.begin); }

Type *Lowerer::typeOf(const TypeExpr &t, PtrDefault def, bool infer) {
  return P.resolveType(t, {mod, &env, def, infer});
}

// --- entry points ---

void Lowerer::function() {
  push();
  scopeEnd_ = F.decl->body->loc.end;
  size_t rt = 0;
  for (auto &p : F.decl->params) {
    if (p.isComptime)
      continue;
    int id = declareLocal(p.name, F.params[rt++], false, p.loc);
    B.locals[id].isParam = true;
  }
  B.params = rt;
  B.end = {F.decl->body->loc.file, F.decl->body->loc.end - 1, F.decl->body->loc.end};
  if (F.decl->isUnsafe)
    unsafe_++;
  threadScope(*F.decl->body);
  // Parameters and the body's own variables are released together.
  for (auto &s : F.decl->body->body)
    stmt(*s);
  if (reachable() && tc.shallow(F.ret)->k != TK::Void && tc.shallow(F.ret)->k != TK::Error) {
    d.error(B.end, "E0708", "'" + F.decl->name + "' can reach its end without returning a value")
        .note(F.decl->type->loc, "it must return " + tc.str(F.ret));
  }
  pop();
  terminate(Term::Return, B.end);
  finalize();
}

void Lowerer::exprBody(const Expr &e, Type *want) {
  comptime_ = true;
  B.end = e.loc;
  push();
  Val v = want ? exprTo(e, want, nullptr) : expr(e);
  if (!want)
    F.ret = B.locals[0].ty = v.ty;
  Rvalue r;
  r.a = v.op;
  r.ty = v.ty;
  Place p;
  p.local = 0;
  assign(p, std::move(r), e.loc);
  pop();
  terminate(Term::Return, e.loc);
  finalize();
  F.ret = B.locals[0].ty;
}

void Lowerer::blockBody(const Stmt &s) {
  comptime_ = true;
  B.end = s.loc;
  push();
  block(s);
  pop();
  terminate(Term::Return, s.loc);
  finalize();
}

void Lowerer::stepBody(const std::string &name, Type *t, const Value &v, const Expr &step) {
  comptime_ = true;
  B.end = step.loc;
  push();
  int id = declareLocal(name, t, false, step.loc);
  Rvalue r;
  r.a = constant(v, t);
  r.ty = t;
  Place p;
  p.local = id;
  assign(p, r, step.loc);
  expr(step);
  r.a = copyOf(id);
  p.local = 0;
  assign(p, r, step.loc);
  pop();
  terminate(Term::Return, step.loc);
  finalize();
}

void lowerFunction(Program &p, FnInst &f) { Lowerer(p, f).function(); }
void lowerExprBody(Program &p, FnInst &f, const Expr &e, Type *want, const std::set<std::string> *hidden) {
  Lowerer l(p, f);
  if (hidden)
    l.hidden = *hidden;
  l.exprBody(e, want);
}
void lowerBlockBody(Program &p, FnInst &f, const Stmt &s, const std::set<std::string> *hidden) {
  Lowerer l(p, f);
  if (hidden)
    l.hidden = *hidden;
  l.blockBody(s);
}
void lowerStepBody(Program &p, FnInst &f, const std::string &name, Type *t, const Value &v, const Expr &step) {
  Lowerer(p, f).stepBody(name, t, v, step);
}

void Lowerer::checkStorage(Type *t, Loc l, bool bounds) {
  P.checkComplete(t, l);
  if (tc.layout(t).size > tc.maxSize)
    d.error(l, "E0353", tc.str(t) + " is too large to exist in memory");
  if (bounds && t->isNominal() && !t->decl->generics.empty()) {
    GenericEnv e;
    for (size_t i = 0; i < t->args.size(); i++)
      e.types.push_back({t->decl->generics[i].name, t->args[i]});
    P.checkBounds(t->decl->generics, e, t->mod, l);
  }
}

// The allocation functions hand out zeroed memory from calloc().
bool Lowerer::checkAllocation(const Inst &s) {
  auto &c = s.callee;
  bool vec = c.env.self && c.env.self->isNominal() && c.env.self->decl->name == "Vec" && c.decl->name == "push";
  if (!vec && (c.env.self || (c.decl->name != "alloc" && c.decl->name != "alloc_array")))
    return true;
  unsigned before = d.errors();
  Type *t = c.env.types.at(0).second;
  checkStorage(t, s.loc);
  if (!vec && c.decl->name == "alloc" && !tc.zeroValid(t))
    d.error(s.loc, "E0354", "alloc() returns zeroed memory, which is not a valid " + tc.str(t))
        .help("make pointers inside it nullable with '*?', or give its enums a variant with value 0");
  return d.errors() == before;
}

// A pointer promises an aligned address, which packed fields do not have.
void Lowerer::checkAlignment(const Inst &s) {
  const Place &p = s.rv.place;
  bool packed = false;
  for (size_t i = 0; i < p.proj.size(); i++) {
    Type *t = tc.strip(placeType(tc, B, p, i));
    if (p.proj[i].k == Proj::Deref)
      packed = false;
    else if (p.proj[i].k == Proj::Field && t->k == TK::Struct && t->decl->attr("packed"))
      packed = true;
  }
  Type *t = tc.strip(placeType(tc, B, p));
  if (t->k == TK::Error || t->k == TK::Unsized)
    return;
  if (packed && tc.layout(t).align > 1)
    d.error(s.loc, "E0355", "cannot borrow '" + placeName(tc, B, p) + "', which may be misaligned in a @packed struct")
        .help("copy it into a variable first");
}

// Replaces inference variables by their solutions and settles which uses are
// copies and which are moves.
void Lowerer::finalize() {
  bool bad = false;
  auto fix = [&](Type *&t) {
    if (t)
      t = tc.resolve(t);
  };
  for (auto &l : B.locals)
    P.settle(l.ty);
  for (auto &l : B.locals) {
    fix(l.ty);
    if (tc.hasInfer(l.ty) && !bad) {
      bad = true;
      std::string n = l.name.empty() ? "this expression" : "'" + l.name + "'";
      d.error(l.loc, "E0301", "unable to infer the type of " + n)
          .note("the compiler got as far as " + tc.str(l.ty))
          .help("add an explicit type");
    }
  }
  if (bad)
    return;
  for (auto &c : closures_)
    c->finishClosure();
  auto op = [&](Operand &o) {
    fix(o.ty);
    if (o.k == Operand::Consume)
      o.k = tc.isCopy(placeType(tc, B, o.place)) ? Operand::Copy : Operand::Move;
  };
  auto request = [&](const FnRef &f, Loc at) {
    size_t known = P.instances().size();
    FnInst *inst = P.instance(f);
    if (P.instances().size() > known) {
      inst->user = &F;
      inst->usedAt = at;
      inst->generation = F.generation + 1;
      if (inst->generation > (int)P.opts.recursionLimit) {
        d.error(at, "E0352", "'" + f.decl->name + "' needs an endless series of generic instances")
            .help("stop the recursion with 'comptime if'");
        inst->lowered = inst->failed = true;
      }
    }
    return inst;
  };
  for (auto &l : B.locals)
    checkStorage(l.ty, l.loc, l.name.empty()); // a variable's initializer is checked already
  for (auto &b : B.blocks) {
    for (auto &s : b.stmts) {
      if (s.k == Inst::Assign && (s.rv.k == Rvalue::Ref || s.rv.k == Rvalue::RefRange))
        checkAlignment(s);
      op(s.rv.a);
      op(s.rv.b);
      fix(s.rv.ty);
      for (auto &o : s.rv.ops)
        op(o);
      for (auto &o : s.args)
        op(o);
      if (s.k == Inst::Assign && s.rv.k == Rvalue::Agg && s.rv.ty->k == TK::Closure && !s.rv.fn)
        s.rv.fn = P.forwarder(s.rv.ty, s.rv.ops[0].ty);
      if (s.k == Inst::Assign && s.rv.k == Rvalue::Cast && s.rv.cast == CastK::Dynamic) {
        Type *t = tc.shallow(tc.strip(s.rv.a.ty)->elem);
        Decl *protocol = tc.shallow(tc.strip(s.rv.ty)->elem)->decl;
        auto &table = P.vtable(t, protocol);
        FnRef impl;
        if (table.empty() && P.implements(t, protocol, &impl))
          for (auto &m : protocol->members) {
            FnRef f = impl;
            if (m->name == kRelease) {
              if (!canRelease(t)) { // no owned pointer to it exists
                table.push_back(nullptr);
                continue;
              }
              f = {P.prelude()->symbols.at("release_box"), P.prelude(), nullptr, {}};
              f.env.types.push_back({"T", t});
            } else {
              for (auto &x : impl.impl->members)
                if (x->name == m->name)
                  f.decl = x.get();
              if (!f.decl)
                continue; // reported already
            }
            table.push_back(request(f, s.loc));
          }
      }
      if (s.k != Inst::Call)
        continue;
      op(s.callee.ptr);
      if (s.callee.k == Callee::Fn) {
        for (auto &t : s.callee.env.types) {
          fix(t.second);
          if (tc.hasInfer(t.second)) {
            d.error(s.loc, "E0301", "unable to infer type parameter '" + t.first + "' of '" + s.callee.decl->name + "'")
                .help("write it explicitly, as in '" + s.callee.decl->name + "<...>(...)'");
            return;
          }
        }
        fix(s.callee.env.self);
        if (!P.checkBounds(s.callee.decl->generics, s.callee.env, s.callee.mod, s.loc))
          continue; // its body would only repeat the problem
        if (s.callee.mod->isPrelude && !checkAllocation(s))
          continue;
        s.callee.inst = request({s.callee.decl, s.callee.mod, s.callee.impl, s.callee.env}, s.loc);
      }
    }
    op(b.term.cond);
  }
}

// --- statements ---

void Lowerer::block(const Stmt &s) {
  push();
  uint32_t outer = std::exchange(scopeEnd_, s.loc.end);
  threadScope(s);
  // In a generic function this may be true of one instance only.
  bool warned = !env.types.empty() || !env.consts.empty();
  for (auto &x : s.body) {
    if (!reachable() && !warned) {
      warned = true;
      d.warn(x->loc, "W0104", "unreachable statement");
    }
    stmt(*x);
  }
  scopeEnd_ = outer;
  pop();
}

void Lowerer::stmt(const Stmt &s) {
  switch (s.kind) {
  case Stmt::Let:
    return let(s);
  case Stmt::Block:
    return block(s);
  case Stmt::Unsafe:
    if (comptime_)
      d.error(s.loc, "E1609", "'unsafe' is not allowed in compile-time code");
    unsafe_++;
    block(*s.s1);
    unsafe_--;
    return;
  case Stmt::ExprS: {
    push();
    Val v = s.e->kind == Expr::Match ? matchExpr(*s.e, nullptr, true) : expr(*s.e);
    Type *t = tc.shallow(v.ty);
    if (t->k == TK::Union && t->decl == P.resultDecl() && !inUnsafe())
      d.error(s.loc, "E0701", "this Result must be handled")
          .help("propagate it with '?', or use 'match' or 'if let'"); // RFC-0007 §10
    static const std::set<Expr::Kind> useless = {Expr::Int,  Expr::Float, Expr::Bool,   Expr::Char,  Expr::Str,
                                                 Expr::Path, Expr::Binary, Expr::Unary, Expr::Member, Expr::Index,
                                                 Expr::Deref, Expr::Cast, Expr::SizeOf};
    if (useless.count(s.e->kind) && t->k != TK::Error && t->k != TK::Never)
      d.warn(s.loc, "W0103", "this expression has no effect");
    if (v.op.k == Operand::Consume && !v.op.place.proj.empty()) { // read it, so that the checks see it
      Rvalue r;
      r.a = v.op;
      fromRvalue(std::move(r), v.ty, s.loc);
    }
    pop();
    return;
  }
  case Stmt::If: {
    int t = newBlock(), f = newBlock(), end = s.s2 ? newBlock() : f;
    cond(*s.e, t, f);
    setBlock(t);
    block(*s.s1);
    jump(end, s.loc);
    if (s.s2) {
      setBlock(f);
      stmt(*s.s2);
      jump(end, s.loc);
    }
    setBlock(end);
    return;
  }
  case Stmt::IfLet: case Stmt::WhileLet: {
    bool isLoop = s.kind == Stmt::WhileLet;
    int head = newBlock(), miss = newBlock(), end = newBlock();
    jump(head, s.loc);
    setBlock(head);
    size_t depth = scopes_.size();
    push();
    Place p;
    Type *t;
    bool move = scrutinee(*s.e, p, t);
    Pat pat = pattern(*s.pat, t);
    testPattern(pat, p, miss);
    auto save = scopes_.back();
    push();
    uint32_t outer = std::exchange(scopeEnd_, s.s1->loc.end);
    bindPattern(pat, p, move, true);
    scopeEnd_ = outer;
    if (isLoop)
      loops_.push_back({end, head, depth});
    block(*s.s1);
    if (isLoop)
      loops_.pop_back();
    pop();
    // Leave the scrutinee's scope on the matching path, then on the other.
    if (reachable()) {
      auto keep = scopes_.back();
      cleanup(depth, Exit::Normal, s.loc);
      scopes_.back() = keep;
    }
    jump(isLoop ? head : end, s.loc);
    setBlock(miss);
    scopes_.back() = save;
    pop();
    if (s.s2)
      stmt(*s.s2);
    jump(end, s.loc);
    setBlock(end);
    return;
  }
  case Stmt::While:
    return loop(s.e.get(), nullptr, *s.s1, true);
  case Stmt::DoWhile:
    return loop(s.e.get(), nullptr, *s.s1, false);
  case Stmt::For: {
    push();
    uint32_t outer = std::exchange(scopeEnd_, s.s1->loc.end);
    if (s.init)
      stmt(*s.init);
    scopeEnd_ = outer;
    loop(s.e.get(), s.e2.get(), *s.s1, true);
    pop();
    return;
  }
  case Stmt::ForIn:
    return forIn(s);
  case Stmt::Return:
    if (inDefer_) {
      d.error(s.loc, "E0403", "'return' is not allowed in deferred code");
      return;
    }
    return returnValue(s.e.get(), s.loc);
  case Stmt::Break: case Stmt::Continue: {
    bool brk = s.kind == Stmt::Break;
    if (loops_.empty()) {
      d.error(s.loc, "E0404", std::string("'") + (brk ? "break" : "continue") + "' outside of a loop");
      return;
    }
    Loop l = loops_.back();
    cleanup(l.depth, Exit::Normal, s.loc);
    jump(brk ? l.brk : l.cont, s.loc);
    setBlock(newBlock());
    return;
  }
  case Stmt::Defer:
    return deferStmt(s);
  case Stmt::Guard: case Stmt::GuardLet: case Stmt::GuardBind:
    return guard(s);
  case Stmt::ComptimeIf: {
    Value v;
    if (!evalHere(*s.e, tc.boolT, v))
      return;
    if (v.i)
      block(*s.s1);
    else if (s.s2)
      stmt(*s.s2);
    return;
  }
  case Stmt::ComptimeBlock: {
    if (comptime_)
      return block(*s.s1);
    std::set<std::string> names = hidden;
    for (auto &v : vars_)
      names.insert(v.name);
    P.evalBlock(*s.s1, mod, env, &names);
    return;
  }
  case Stmt::ComptimeFor:
    return comptimeFor(s);
  }
}

// Picks up the ownership of `i32* p = init;` from the initializer.
Type *Lowerer::adoptOwnership(Type *want, Type *init) {
  want = tc.shallow(want);
  init = tc.shallow(init);
  if (want->isPtrLike()) {
    Type *from = init->isPtrLike() ? tc.shallow(init->elem) : tc.error;
    if (want->k == TK::Slice && init->k == TK::Ptr && from->k == TK::Array) // `array<T> s = &fixed;`
      from = from->elem;
    Type *e = adoptOwnership(want->elem, from);
    Type *r = want->k == TK::Slice ? tc.slice(e, want->own, want->mut) : tc.ptr(e, want->own, want->mut, want->nullable);
    if (want->own != Own::Unspec)
      return r;
    bool raw = inUnsafe() && want->k == TK::Ptr && init->k == TK::Ptr && init->own != Own::Owned; // RFC-0020 §13
    if (init->isPtrLike())
      return raw ? tc.withOwn(r, Own::Raw, false) : tc.withOwn(r, init->own, init->mut);
    return inUnsafe() ? tc.withOwn(r, Own::Raw, false) : r;
  }
  if (want->isNominal() && !want->args.empty() && init->decl == want->decl) {
    std::vector<Type *> as;
    for (size_t i = 0; i < want->args.size(); i++)
      as.push_back(adoptOwnership(want->args[i], init->args[i]));
    return tc.nominal(want->k, want->decl, want->mod, as);
  }
  return want;
}

static bool hasUnspec(TypeCtx &tc, Type *t) {
  t = tc.shallow(t);
  if (t->isPtrLike() && t->own == Own::Unspec)
    return true;
  bool isFn = t->k == TK::Fn || t->k == TK::Closure;
  if (t->elem && !isFn && hasUnspec(tc, t->elem))
    return true;
  return !isFn && std::any_of(t->args.begin(), t->args.end(), [&](Type *a) { return hasUnspec(tc, a); });
}

void Lowerer::let(const Stmt &s) {
  Type *want = s.type ? typeOf(*s.type, PtrDefault::Local, true) : nullptr;
  if (s.mut == Stmt::ComptimeM || (s.mut == Stmt::ConstM && !want)) {
    Value v;
    Type *t = want ? want : tc.error;
    if (evalHere(*s.e, want, v, &t))
      env.consts.push_back({s.name, {std::move(v), t}});
    else
      env.consts.push_back({s.name, {Value(), tc.error}});
    vars_.push_back({s.name, -2}); // shadows any earlier variable
    return;
  }
  bool isLet = s.mut == Stmt::LetM || s.mut == Stmt::ConstM;
  if (!s.e) {
    if (isLet)
      d.error(s.nameLoc, "E0305", "'let' needs an initializer").help("use 'var' to assign it later");
    if (!want) {
      d.error(s.nameLoc, "E0301", "'" + s.name + "' has neither a type nor an initializer");
      want = tc.error;
    }
    if (hasUnspec(tc, want)) {
      d.error(s.type->loc, "E0410", "this pointer must declare its ownership").help("add @owned, @borrowed or @raw");
      want = tc.error;
    }
    int id = declareLocal(s.name, want, isLet, s.nameLoc);
    // Arrays are usually filled element by element, which the compiler cannot
    // follow. They start out zeroed so that no element is ever garbage.
    if (tc.shallow(want)->k == TK::Array && tc.zeroable(want)) {
      Inst i{};
      i.k = Inst::Zero;
      i.loc = s.loc;
      i.dest.local = id;
      emit(std::move(i));
    }
    return;
  }
  push();
  if (s.e->kind == Expr::Path && s.e->path.size() == 1 && s.e->path[0].name == s.name && lookupVar(s.name) < 0)
    d.error(s.e->loc, "E0306", "'" + s.name + "' is used in its own initializer");
  bool open = want && hasUnspec(tc, want);
  letInit_ = s.e.get();
  Val v = expr(*s.e, open ? nullptr : want);
  if (open) {
    want = adoptOwnership(want, v.ty);
    if (hasUnspec(tc, want) && tc.shallow(v.ty)->k != TK::Error) {
      d.error(s.type->loc, "E0410", "this pointer must declare its ownership").help("add @owned, @borrowed or @raw");
      want = tc.error;
    }
  }
  if (want)
    v = coerce(v, want, s.e->loc, "initializer");
  Type *t = tc.shallow(want ? want : v.ty);
  if (t->k == TK::Null) {
    d.error(s.e->loc, "E0301", "unable to infer a pointer type from 'null'").help("add an explicit type");
    t = tc.error;
  } else if (t->k == TK::Void || t->k == TK::Never) {
    if (t->k == TK::Void)
      d.error(s.e->loc, "E0307", "this expression has no value");
    t = tc.error;
  } else if (t->k == TK::Meta) {
    d.error(s.e->loc, "E1610", "types only exist at compile time").help("use 'type " + s.name + " = ...;' at module level");
    t = tc.error;
  }
  int id = rawLocal(t, s.nameLoc, s.name);
  B.locals[id].from = s.loc.end; // its initializer cannot use it
  B.locals[id].isLet = isLet;
  Rvalue r;
  r.a = v.op;
  r.ty = t;
  Place p;
  p.local = id;
  assign(p, std::move(r), s.loc);
  pop();
  Action a;
  a.local = id;
  scopes_.back().actions.push_back(a);
  declare(s.name, id);
}

void Lowerer::loop(const Expr *c, const Expr *step, const Stmt &body, bool testFirst) {
  int head = newBlock(), run = newBlock(), next = newBlock(), end = newBlock();
  jump(testFirst ? head : run, body.loc);
  setBlock(run);
  auto lowerBody = [&] {
    setBlock(run);
    loops_.push_back({end, next, scopes_.size()});
    block(body);
    loops_.pop_back();
    jump(next, body.loc);
    setBlock(next);
    if (step) {
      push();
      expr(*step);
      pop();
    }
    jump(head, body.loc);
  };
  auto lowerTest = [&] {
    setBlock(head);
    if (c)
      cond(*c, run, end);
    else
      jump(run, body.loc);
  };
  // Lowering in execution order keeps reachability information accurate.
  if (testFirst) {
    lowerTest();
    lowerBody();
  } else {
    lowerBody();
    lowerTest();
  }
  setBlock(end);
}

void Lowerer::forIn(const Stmt &s) {
  push();
  PlaceV src = place(*s.e);
  if (tc.shallow(src.ty)->k == TK::Ptr)
    src = deref(src, s.e->loc);
  src = sliceable(src, false, s.e->loc);
  Type *t = tc.strip(src.ty);
  if (t->k != TK::Array && t->k != TK::Unsized && t->k != TK::String) {
    if (t->k != TK::Error)
      d.error(s.e->loc, "E0308", "cannot iterate over " + tc.str(src.ty));
    pop();
    return;
  }
  // Hold a borrow of the sequence for the whole loop.
  Val seq = t->k == TK::String ? use(src, s.e->loc) : refTo(src, false, s.e->loc);
  Rvalue hold;
  hold.a = seq.op;
  Val held = fromRvalue(hold, seq.ty, s.e->loc);
  Place base = t->k == TK::String ? held.op.place : held.op.place.with(Proj::Deref);
  Type *elem = t->k == TK::String ? tc.u8 : t->elem;
  PlaceV basep{base, src.ty};
  Val n = {elementCount(basep, s.loc), tc.usize};
  int idx = rawLocal(tc.usize, s.loc), test = rawLocal(tc.boolT, s.loc);
  Place ip, tp;
  ip.local = idx;
  tp.local = test;
  Rvalue r;
  r.a = constant(Value::integer(0), tc.usize);
  r.ty = tc.usize;
  assign(ip, r, s.loc);
  int head = newBlock(), run = newBlock(), next = newBlock(), end = newBlock();
  jump(head, s.loc);
  setBlock(head);
  Rvalue c;
  c.k = Rvalue::Bin;
  c.op = "<";
  c.a = copyOf(idx);
  c.b = n.op;
  c.ty = tc.boolT;
  assign(tp, c, s.loc);
  branch(copyOf(test), run, end, s.loc);
  setBlock(run);
  loops_.push_back({end, next, scopes_.size()});
  push();
  PlaceV item{base.with(Proj::Index, idx), elem, Mutability::Shared, "", s.loc};
  Val v = tc.isCopy(elem) ? use(item, s.loc) : refTo(item, false, s.loc);
  int var = declareLocal(s.name, v.ty, s.mut == Stmt::LetM, s.nameLoc);
  B.locals[var].to = s.s1->loc.end;
  Rvalue vr;
  vr.a = v.op;
  vr.ty = v.ty;
  Place vp;
  vp.local = var;
  assign(vp, vr, s.loc);
  block(*s.s1);
  pop();
  loops_.pop_back();
  jump(next, s.loc);
  setBlock(next);
  Rvalue inc;
  inc.k = Rvalue::Bin;
  inc.op = "+";
  inc.a = copyOf(idx);
  inc.b = constant(Value::integer(1), tc.usize);
  inc.ty = tc.usize;
  inc.overflow = Overflow::Wrap;
  assign(ip, inc, s.loc);
  jump(head, s.loc);
  setBlock(end);
  pop();
}

void Lowerer::deferStmt(const Stmt &s) {
  if (s.onErr) {
    Type *r = tc.shallow(F.ret);
    if (!(r->k == TK::Union && r->decl == P.resultDecl()))
      d.error(s.loc, "E0408", "'defer_on_err' needs a function that returns Result");
  }
  Action a;
  a.defer = &s;
  a.vars = vars_.size();
  a.consts = env.consts;
  a.unsafeDepth = unsafe_;
  // Owned variables handed to the deferred call are only cleaned up if they
  // have not been moved elsewhere by then.
  if (s.s1->kind == Stmt::ExprS && s.s1->e->kind == Expr::Call)
    for (auto &arg : s.s1->e->args) {
      const Expr *x = arg.value.get();
      if (x->kind == Expr::Move)
        x = x->a.get();
      int v = x->kind == Expr::Path && x->path.size() == 1 ? lookupVar(x->path[0].name) : -1;
      if (v < 0 || !tc.needsFree(B.locals[v].ty))
        continue;
      if (!flags_.count(v))
        flags_[v] = rawLocal(tc.boolT, s.loc);
      a.guards.push_back(v);
      Inst live{};
      live.k = Inst::Live;
      live.loc = arg.value->loc;
      live.dest.local = v;
      emit(std::move(live));
      setFlag(flags_[v], s.loc);
    }
  scopes_.back().actions.push_back(std::move(a));
}

void Lowerer::guard(const Stmt &s) {
  int ok = newBlock(), miss = newBlock();
  auto otherwise = [&] {
    setBlock(miss);
    block(*s.s1);
    if (reachable()) {
      d.error(s.s1->loc, "E0402", "'guard' else block must diverge")
          .help("end it with 'return', 'break', 'continue' or 'panic(...)'");
      terminate(Term::Unreachable, s.loc);
    }
    setBlock(ok);
  };
  if (s.kind == Stmt::Guard) {
    cond(*s.e, ok, miss);
    otherwise();
    return;
  }
  // Bindings live in the enclosing scope, and so must the scrutinee.
  Place p;
  Type *t;
  if (s.kind == Stmt::GuardLet) {
    bool move = scrutinee(*s.e, p, t);
    Pat pat = pattern(*s.pat, t);
    testPattern(pat, p, miss);
    jump(ok, s.loc);
    otherwise();
    bindPattern(pat, p, move, true);
    return;
  }
  PlaceV v = place(*s.e);
  t = tc.shallow(v.ty);
  if (t->k != TK::Ptr || !t->nullable) {
    if (t->k == TK::Union && t->decl == P.resultDecl())
      d.error(s.e->loc, "E0407", "'guard name = ...' tests a nullable pointer, not a Result")
          .help("write 'guard let Ok(" + s.name + ") = ... else { ... }'");
    else if (t->k != TK::Error)
      d.error(s.e->loc, "E0407", "'guard name = ...' needs a nullable pointer, found " + tc.str(t));
    declareLocal(s.name, tc.error, true, s.nameLoc);
    block(*s.s1);
    return;
  }
  int isNull = rawLocal(tc.boolT, s.loc);
  Rvalue r;
  r.k = Rvalue::Bin;
  r.op = "==";
  r.a.k = Operand::Copy;
  r.a.place = v.p;
  r.a.ty = t;
  r.b = constant(Value::of(Value::Null), t);
  r.ty = tc.boolT;
  Place np;
  np.local = isNull;
  assign(np, r, s.loc);
  branch(copyOf(isNull), miss, ok, s.loc);
  B.blocks[cur_].term.onNull = true;
  B.blocks[cur_].term.place = v.p;
  otherwise();
  // A whole variable is taken over; part of a larger value is borrowed.
  Type *nn = tc.withNull(t, false);
  Val b;
  if (t->own == Own::Owned && !v.p.proj.empty()) {
    Rvalue ref;
    ref.k = Rvalue::Ref;
    ref.reborrow = true;
    ref.place = v.p.with(Proj::Deref);
    b = fromRvalue(ref, tc.withOwn(nn, Own::Borrowed, false), s.e->loc);
  } else {
    b = coerce(use(v, s.e->loc), t->own == Own::Raw ? t : nn, s.e->loc);
  }
  int id = declareLocal(s.name, b.ty, true, s.nameLoc);
  Rvalue init;
  init.a = b.op;
  init.ty = b.ty;
  Place ip;
  ip.local = id;
  assign(ip, init, s.loc);
}

void Lowerer::returnValue(const Expr *e, Loc l) {
  Type *ret = tc.shallow(F.ret);
  Exit how = Exit::Unknown;
  if (ret->k != TK::Union || ret->decl != P.resultDecl())
    how = Exit::Ok;
  if (e) {
    push();
    Val v = expr(*e, ret);
    returned_ |= tc.shallow(v.ty)->k != TK::Never;
    v = coerce(v, ret, e->loc, "return value");
    Module *owner = nullptr;
    if (e->kind == Expr::Call && e->a->kind == Expr::Path && e->a->path.size() == 1 &&
        lookupVar(e->a->path[0].name) < 0 && !P.lookup(mod, e->a->path[0].name, owner, e->loc)) {
      if (e->a->path[0].name == "Ok")
        how = Exit::Ok;
      if (e->a->path[0].name == "Err")
        how = Exit::Err;
    }
    Rvalue r;
    r.a = v.op;
    r.ty = ret;
    Place p;
    p.local = 0;
    assign(p, std::move(r), e->loc);
    pop();
  } else if (ret->k != TK::Void && ret->k != TK::Error && !tc.unify(ret, tc.voidT)) {
    d.error(l, "E0709", "expected a value of type " + tc.str(ret) + " after 'return'");
  }
  cleanup(0, how, l);
  terminate(Term::Return, l);
  setBlock(newBlock());
}

// RFC-0016 §9: the body is lowered once per iteration, so no loop remains.
void Lowerer::comptimeFor(const Stmt &s) {
  if (comptime_) // already running at compile time
    return [&] {
      push();
      stmt(*s.init);
      loop(s.e.get(), s.e2.get(), *s.s1, true);
      pop();
    }();
  const Stmt &i = *s.init;
  Type *t = i.type ? typeOf(*i.type, PtrDefault::Raw) : nullptr;
  Value v;
  if (!evalHere(*i.e, t, v, t ? nullptr : &t))
    return;
  for (uint64_t n = 0;; n++) {
    if (n >= P.opts.iterationLimit) {
      d.error(s.loc, "E1603", "comptime iteration limit (" + std::to_string(P.opts.iterationLimit) + ") exceeded");
      return;
    }
    size_t mark = env.consts.size(), vm = vars_.size();
    env.consts.push_back({i.name, {v, t}});
    vars_.push_back({i.name, -2});
    Value go;
    bool ok = evalHere(*s.e, tc.boolT, go);
    unsigned before = d.errors();
    if (ok && go.i)
      block(*s.s1);
    env.consts.resize(mark);
    vars_.resize(vm);
    if (!ok || !go.i || d.errors() != before || !P.evalStep(i.name, t, v, *s.e2, mod, env))
      return;
  }
}

bool Lowerer::evalHere(const Expr &e, Type *want, Value &out, Type **ty) {
  std::set<std::string> names = hidden;
  for (auto &v : vars_)
    if (v.local >= 0)
      names.insert(v.name);
  for (auto &c : env.consts)
    names.erase(c.first);
  return P.eval(e, want, mod, env, out, ty, &names);
}

bool Lowerer::constCond(const Expr &e, bool &v) {
  if (e.kind == Expr::Bool) {
    v = e.flag;
    return true;
  }
  return false;
}

// Lowers a condition straight to branches, so that `p != null && p->x` keeps
// what each test proved about p.
void Lowerer::cond(const Expr &e, int t, int f) {
  bool k;
  if (constCond(e, k))
    return jump(k ? t : f, e.loc);
  if (e.kind == Expr::Unary && e.op == "!")
    return cond(*e.a, f, t);
  if (e.kind == Expr::Binary && (e.op == "&&" || e.op == "||")) {
    int mid = newBlock();
    if (e.op == "&&")
      cond(*e.a, mid, f);
    else
      cond(*e.a, t, mid);
    setBlock(mid);
    return cond(*e.b, t, f);
  }
  int test = rawLocal(tc.boolT, e.loc);
  Place tp;
  tp.local = test;
  push();
  // Pointer tests: `p == null`, `p != null`, and plain `p`.
  const Expr *ptr = nullptr;
  bool nullOnTrue = false;
  if (e.kind == Expr::Binary && (e.op == "==" || e.op == "!=")) {
    if (e.b->kind == Expr::Null)
      ptr = e.a.get();
    else if (e.a->kind == Expr::Null)
      ptr = e.b.get();
    nullOnTrue = e.op == "==";
  }
  Rvalue r;
  r.ty = tc.boolT;
  Place at;
  bool fact = false;
  if (ptr && ptr->kind != Expr::Null) {
    PlaceV v = place(*ptr);
    Type *pt = tc.shallow(v.ty);
    if (pt->k != TK::Ptr) {
      if (pt->k != TK::Error)
        d.error(e.loc, "E0304", "cannot compare " + tc.str(pt) + " with null");
    } else if (!pt->nullable) {
      d.warn(e.loc, "W0105", tc.str(pt) + " is never null");
    }
    r.k = Rvalue::Bin;
    r.op = "==";
    r.a.k = Operand::Copy;
    r.a.place = v.p;
    r.a.ty = pt;
    r.b = constant(Value::of(Value::Null), pt);
    at = v.p;
    fact = true;
  } else {
    Val v = expr(e);
    Type *vt = tc.strip(v.ty);
    if (vt->k == TK::Int || (vt->k == TK::Ptr && vt->nullable)) { // C truthiness, used by RFC-0007 and RFC-0016
      r.k = Rvalue::Bin;
      r.op = vt->k == TK::Int ? "!=" : "==";
      r.a = v.op;
      if (r.a.k == Operand::Consume)
        r.a.k = Operand::Copy;
      r.b = constant(vt->k == TK::Int ? Value::integer(0) : Value::of(Value::Null), v.ty);
      if (vt->k == TK::Ptr) {
        at = toPlace(v, e.loc);
        fact = true;
      }
    } else {
      v = coerce(v, tc.boolT, e.loc, "condition");
      if (v.op.k == Operand::Const && v.op.cv.k == Value::Int) {
        pop();
        return jump(v.op.cv.i ? t : f, e.loc);
      }
      r.a = v.op;
    }
  }
  assign(tp, r, e.loc);
  pop();
  if (!fact)
    return branch(copyOf(test), t, f, e.loc);
  // Phrased as "is null", which is the form the ownership pass understands.
  branch(copyOf(test), nullOnTrue ? t : f, nullOnTrue ? f : t, e.loc);
  B.blocks[cur_].term.onNull = true;
  B.blocks[cur_].term.place = at;
}

// --- patterns ---

bool Lowerer::scrutinee(const Expr &e, Place &p, Type *&t) {
  if (e.kind == Expr::Move) {
    PlaceV v = place(*e.a);
    Val moved = use(v, e.loc);
    Rvalue r;
    r.a = moved.op;
    Val x = fromRvalue(r, moved.ty, e.loc);
    p = x.op.place;
    t = x.ty;
    return true;
  }
  PlaceV v = place(e);
  p = v.p;
  t = v.ty;
  return v.temp;
}

bool Lowerer::binds(const Pat &p) const {
  return p.k == Pat::Bind || std::any_of(p.subs.begin(), p.subs.end(), [&](const Pat &s) { return binds(s); });
}

Pat Lowerer::pattern(const Pattern &p, Type *type) {
  Pat r;
  type = tc.shallow(type);
  r.ty = type;
  r.loc = p.loc;
  Type *t = tc.strip(type);
  tc.complete(t);
  auto wrong = [&](const std::string &what) {
    if (t->k != TK::Error)
      d.error(p.loc, "E1804", what + " cannot match a value of type " + tc.str(type));
    r.k = Pat::Wild;
    return r;
  };
  auto findVariant = [&](const std::string &n) {
    for (size_t i = 0; i < t->variants.size(); i++)
      if (t->variants[i].name == n)
        return (int)i;
    return -1;
  };
  // Checks an optional `Type::` prefix.
  auto prefixOk = [&] {
    if (p.path.size() < 2)
      return true;
    const std::string &q = p.path[p.path.size() - 2];
    return t->isNominal() && t->decl->name == q;
  };
  auto variant = [&](int idx) {
    r.k = Pat::Variant;
    r.variant = idx;
    auto &pay = t->variants[idx].payload;
    size_t want = pay.size();
    if (p.subs.size() != want && !(want == 1 && p.subs.empty() && tc.shallow(pay[0])->k == TK::Void)) {
      d.error(p.loc, "E1805", "variant '" + t->variants[idx].name + "' has " + std::to_string(want) + " value" +
                                  (want == 1 ? "" : "s") + ", but the pattern has " + std::to_string(p.subs.size()));
      for (auto &x : p.subs) // keep the names usable
        r.subs.push_back(pattern(*x, tc.error));
      r.subs.resize(want);
      for (size_t i = 0; i < want; i++)
        r.subs[i].ty = pay[i];
      return r;
    }
    for (size_t i = 0; i < want; i++) {
      if (p.subs.empty()) {
        Pat w;
        w.ty = pay[i];
        r.subs.push_back(w);
      } else {
        r.subs.push_back(pattern(*p.subs[i], pay[i]));
      }
    }
    return r;
  };
  switch (p.kind) {
  case Pattern::Wild:
    return r;
  case Pattern::Or:
    r.k = Pat::Or;
    for (auto &s : p.subs) {
      r.subs.push_back(pattern(*s, type));
      if (binds(r.subs.back())) {
        d.error(s->loc, "E1806", "patterns joined with '|' cannot bind names");
        r.k = Pat::Wild;
        r.subs.clear();
        return r;
      }
    }
    return r;
  case Pattern::Ref:
    if (t->k != TK::Ptr)
      return wrong("a '&' pattern");
    if (t->own == Own::Raw)
      needUnsafe(p.loc, "dereferencing a raw pointer");
    r.k = Pat::Deref;
    r.subs.push_back(pattern(*p.subs[0], t->elem));
    return r;
  case Pattern::Lit: case Pattern::Range: constantPattern: {
    auto value = [&](const Expr &e, Value &v) {
      Value x;
      Type *vt = nullptr;
      if (e.kind == Expr::Null) {
        v = Value::of(Value::Null);
        return t->k == TK::Ptr && t->nullable;
      }
      bool named = e.kind == Expr::Path;
      if (t->k != TK::Int && t->k != TK::Bool && t->k != TK::Float && !tc.isBytes(t) && !(named && (t->k == TK::Enum || t->k == TK::Ptr)))
        return false;
      if (e.kind == Expr::Path) {
        PathRes c = resolvePath(e, nullptr);
        if (c.type && c.type->k == TK::Error) {
          v = {};
          return true;
        }
        if (c.k != PathRes::Const && c.k != PathRes::Global)
          return false;
        x = c.value;
        vt = tc.strip(c.type);
      } else if (!P.eval(e, nullptr, mod, env, x, &vt)) {
        return false;
      }
      if (t->k == TK::Ptr || t->k == TK::Enum) { // null or a variant
        v = x;
        return t->k == TK::Enum ? vt == t : x.k == Value::Null && t->nullable;
      }
      if (t->k == TK::Int && vt->k == TK::Int) {
        __int128 hi = ((__int128)1 << (t->bits - t->isSigned)) - 1, lo = t->isSigned ? -hi - 1 : 0;
        if (x.i < lo || x.i > hi)
          d.error(e.loc, "E0309", "value does not fit in " + tc.str(t));
      } else if (vt->k != t->k && !(vt->k == TK::String && tc.isBytes(t))) {
        return false;
      }
      v = x;
      return true;
    };
    Value lo, hi;
    bool lit = p.lo->kind != Expr::Path && (!p.hi || p.hi->kind != Expr::Path);
    if (t->k == TK::Error || !value(*p.lo, lo) || (p.hi && !value(*p.hi, hi)))
      return wrong(lit ? "this literal" : "this constant");
    if (lo.k == Value::Undef || (p.hi && hi.k == Value::Undef))
      return r; // reported already
    if (t->k == TK::Enum && !p.hi) {
      for (size_t i = 0; i < t->variants.size(); i++)
        if (t->variants[i].value == lo.i)
          return variant(i);
      return wrong("this constant");
    }
    if (lo.k == Value::Int && t->k != TK::Enum) {
      r.k = Pat::IntRange;
      r.lo = lo.i;
      r.hi = p.hi ? hi.i : lo.i;
      if (r.lo > r.hi) {
        d.error(p.loc, "E1807", "this range is empty");
        r.k = Pat::Wild;
      }
      return r;
    }
    if (p.hi)
      return wrong("a range");
    if (lo.k == Value::Float) {
      r.k = Pat::FloatLit;
      r.f = lo.f;
    } else if (lo.k == Value::Null) {
      r.k = Pat::Null;
    } else {
      r.k = Pat::StrLit;
      r.name = lo.s;
    }
    return r;
  }
  case Pattern::Name: {
    int v = t->k == TK::Enum || t->k == TK::Union ? findVariant(p.path.back()) : -1;
    if (v >= 0 && prefixOk() && !p.byRef)
      return variant(v);
    if (p.lo && !p.byRef && t->k != TK::Error && !(p.path.size() == 1 && isVar(p.path[0]))) {
      PathRes c = resolvePath(*p.lo, nullptr, true);
      if (c.k == PathRes::Const || c.k == PathRes::Global)
        goto constantPattern;
    }
    if (p.path.size() == 1) {
      if (!p.byRef && (t->k == TK::Enum || t->k == TK::Union) && isupper((unsigned char)p.path[0][0]))
        d.warn(p.loc, "W1808", "'" + p.path[0] + "' is not a variant of " + tc.str(type) + "; this binds a new name");
      r.k = Pat::Bind;
      r.name = p.path[0];
      r.byRef = p.byRef;
      return r;
    }
    if (t->k == TK::Enum || t->k == TK::Union) {
      d.error(p.loc, "E1809", "'" + p.path[p.path.size() - 2] + "::" + p.path.back() + "' is not a variant of " + tc.str(type));
      return r;
    }
    return wrong("this pattern");
  }
  case Pattern::Variant: {
    if (t->k != TK::Union && t->k != TK::Enum)
      return wrong("a variant pattern");
    int v = findVariant(p.path.back());
    if (v < 0 || !prefixOk()) {
      d.error(p.loc, "E1809", "'" + p.path.back() + "' is not a variant of " + tc.str(type));
      return r;
    }
    return variant(v);
  }
  case Pattern::Struct: {
    if (t->k != TK::Struct || t->decl->name != p.path.back())
      return wrong("struct pattern '" + p.path.back() + "'");
    r.k = Pat::Struct;
    std::vector<bool> seen(t->fields.size());
    for (auto &f : t->fields) {
      Pat w;
      w.ty = f.type;
      r.subs.push_back(w);
    }
    for (size_t i = 0; i < p.subs.size(); i++) {
      size_t k = 0;
      while (k < t->fields.size() && t->fields[k].name != p.fieldNames[i])
        k++;
      if (k == t->fields.size() || seen[k]) {
        d.error(p.subs[i]->loc, "E0318", k == t->fields.size()
                                             ? "'" + t->decl->name + "' has no field '" + p.fieldNames[i] + "'"
                                             : "field '" + p.fieldNames[i] + "' appears twice");
        continue;
      }
      seen[k] = true;
      if (isHidden(t, k))
        privateField(t, k, p.subs[i]->loc);
      r.subs[k] = pattern(*p.subs[i], t->fields[k].type);
    }
    std::string missing;
    for (size_t i = 0; i < seen.size(); i++)
      if (!seen[i] && !isHidden(t, i))
        missing += (missing.empty() ? "'" : ", '") + t->fields[i].name + "'";
    if (!missing.empty())
      d.error(p.loc, "E1810", "pattern does not mention field " + missing).help("add 'field: _' to ignore a field");
    return r;
  }
  }
  return r;
}

// Falls through when the value matches, jumps to `fail` otherwise.
void Lowerer::testPattern(const Pat &p, const Place &at, int fail) {
  auto compare = [&](const char *op, Operand c) {
    int t = rawLocal(tc.boolT, p.loc), ok = newBlock();
    Rvalue r;
    r.k = Rvalue::Bin;
    r.op = op;
    r.a.k = Operand::Copy;
    r.a.place = at;
    r.a.ty = p.ty;
    r.b = std::move(c);
    r.ty = tc.boolT;
    Place tp;
    tp.local = t;
    assign(tp, r, p.loc);
    branch(copyOf(t), ok, fail, p.loc);
    setBlock(ok);
  };
  switch (p.k) {
  case Pat::Wild: case Pat::Bind:
    return;
  case Pat::IntRange:
    if (p.lo == p.hi)
      return compare("==", constant(Value::integer(p.lo), p.ty));
    compare(">=", constant(Value::integer(p.lo), p.ty));
    return compare("<=", constant(Value::integer(p.hi), p.ty));
  case Pat::FloatLit:
    return compare("==", constant(Value::real(p.f), p.ty));
  case Pat::StrLit:
    return compare("==", constant(Value::str(p.name), tc.string));
  case Pat::Null: {
    compare("==", constant(Value::of(Value::Null), p.ty));
    // compare() left the branch in the previous block; attach the null fact.
    for (auto &b : B.blocks)
      if (b.term.k == Term::Br && b.term.t == cur_) {
        b.term.onNull = true;
        b.term.place = at;
      }
    return;
  }
  case Pat::Struct:
    for (size_t i = 0; i < p.subs.size(); i++)
      testPattern(p.subs[i], at.with(Proj::Field, i), fail);
    return;
  case Pat::Deref:
    if (Type *pt = tc.strip(p.ty); pt->nullable && pt->own != Own::Raw) { // null has no contents to match
      int t = rawLocal(tc.boolT, p.loc), ok = newBlock();
      Rvalue r;
      r.k = Rvalue::Bin;
      r.op = "==";
      r.a.k = Operand::Copy;
      r.a.place = at;
      r.a.ty = p.ty;
      r.b = constant(Value::of(Value::Null), p.ty);
      r.ty = tc.boolT;
      Place tp;
      tp.local = t;
      assign(tp, r, p.loc);
      branch(copyOf(t), fail, ok, p.loc);
      Term &x = B.blocks[cur_].term;
      x.onNull = true;
      x.place = at;
      setBlock(ok);
    }
    return testPattern(p.subs[0], at.with(Proj::Deref), fail);
  case Pat::Variant: {
    Type *t = tc.strip(p.ty);
    int disc = rawLocal(t->k == TK::Enum ? t->base : tc.i32, p.loc), ok = newBlock();
    Rvalue r;
    r.k = Rvalue::Discr;
    r.place = at;
    r.ty = B.locals[disc].ty;
    Place dp;
    dp.local = disc;
    assign(dp, r, p.loc);
    Term &x = terminate(Term::Switch, p.loc);
    x.cond = copyOf(disc);
    x.cases = {{(int64_t)t->variants[p.variant].value, ok}};
    x.f = fail;
    x.onVariant = t->k == TK::Union;
    x.place = at;
    edge(ok);
    edge(fail);
    setBlock(ok);
    for (size_t i = 0; i < p.subs.size(); i++)
      testPattern(p.subs[i], at.with(Proj::Downcast, p.variant).with(Proj::Field, i), fail);
    return;
  }
  case Pat::Or: {
    int ok = newBlock();
    for (size_t i = 0; i < p.subs.size(); i++) {
      bool last = i + 1 == p.subs.size();
      int next = last ? fail : newBlock();
      testPattern(p.subs[i], at, next);
      jump(ok, p.loc);
      if (!last)
        setBlock(next);
    }
    setBlock(ok);
    return;
  }
  }
}

// RFC-0018 §7: bindings borrow unless the matched value is consumed.
void Lowerer::bindPattern(const Pat &p, const Place &at, bool move, bool mutableBase) {
  if (p.k == Pat::Bind) {
    Type *t = tc.shallow(p.ty);
    PlaceV v{at, t, move ? Mutability::Mut : Mutability::Shared, "", p.loc};
    Val x;
    if (p.byRef) {
      x = refTo(v, false, p.loc);
    } else if (move || tc.isCopy(t)) {
      x = use(v, p.loc);
    } else if (t->isPtrLike()) {
      Rvalue r;
      r.k = Rvalue::Ref;
      r.reborrow = true;
      r.place = at.with(Proj::Deref);
      x = fromRvalue(r, tc.withOwn(t, Own::Borrowed, false), p.loc);
    } else {
      x = refTo(v, false, p.loc);
    }
    int id = declareLocal(p.name, x.ty, true, p.loc);
    Rvalue r;
    r.a = x.op;
    r.ty = x.ty;
    Place vp;
    vp.local = id;
    assign(vp, r, p.loc);
    return;
  }
  for (size_t i = 0; i < p.subs.size(); i++) {
    Place sub = p.k == Pat::Variant  ? at.with(Proj::Downcast, p.variant).with(Proj::Field, i)
                : p.k == Pat::Deref ? at.with(Proj::Deref)
                                    : at.with(Proj::Field, i);
    bindPattern(p.subs[i], sub, move && p.k != Pat::Deref, mutableBase);
  }
}

Lowerer::Val Lowerer::matchExpr(const Expr &e, Type *want, bool asStmt) {
  push();
  Place p;
  Type *t;
  bool move = scrutinee(*e.a, p, t);
  int end = newBlock();
  int result = -1;
  Type *rt = want ? want : nullptr;
  std::vector<std::vector<Pat>> rows;
  for (auto &arm : e.arms) {
    int next = newBlock();
    Pat pat = pattern(*arm.pat, t);
    if (tc.shallow(t)->k != TK::Error && !patternUseful(tc, rows, {pat}, nullptr))
      d.warn(arm.pat->loc, "W1802", "unreachable pattern").note("earlier arms already match every such value");
    if (!arm.guard)
      rows.push_back({pat});
    testPattern(pat, p, next);
    if (arm.guard) { // evaluated with borrowed bindings, so that a failed guard moves nothing
      push();
      bindPattern(pat, p, false, false);
      int yes = newBlock(), no = newBlock();
      cond(*arm.guard, yes, no);
      auto save = scopes_.back();
      setBlock(no);
      if (reachable())
        cleanup(scopes_.size() - 1, Exit::Normal, arm.pat->loc);
      jump(next, arm.pat->loc);
      setBlock(yes);
      scopes_.back() = save;
      pop();
    }
    push();
    uint32_t outer = std::exchange(scopeEnd_, arm.body ? arm.body->loc.end : arm.expr->loc.end);
    bindPattern(pat, p, move, true);
    scopeEnd_ = outer;
    if (arm.body) {
      stmt(*arm.body);
      if (reachable() && !asStmt && !(rt && tc.shallow(rt)->k == TK::Void)) {
        if (!rt) {
          rt = tc.voidT;
        } else {
          d.error(arm.body->loc, "E1803", "this arm has no value, but others have type " + tc.str(rt));
        }
      }
    } else {
      Val v = arm.expr->kind == Expr::Match ? matchExpr(*arm.expr, rt, asStmt) : expr(*arm.expr, asStmt ? nullptr : rt);
      Type *vt = tc.shallow(v.ty);
      if (asStmt) {
        if (vt->k == TK::Union && vt->decl == P.resultDecl() && !inUnsafe())
          d.error(arm.expr->loc, "E0701", "this Result must be handled")
              .help("propagate it with '?', or use 'match' or 'if let'");
      } else if (vt->k != TK::Never && reachable()) {
        if (!rt)
          rt = vt;
        if (tc.shallow(rt)->k != TK::Void || vt->k != TK::Void) {
          if (want) {
            v = coerce(v, rt, arm.expr->loc, "match arm");
          } else {
            size_t mark = tc.mark();
            if (!(vt == tc.shallow(rt)) && !tc.unify(vt, rt) && !(vt->k == TK::Null || vt->isPtrLike())) {
              tc.rollback(mark);
              d.error(arm.expr->loc, "E1803", "match arms have incompatible types")
                  .note("expected " + tc.str(rt) + ", found " + tc.str(vt));
            } else {
              v = coerce(v, rt, arm.expr->loc, "match arm");
            }
          }
          if (tc.shallow(rt)->k != TK::Error && tc.shallow(v.ty)->k != TK::Error) {
            if (result < 0)
              result = rawLocal(rt, e.loc);
            Rvalue r;
            r.a = v.op;
            r.ty = rt;
            Place rp;
            rp.local = result;
            assign(rp, r, arm.expr->loc);
          }
        }
      }
    }
    pop();
    jump(end, arm.pat->loc);
    setBlock(next);
  }
  if (tc.shallow(t)->k != TK::Error) {
    Pat any;
    any.ty = t;
    std::vector<std::string> w;
    if (patternUseful(tc, rows, {any}, &w))
      d.error(e.a->loc, "E1801", "non-exhaustive match expression")
          .note("pattern '" + w[0] + "' not covered")
          .help("add an arm for it, or use '_' as a catch-all");
  }
  // Every value is covered, so falling past the last arm cannot happen.
  terminate(Term::Unreachable, e.loc);
  setBlock(end);
  bool live = reachable();
  if (result >= 0) { // hand the result to the enclosing scope
    pop();
    Action a;
    a.local = result;
    scopes_.back().actions.push_back(a);
    Operand o;
    o.k = Operand::Consume;
    o.place.local = result;
    o.ty = rt;
    return {o, rt};
  }
  pop();
  if (rt && tc.shallow(rt)->k == TK::Error)
    return errorVal();
  return constVal(Value::of(Value::Unit), live ? tc.voidT : tc.never);
}

} // namespace c30
