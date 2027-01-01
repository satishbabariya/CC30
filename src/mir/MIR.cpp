#include "mir/MIR.h"
#include <cstring>

namespace c30 {
const char *const mir::kOrderings[5] = {"Relaxed", "Acquire", "Release", "AcquireRelease", "SequentiallyConsistent"};

using namespace mir;

std::string Value::key() const {
  switch (k) {
  case Undef: return "undef";
  case Int: {
    bool neg = i < 0;
    unsigned __int128 u = neg ? -(unsigned __int128)i : (unsigned __int128)i;
    std::string s;
    do
      s.insert(s.begin(), '0' + (int)(u % 10));
    while (u /= 10);
    return (neg ? "-" : "") + s;
  }
  case Float: {
    uint64_t bits;
    memcpy(&bits, &f, 8);
    return "f" + std::to_string(bits);
  }
  case Str: return std::to_string(s.size()) + "\"" + s;
  case Null: return "null";
  case Unit: return "()";
  case Fn: return fn->linkName;
  case TypeV: return "type@" + std::to_string((uintptr_t)type);
  case Ref: return "&_";
  case Global: return global->name;
  case Agg: {
    std::string r = variant >= 0 ? "#" + std::to_string(variant) + "{" : "{";
    for (auto &e : elems)
      r += e.key() + ",";
    return r + "}";
  }
  }
  return "";
}

Type *placeType(TypeCtx &tc, const Body &b, const Place &p, size_t len) {
  Type *t = tc.strip(b.locals[p.local].ty);
  Type *declared = b.locals[p.local].ty;
  for (size_t i = 0; i < p.proj.size() && i < len; i++) {
    auto &x = p.proj[i];
    switch (x.k) {
    case Proj::Field:
      if (i && p.proj[i - 1].k == Proj::Downcast)
        declared = t->variants[p.proj[i - 1].i].payload[x.i];
      else if (t->k == TK::Slice || t->k == TK::String)
        declared = x.i ? tc.usize : tc.ptr(t->k == TK::String ? tc.u8 : t->elem, Own::Raw, false, true);
      else
        declared = tc.complete(t)->fields[x.i].type;
      break;
    case Proj::Deref: declared = t->k == TK::Slice ? tc.unsized(t->elem) : t->elem; break;
    case Proj::Index: declared = t->k == TK::String ? tc.u8 : t->elem; break;
    case Proj::Downcast: tc.complete(t); break;
    }
    t = tc.strip(declared);
  }
  return tc.shallow(declared);
}

std::string placeName(TypeCtx &tc, const Body &b, const Place &p) {
  std::string s = b.locals[p.local].name;
  if (s.empty())
    s = "value";
  size_t from = 0;
  if (p.local == b.captures) { // show a captured variable by its own name
    size_t f = 0;
    while (f < p.proj.size() && p.proj[f].k != Proj::Field)
      f++;
    if (f < p.proj.size() && p.proj[f].i < (int)b.capturedByRef.size()) {
      s = placeType(tc, b, p, f)->fields[p.proj[f].i].name;
      from = f + 1 + b.capturedByRef[p.proj[f].i];
    }
  }
  for (size_t i = from; i < p.proj.size(); i++) {
    auto &x = p.proj[i];
    bool more = i + 1 < p.proj.size();
    if (x.k == Proj::Field) {
      Type *t = tc.strip(placeType(tc, b, p, i));
      if (i && p.proj[i - 1].k == Proj::Downcast)
        continue;
      std::string f = t->isNominal() ? tc.complete(t)->fields[x.i].name : x.i ? "length" : "data";
      s += (i && p.proj[i - 1].k == Proj::Deref ? "->" : ".") + f;
    } else if (x.k == Proj::Index) {
      s += "[_]";
    } else if (x.k == Proj::Deref && !(more && p.proj[i + 1].k != Proj::Deref)) {
      if (tc.strip(placeType(tc, b, p, i))->k != TK::Slice)
        s = "*" + s;
    }
  }
  return s;
}

namespace {
struct Dumper {
  TypeCtx &tc;
  const Body &b;
  std::string place(const Place &p) {
    std::string s = "_" + std::to_string(p.local);
    for (auto &x : p.proj)
      switch (x.k) {
      case Proj::Field: s += "." + std::to_string(x.i); break;
      case Proj::Deref: s += ".*"; break;
      case Proj::Index: s += "[_" + std::to_string(x.i) + "]"; break;
      case Proj::Downcast: s += " as #" + std::to_string(x.i); break;
      }
    return s;
  }
  std::string op(const Operand &o) {
    switch (o.k) {
    case Operand::Const: return "const " + o.cv.key() + ": " + tc.str(o.ty);
    case Operand::Move: return "move " + place(o.place);
    case Operand::Copy: return "copy " + place(o.place);
    default: return "use " + place(o.place);
    }
  }
  std::string rv(const Rvalue &r) {
    switch (r.k) {
    case Rvalue::Use: return op(r.a);
    case Rvalue::Bin: return op(r.a) + " " + r.op + " " + op(r.b);
    case Rvalue::Un: return r.op + op(r.a);
    case Rvalue::Cast: return op(r.a) + " as " + tc.str(r.ty);
    case Rvalue::Ref: return std::string(r.mut ? "&mut " : "&") + place(r.place);
    case Rvalue::RefRange: return std::string(r.mut ? "&mut " : "&") + place(r.place) + "[" + op(r.a) + " .. " + op(r.b) + "]";
    case Rvalue::Discr: return "variant of " + place(r.place);
    case Rvalue::Agg: {
      std::string s = tc.str(r.ty) + (r.variant >= 0 ? "#" + std::to_string(r.variant) : "") + " {";
      for (auto &o : r.ops)
        s += " " + op(o) + ",";
      return s + " }";
    }
    }
    return "";
  }
};
} // namespace

std::string dump(TypeCtx &tc, const FnInst &f) {
  Dumper d{tc, f.body};
  std::string s = "fn " + f.name + " {\n";
  for (size_t i = 0; i < f.body.locals.size(); i++) {
    auto &l = f.body.locals[i];
    s += "  _" + std::to_string(i) + ": " + tc.str(l.ty) + (l.name.empty() ? "" : "  // " + l.name) + "\n";
  }
  for (size_t i = 0; i < f.body.blocks.size(); i++) {
    auto &b = f.body.blocks[i];
    s += "bb" + std::to_string(i) + ":\n";
    for (auto &x : b.stmts) {
      s += "  ";
      switch (x.k) {
      case Inst::Assign: s += d.place(x.dest) + " = " + d.rv(x.rv); break;
      case Inst::Dead: s += "dead " + d.place(x.dest); break;
      case Inst::Live: s += "live " + d.place(x.dest); break;
      case Inst::Zero: s += "zero " + d.place(x.dest); break;
      case Inst::Assert: s += "assert " + d.op(x.args[0]) + ", \"" + x.msg + "\""; break;
      case Inst::Call: {
        s += d.place(x.dest) + " = ";
        s += x.callee.k == Callee::Fn ? (x.callee.inst ? x.callee.inst->name : x.callee.decl->name)
             : x.callee.k == Callee::Pointer ? "(" + d.op(x.callee.ptr) + ")"
             : x.callee.k == Callee::Closure ? "closure (" + d.op(x.callee.ptr) + ")"
             : x.callee.k == Callee::Release ? "release (" + d.op(x.callee.ptr) + ")"
             : x.callee.k == Callee::Printf ? "printf" : x.callee.k == Callee::Panic ? "panic"
             : x.callee.k == Callee::Atomic ? "atomic " + x.msg + " " + kOrderings[x.callee.order] : "static_assert";
        s += "(";
        for (auto &a : x.args)
          s += d.op(a) + ", ";
        s += ")";
      }
      }
      s += "\n";
    }
    auto bb = [](int n) { return "bb" + std::to_string(n); };
    switch (b.term.k) {
    case Term::Goto: s += "  goto " + bb(b.term.t); break;
    case Term::Br: s += "  if " + d.op(b.term.cond) + " then " + bb(b.term.t) + " else " + bb(b.term.f); break;
    case Term::Switch:
      s += "  switch " + d.op(b.term.cond);
      for (auto &c : b.term.cases)
        s += " " + std::to_string(c.first) + ":" + bb(c.second);
      s += " else " + bb(b.term.f);
      break;
    case Term::Return: s += "  return"; break;
    case Term::Unreachable: s += "  unreachable"; break;
    case Term::None: s += "  <open>"; break;
    }
    s += "\n";
  }
  return s + "}\n";
}

} // namespace c30
