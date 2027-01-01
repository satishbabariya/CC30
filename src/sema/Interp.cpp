// Compile-time execution (RFC-0016): a direct interpreter for MIR.
#include "analysis/Analysis.h"
#include "sema/Program.h"
#include <cmath>
#include <cstring>
#include <functional>

namespace c30 {
using namespace mir;

static void range(Type *t, __int128 &lo, __int128 &hi) {
  hi = ((__int128)1 << (t->bits - t->isSigned)) - 1;
  lo = t->isSigned ? -hi - 1 : 0;
}
static __int128 wrap(Type *t, __int128 v) {
  unsigned __int128 m = ((unsigned __int128)1 << t->bits) - 1, u = (unsigned __int128)v & m;
  if (t->isSigned && (u >> (t->bits - 1)))
    return (__int128)(u | ~m);
  return (__int128)u;
}

// Applies the overflow rules of RFC-0005 §7.1.
static bool fit(Type *t, __int128 v, Overflow mode, Value &out, std::string &trap) {
  __int128 lo, hi;
  range(t, lo, hi);
  if (v < lo || v > hi) {
    if (mode == Overflow::Saturate) {
      v = v < lo ? lo : hi;
    } else if (mode == Overflow::Wrap || !t->isSigned) {
      v = wrap(t, v);
    } else {
      trap = "integer overflow";
      return false;
    }
  }
  out = Value::integer(v);
  return true;
}

bool foldBinary(TypeCtx &, const std::string &op, const Value &a, const Value &b, Type *t, Overflow mode, Value &out,
                std::string &trap) {
  auto cmp = [&](auto x, auto y) {
    bool r = op == "==" ? x == y : op == "!=" ? x != y : op == "<" ? x < y : op == "<=" ? x <= y : op == ">" ? x > y : x >= y;
    out = Value::integer(r);
    return true;
  };
  bool isCmp = op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=";
  if (a.k == Value::Str && b.k == Value::Str)
    return isCmp && cmp(a.s, b.s);
  if (a.k == Value::Float && b.k == Value::Float) {
    if (isCmp)
      return cmp(a.f, b.f);
    double r = op == "+" ? a.f + b.f : op == "-" ? a.f - b.f : op == "*" ? a.f * b.f : a.f / b.f;
    out = Value::real(t->bits == 32 ? (double)(float)r : r);
    return true;
  }
  if (a.k == Value::Null || b.k == Value::Null || a.k == Value::Ref || b.k == Value::Ref) {
    if (op != "==" && op != "!=")
      return false;
    bool same = a.k == b.k && a.ref == b.ref;
    out = Value::integer(same == (op == "=="));
    return true;
  }
  if (a.k != Value::Int || b.k != Value::Int)
    return false;
  if (isCmp)
    return cmp(a.i, b.i);
  if (op == "&" || op == "|" || op == "^") {
    out = Value::integer(op == "&" ? a.i & b.i : op == "|" ? a.i | b.i : a.i ^ b.i);
    return true;
  }
  if (t->k != TK::Int)
    return false;
  if (op == "<<" || op == ">>") {
    if (b.i < 0 || b.i >= t->bits) {
      trap = "shift amount " + b.key() + " is out of range";
      return false;
    }
    // Bits shifted out are lost; that is what a shift is for.
    out = Value::integer(op == "<<" ? wrap(t, (__int128)((unsigned __int128)a.i << (int)b.i)) : a.i >> (int)b.i);
    return true;
  }
  if (op == "/" || op == "%") {
    if (b.i == 0) {
      trap = "division by zero";
      return false;
    }
    if (op == "%" && b.i == -1 && mode == Overflow::Trap) { // traps like the matching division
      __int128 lo, hi;
      range(t, lo, hi);
      if (a.i == lo) {
        trap = "integer overflow";
        return false;
      }
    }
    return fit(t, op == "/" ? a.i / b.i : a.i % b.i, mode, out, trap);
  }
  if (op == "*" && !t->isSigned) { // may not fit in a signed __int128
    unsigned __int128 p = (unsigned __int128)a.i * (unsigned __int128)b.i;
    __int128 lo, hi;
    range(t, lo, hi);
    out = Value::integer(p <= (unsigned __int128)hi ? (__int128)p : mode == Overflow::Saturate ? hi : wrap(t, (__int128)p));
    return true;
  }
  return fit(t, op == "+" ? a.i + b.i : op == "-" ? a.i - b.i : a.i * b.i, mode, out, trap);
}

bool foldUnary(TypeCtx &, const std::string &op, const Value &a, Type *t, Overflow mode, Value &out, std::string &trap) {
  if (a.k == Value::Float) {
    out = Value::real(-a.f);
    return true;
  }
  if (a.k != Value::Int)
    return false;
  if (op == "~") {
    out = Value::integer(wrap(t, ~a.i));
    return true;
  }
  return fit(t, -a.i, mode, out, trap);
}

bool foldCast(TypeCtx &tc, const Value &a, Type *from, Type *to, CastK k, Value &out, std::string &trap) {
  from = tc.strip(from);
  to = tc.strip(to);
  if (k == CastK::Bits) {
    auto bits = [&]() -> uint64_t {
      if (from->k == TK::Int)
        return (uint64_t)a.i;
      if (from->bits == 32) {
        float f = (float)a.f;
        uint32_t u;
        memcpy(&u, &f, 4);
        return u;
      }
      uint64_t u;
      memcpy(&u, &a.f, 8);
      return u;
    }();
    if (to->k == TK::Int) {
      out = Value::integer(wrap(to, bits));
    } else if (to->bits == 32) {
      uint32_t u = bits;
      float f;
      memcpy(&f, &u, 4);
      out = Value::real(f);
    } else {
      double f;
      memcpy(&f, &bits, 8);
      out = Value::real(f);
    }
    return true;
  }
  if (k == CastK::ToEnum) {
    for (auto &v : tc.complete(to)->variants)
      if (v.value == a.i) {
        out = a;
        return true;
      }
    trap = a.key() + " is not a value of enum " + tc.str(to);
    return false;
  }
  if (k != CastK::Numeric) {
    out = a;
    return true;
  }
  if (to->k == TK::Float) {
    double v = a.k == Value::Float ? a.f : (double)a.i;
    if (a.k != Value::Float && to->bits == 32)
      v = (float)a.i; // rounding twice could give another result
    out = Value::real(to->bits == 32 ? (double)(float)v : v);
    return true;
  }
  if (a.k == Value::Float) { // saturates, like the generated code
    __int128 lo, hi;
    range(to, lo, hi);
    out = Value::integer(std::isnan(a.f) ? 0 : a.f <= (double)lo ? lo : a.f >= (double)hi ? hi : (__int128)a.f);
    return true;
  }
  out = Value::integer(to->k == TK::Int ? wrap(to, a.i) : a.i);
  return true;
}

namespace {

class Interp {
public:
  explicit Interp(Program &p) : P(p), tc(p.tc) {}

  bool run(FnInst &f, std::vector<Value> args, Value &out, Loc at) {
    if (depth_ >= P.opts.recursionLimit)
      return fail(at, "E1602", "comptime recursion limit (" + std::to_string(P.opts.recursionLimit) + ") exceeded",
                  "the limit can be raised with --comptime-recursion-limit=N");
    depth_++;
    Frame fr{f.body, std::vector<Value>(f.body.locals.size())};
    for (size_t i = 0; i < args.size(); i++)
      fr.locals[i + 1] = std::move(args[i]);
    bool ok = exec(fr);
    out = std::move(fr.locals[0]);
    if (tc.strip(f.body.locals[0].ty)->k == TK::Void)
      out = Value::of(Value::Unit);
    depth_--;
    return ok;
  }

private:
  struct Frame {
    Body &b;
    std::vector<Value> locals;
  };

  bool fail(Loc l, const std::string &code, const std::string &m, const std::string &note = "") {
    auto &r = P.diag.error(l, code, m);
    if (!note.empty())
      r.note(note);
    return false;
  }

  // Gives storage a shape so that its parts can be assigned one by one.
  void shape(Value &v, Type *t) {
    t = tc.strip(t);
    if (v.k != Value::Undef)
      return;
    if (t->k == TK::Array) {
      v.k = Value::Agg;
      v.elems.resize(t->count);
    } else if (t->k == TK::Struct) {
      v.k = Value::Agg;
      v.elems.resize(tc.complete(t)->fields.size());
    }
  }
  Value zero(Type *t) {
    t = tc.strip(t);
    Value v;
    shape(v, t);
    if (t->k == TK::Array) {
      Value e = zero(t->elem);
      for (auto &x : v.elems)
        x = e;
    } else if (t->k == TK::Struct) {
      for (size_t i = 0; i < v.elems.size(); i++)
        v.elems[i] = zero(t->fields[i].type);
    } else if (t->k == TK::Float) {
      v = Value::real(0);
    } else if (t->k == TK::String) {
      v = Value::str("");
    } else if (t->k == TK::Ptr) {
      v = Value::of(Value::Null);
    } else if (t->k == TK::Slice) {
      v = slice(nullptr, 0, 0);
    } else if (t->k == TK::Union) {
      v = Value::of(Value::Agg);
      v.variant = 0;
      for (auto *p : tc.complete(t)->variants[0].payload)
        v.elems.push_back(zero(p));
    } else {
      v = Value::integer(0);
    }
    return v;
  }

  // Slices are represented as Agg{Ref array, start, length}.
  static Value slice(Value *arr, __int128 start, __int128 len) {
    Value v = Value::of(Value::Agg);
    Value r = Value::of(Value::Ref);
    r.ref = arr;
    v.elems = {r, Value::integer(start), Value::integer(len)};
    return v;
  }

  Value *place(Frame &f, const Place &p, Loc l) {
    Value *v = &f.locals[p.local];
    __int128 offset = 0;
    for (size_t i = 0; i < p.proj.size(); i++) {
      Type *t = tc.strip(placeType(tc, f.b, p, i));
      const Proj &x = p.proj[i];
      switch (x.k) {
      case Proj::Downcast:
        continue;
      case Proj::Field:
        if (t->k == TK::Slice || t->k == TK::String) {
          if (!x.i) {
            fail(l, "E1609", "raw pointers are not available in compile-time code");
            return nullptr;
          }
          if (v->k == Value::Undef || (t->k == TK::Slice && v->elems.size() != 3))
            return undefined(l);
          scratch_.push_back(std::make_unique<Value>(t->k == TK::String ? Value::integer(v->s.size()) : v->elems.at(2)));
          v = scratch_.back().get();
          continue;
        }
        shape(*v, t);
        if ((size_t)x.i >= v->elems.size())
          return undefined(l);
        v = &v->elems[x.i];
        break;
      case Proj::Deref:
        if (t->k == TK::Slice) {
          if (v->elems.size() != 3)
            return undefined(l);
          offset = v->elems[1].i;
          v = v->elems[0].ref;
          continue;
        }
        if (v->k == Value::Global) {
          v = global(v->global);
          if (!v)
            return nullptr;
          continue;
        }
        if (v->k != Value::Ref)
          return undefined(l);
        v = v->ref;
        break;
      case Proj::Index: {
        __int128 n = f.locals[x.i].i + offset;
        offset = 0;
        if (t->k == TK::String) {
          scratch_.push_back(std::make_unique<Value>(Value::integer((unsigned char)v->s[(size_t)n])));
          v = scratch_.back().get();
          continue;
        }
        shape(*v, t);
        if (n < 0 || n >= (__int128)v->elems.size())
          return undefined(l);
        v = &v->elems[(size_t)n];
        break;
      }
      }
    }
    return v;
  }
  Value *undefined(Loc l) {
    fail(l, "E1612", "compile-time code used a value that is not available");
    return nullptr;
  }
  Value *global(Decl *d) {
    auto &slot = globals_[d];
    if (!slot)
      slot = std::make_unique<Value>(P.constant(d, P.ownerOf(d)).first);
    return slot.get();
  }

  bool operand(Frame &f, const Operand &o, Value &out, Loc l) {
    if (o.k == Operand::Const) {
      out = o.cv;
      return true;
    }
    Value *v = place(f, o.place, l);
    if (!v)
      return false;
    if (v->k == Value::Undef && tc.strip(o.ty)->k != TK::Void)
      return undefined(l) != nullptr;
    out = *v;
    return true;
  }

  bool rvalue(Frame &f, const Rvalue &r, Value &out, Loc l) {
    std::string trap;
    switch (r.k) {
    case Rvalue::Use:
      return operand(f, r.a, out, l);
    case Rvalue::Bin: {
      Value a, b;
      if (!operand(f, r.a, a, l) || !operand(f, r.b, b, l))
        return false;
      if (Type *t = tc.strip(r.a.ty); t->k == TK::Slice || (t->k == TK::String && b.k == Value::Agg)) {
        auto text = [](const Value &v) {
          if (v.k == Value::Str)
            return v.s;
          std::string s;
          for (__int128 i = 0; i < v.elems.at(2).i; i++)
            s += (char)v.elems.at(0).ref->elems.at((size_t)(v.elems.at(1).i + i)).i;
          return s;
        };
        out = Value::integer((text(a) == text(b)) == (r.op == "=="));
        return true;
      }
      if (foldBinary(tc, r.op, a, b, tc.strip(r.a.ty), r.overflow, out, trap))
        return true;
      return fail(l, "E1613", trap.empty() ? "this operation is not available at compile time" : trap);
    }
    case Rvalue::Un: {
      Value a;
      if (!operand(f, r.a, a, l))
        return false;
      return foldUnary(tc, r.op, a, tc.strip(r.ty), r.overflow, out, trap) || fail(l, "E1613", trap);
    }
    case Rvalue::Cast: {
      Value a;
      if (!operand(f, r.a, a, l))
        return false;
      if (r.cast == CastK::ArrayToSlice) {
        Value *arr = a.k == Value::Global ? global(a.global) : a.ref;
        if (!arr)
          return false;
        shape(*arr, tc.strip(r.a.ty)->elem);
        out = slice(arr, 0, arr->elems.size());
        return true;
      }
      if (r.cast == CastK::Ptr)
        return fail(l, "E1609", "pointer casts are not available in compile-time code");
      if (r.cast == CastK::Dynamic) {
        out = std::move(a);
        out.type = tc.shallow(tc.strip(r.a.ty)->elem);
        return true;
      }
      if (r.cast == CastK::Closure) {
        out = std::move(a);
        return true;
      }
      return foldCast(tc, a, r.a.ty, r.ty, r.cast, out, trap) || fail(l, "E1613", trap);
    }
    case Rvalue::Ref: {
      if (r.lend) {
        Value *v = place(f, r.place, l);
        if (v)
          out = *v;
        return v;
      }
      if (r.place.proj.size() && r.place.proj.back().k == Proj::Deref) { // &*p is p
        Place q = r.place;
        q.proj.pop_back();
        Value *v = place(f, q, l);
        if (v)
          out = *v;
        return v;
      }
      Value *v = place(f, r.place, l);
      if (!v)
        return false;
      shape(*v, placeType(tc, f.b, r.place));
      out = Value::of(Value::Ref);
      out.ref = v;
      return true;
    }
    case Rvalue::RefRange: {
      Value a, b;
      if (!operand(f, r.a, a, l) || !operand(f, r.b, b, l))
        return false;
      Type *t = tc.strip(placeType(tc, f.b, r.place));
      if (t->k == TK::Unsized) {
        Place q = r.place;
        q.proj.pop_back();
        Value *v = place(f, q, l);
        if (!v)
          return false;
        if (v->elems.size() != 3)
          return undefined(l) != nullptr;
        out = slice(v->elems[0].ref, v->elems[1].i + a.i, b.i - a.i);
        return true;
      }
      Value *v = place(f, r.place, l);
      if (!v)
        return false;
      out = t->k == TK::String ? Value::str(v->s.substr((size_t)a.i, (size_t)(b.i - a.i))) : slice(v, a.i, b.i - a.i);
      return true;
    }
    case Rvalue::Agg: {
      out = Value::of(Value::Agg);
      out.variant = r.variant;
      Type *t = tc.strip(r.ty);
      for (auto &o : r.ops) {
        out.elems.emplace_back();
        if (!operand(f, o, out.elems.back(), l))
          return false;
      }
      if (t->k == TK::Closure) {
        Value env = std::move(out);
        out = Value::of(Value::Agg);
        out.fn = r.fn;
        out.elems.push_back(std::move(env));
      }
      if (t->k == TK::Array)
        while (out.elems.size() < t->count)
          out.elems.push_back(out.elems[0]);
      return true;
    }
    case Rvalue::Discr: {
      Value *v = place(f, r.place, l);
      if (!v)
        return false;
      if (v->k == Value::Undef)
        return undefined(l) != nullptr;
      out = Value::integer(v->k == Value::Int ? v->i : v->variant);
      return true;
    }
    }
    return false;
  }

  bool step(Loc l) {
    if (++steps_ <= P.opts.iterationLimit)
      return true;
    return fail(l, "E1603", "comptime iteration limit (" + std::to_string(P.opts.iterationLimit) + ") exceeded",
                "the limit can be raised with --comptime-iteration-limit=N");
  }

  bool call(Frame &f, const Inst &s) {
    std::vector<Value> args;
    for (auto &a : s.args) {
      args.emplace_back();
      if (!operand(f, a, args.back(), s.loc))
        return false;
    }
    FnInst *fn = s.callee.inst;
    switch (s.callee.k) {
    case Callee::StaticAssert:
      if (!args[0].i)
        return fail(s.loc, "E1611", "static assertion failed: " + args[1].s);
      return true;
    case Callee::Panic:
      return fail(s.loc, "E1613", "panic during compile-time execution",
                  s.args.empty() ? s.msg.substr(0, s.msg.find('\n')) : args[0].k == Value::Str ? args[0].s : s.msg);
    case Callee::Atomic:
      return fail(s.loc, "E1601", "atomic operations only work at run time");
    case Callee::Printf:
      return fail(s.loc, "E1601", "comptime functions cannot perform I/O");
    case Callee::Pointer: {
      Value p;
      if (!operand(f, s.callee.ptr, p, s.loc))
        return false;
      fn = p.fn;
      break;
    }
    case Callee::Closure: case Callee::Release: {
      Value c;
      if (!operand(f, s.callee.ptr, c, s.loc))
        return false;
      Value *v = c.k == Value::Ref ? c.ref : &c;
      if (v->k != Value::Agg || !v->fn)
        return undefined(s.loc) != nullptr;
      fn = s.callee.k == Callee::Closure ? v->fn : v->fn->release;
      if (!fn)
        return true;
      if (tc.strip(fn->params.back())->k == TK::Ptr) {
        args.push_back(Value::of(Value::Ref));
        args.back().ref = &v->elems[0];
      } else {
        args.push_back(v->elems[0]);
      }
      break;
    }
    case Callee::Fn:
      break;
    }
    if (!fn->decl->isComptime && !fn->captures && !isConstructor(fn->mod, *fn->decl))
      return fail(s.loc, "E1601", "cannot call non-comptime function '" + fn->decl->name + "' in comptime context");
    if (fn->lowering && !fn->lowered)
      return fail(s.loc, "E1605", "'" + fn->name + "' needs its own result to compile");
    if (!P.lower(fn) || !P.analyze(*fn) || !step(s.loc))
      return false;
    Value out;
    if (!run(*fn, std::move(args), out, s.loc))
      return false;
    Value *d = place(f, s.dest, s.loc);
    if (d)
      *d = std::move(out);
    return d;
  }

  bool exec(Frame &f) {
    int bb = 0;
    for (;;) {
      Block &b = f.b.blocks[bb];
      for (auto &s : b.stmts) {
        switch (s.k) {
        case Inst::Dead: case Inst::Live:
          break;
        case Inst::Zero:
          f.locals[s.dest.local] = zero(f.b.locals[s.dest.local].ty);
          break;
        case Inst::Assert: {
          Value c;
          if (!operand(f, s.args[0], c, s.loc))
            return false;
          if (!c.i)
            return fail(s.loc, "E1613", s.msg);
          break;
        }
        case Inst::Assign: {
          Value v;
          if (!rvalue(f, s.rv, v, s.loc))
            return false;
          Value *d = place(f, s.dest, s.loc);
          if (!d)
            return false;
          *d = std::move(v);
          break;
        }
        case Inst::Call:
          if (!call(f, s))
            return false;
          break;
        }
      }
      Term &t = b.term;
      int next = -1;
      switch (t.k) {
      case Term::Return:
        return true;
      case Term::Goto:
        next = t.t;
        break;
      case Term::Br: {
        Value c;
        if (!operand(f, t.cond, c, t.loc))
          return false;
        next = c.i ? t.t : t.f;
        break;
      }
      case Term::Switch: {
        Value c;
        if (!operand(f, t.cond, c, t.loc))
          return false;
        next = t.f;
        for (auto &x : t.cases)
          if (x.first == (int64_t)c.i)
            next = x.second;
        break;
      }
      default:
        return fail(t.loc, "E1613", "compile-time code reached an unreachable point");
      }
      if (next <= bb && !step(t.loc)) // only loops go backwards
        return false;
      bb = next;
    }
  }

  Program &P;
  TypeCtx &tc;
  unsigned depth_ = 0;
  uint64_t steps_ = 0;
  std::vector<std::unique_ptr<Value>> scratch_; // values computed while naming a place
  std::map<Decl *, std::unique_ptr<Value>> globals_;
};

} // namespace

bool interpret(Program &p, FnInst &f, Value &out) { return Interp(p).run(f, {}, out, f.body.end); }

} // namespace c30
