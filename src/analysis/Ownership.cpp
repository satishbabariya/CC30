// Forward dataflow over MIR that tracks, for every path rooted in a local:
//   gone     it may be uninitialized or moved out
//   owing    it may hold an @owned pointer that nobody has released
//   nonnull  it is certainly not null
//   blank    it certainly holds nothing that needs releasing: moved out, null,
//            or fresh from alloc(). Unlike `owing`, also known behind pointers.
#include "analysis/Analysis.h"
#include <algorithm>
#include <deque>

namespace c30 {
using namespace mir;
namespace {

using Path = std::vector<int>; // local, then encoded projections

int code(const Proj &p) { return ((int)p.k + 1) << 24 | p.i; }
const int kDeref = ((int)Proj::Deref + 1) << 24;

bool prefix(const Path &a, const Path &b) { return a.size() <= b.size() && std::equal(a.begin(), a.end(), b.begin()); }

struct Reason {
  enum Kind { Uninit, Moved, Freed } k = Uninit;
  Loc loc;
};

struct State {
  bool reached = false;
  std::map<Path, Reason> gone;
  std::set<Path> owing, nonnull, blank;
};

// Is p inside one of the paths in `c`?
bool covered(const std::set<Path> &c, const Path &p) {
  for (size_t n = 1; n <= p.size(); n++)
    if (c.count(Path(p.begin(), p.begin() + n)))
      return true;
  return false;
}

template <class C> void erasePrefix(C &c, const Path &p) {
  for (auto it = c.lower_bound(p); it != c.end();) {
    const Path *k;
    if constexpr (std::is_same_v<C, std::set<Path>>)
      k = &*it;
    else
      k = &it->first;
    if (!prefix(p, *k))
      break;
    it = c.erase(it);
  }
}

class Checker {
public:
  Checker(Program &p, FnInst &f) : P(p), tc(p.tc), F(f), B(f.body) {}

  void run() {
    std::vector<State> in(B.blocks.size());
    State &e = in[0];
    e.reached = true;
    for (size_t i = 0; i < B.locals.size(); i++) {
      if (i >= 1 && i <= B.params)
        leaves({(int)i}, B.locals[i].ty, [&](Path q) { e.owing.insert(std::move(q)); });
      else
        e.gone[{(int)i}] = {Reason::Uninit, B.locals[i].loc};
    }
    std::deque<int> work = {0};
    while (!work.empty()) {
      int b = work.front();
      work.pop_front();
      State s = in[b];
      flow(b, s, [&](int to, State o) {
        if (merge(in[to], o) && std::find(work.begin(), work.end(), to) == work.end())
          work.push_back(to);
      });
    }
    report_ = true;
    for (size_t b = 0; b < B.blocks.size(); b++)
      if (in[b].reached) {
        State s = in[b];
        flow(b, s, [](int, State) {});
      }
  }

private:
  static bool merge(State &a, const State &b) {
    if (!a.reached) {
      a = b;
      a.reached = true;
      return true;
    }
    bool ch = false;
    for (auto &g : b.gone) {
      auto [it, fresh] = a.gone.insert(g);
      ch |= fresh;
      if (!fresh && it->second.k < g.second.k) { // prefer the more telling reason
        it->second = g.second;
        ch = true;
      }
    }
    for (auto &o : b.owing)
      ch |= a.owing.insert(o).second;
    for (auto it = a.nonnull.begin(); it != a.nonnull.end();)
      if (!b.nonnull.count(*it)) {
        it = a.nonnull.erase(it);
        ch = true;
      } else {
        ++it;
      }
    std::set<Path> both;
    for (auto &p : a.blank)
      if (covered(b.blank, p))
        both.insert(p);
    for (auto &p : b.blank)
      if (covered(a.blank, p))
        both.insert(p);
    ch |= both != a.blank;
    a.blank = std::move(both);
    return ch;
  }

  // Path of a place, cut short at the first index: elements are not tracked
  // individually.
  static Path path(const Place &p, bool *exact = nullptr) {
    Path r = {p.local};
    for (auto &x : p.proj) {
      if (x.k == Proj::Index) {
        if (exact)
          *exact = false;
        return r;
      }
      r.push_back(code(x));
    }
    if (exact)
      *exact = true;
    return r;
  }

  // Calls f for each owned pointer stored by value in a `t` located at p.
  template <class Fn> void leaves(const Path &p, Type *t, Fn f) {
    if (!tc.needsFree(t))
      return;
    t = tc.strip(t);
    if (t->k == TK::Struct) {
      tc.complete(t);
      for (size_t i = 0; i < t->fields.size(); i++) {
        Path q = p;
        q.push_back(code({Proj::Field, (int)i}));
        leaves(q, t->fields[i].type, f);
      }
    } else if (t->k == TK::Union) {
      tc.complete(t);
      for (size_t v = 0; v < t->variants.size(); v++)
        for (size_t i = 0; i < t->variants[v].payload.size(); i++) {
          Path q = p;
          q.push_back(code({Proj::Downcast, (int)v}));
          q.push_back(code({Proj::Field, (int)i}));
          leaves(q, t->variants[v].payload[i], f);
        }
    } else {
      f(p);
    }
  }

  static Place unpath(const Path &q) {
    Place p;
    p.local = q[0];
    for (size_t k = 1; k < q.size(); k++)
      p.proj.push_back({(Proj::Kind)((q[k] >> 24) - 1), q[k] & 0xFFFFFF});
    return p;
  }

  // The first part of a `t` at q that may still own something.
  bool settled(State &s, const Path &q, Type *t, Path *where = nullptr) {
    bool ok = true;
    leaves(q, t, [&](Path p) {
      if (ok && !covered(s.blank, p)) {
        ok = false;
        if (where)
          *where = p;
      }
    });
    return ok;
  }

  // Something is about to be stored at q: only its siblings stay blank.
  void unblank(State &s, const Path &q) {
    for (size_t n = 1; n < q.size(); n++) {
      Path up(q.begin(), q.begin() + n);
      if (!s.blank.erase(up))
        continue;
      Type *t = tc.strip(placeType(tc, B, unpath(up)));
      if (t->k == TK::Struct)
        for (size_t i = 0; i < tc.complete(t)->fields.size(); i++) {
          up.push_back(code({Proj::Field, (int)i}));
          s.blank.insert(up);
          up.pop_back();
        }
      else if (t->k == TK::Ptr && q[n] == kDeref) {
        up.push_back(kDeref);
        s.blank.insert(up);
      }
    }
    erasePrefix(s.blank, q);
  }

  std::string name(const Place &p) { return "'" + placeName(tc, B, p) + "'"; }
  bool named(const Place &p) { return !B.locals[p.local].name.empty(); }

  DiagRecord *error(Loc l, const char *c, const std::string &m) {
    return report_ ? &P.diag.error(l, c, m) : nullptr;
  }

  // Every pointer dereferenced on the way must be non-null.
  void checkDerefs(State &s, const Place &p, bool skipLast, Loc l) {
    if (unsafe_)
      return;
    Path q = {p.local};
    for (size_t i = 0; i < p.proj.size(); i++) {
      if (p.proj[i].k == Proj::Index)
        q.push_back(-1 - p.proj[i].i); // never matches a fact
      else {
        if (p.proj[i].k == Proj::Deref && !(skipLast && i + 1 == p.proj.size())) {
          Type *t = tc.strip(placeType(tc, B, p, i));
          if (t->k == TK::Ptr && t->nullable && t->own != Own::Raw && !s.nonnull.count(q)) {
            Place at = p;
            at.proj.resize(i);
            if (auto *e = error(l, "E0405", name(at) + " may be null here"))
              e->help("test it first: 'if (p != null) { ... }' or 'guard p = ... else { ... }'");
            s.nonnull.insert(q); // report once
          }
        }
        q.push_back(code(p.proj[i]));
      }
    }
  }

  void checkPresent(State &s, const Place &p, Loc l, bool wholeOnly, bool isFree = false) {
    if (unsafe_ && B.locals[p.local].name.empty())
      return;
    Path q = path(p);
    for (auto &g : s.gone) {
      bool above = prefix(g.first, q), below = !above && prefix(q, g.first);
      if (!above && (!below || wholeOnly))
        continue;
      // free(p) only needs p itself: its contents may have been moved out.
      if (below && isFree && g.first[q.size()] == kDeref)
        continue;
      // Reading a pointer that only lost part of its target.
      Reason r = g.second;
      if (r.k == Reason::Uninit) {
        if (auto *e = error(l, "E0418", name(p) + (below ? " is only partly initialized" : " is used before it is initialized")))
          e->note(B.locals[p.local].loc, "declared here without a value");
      } else if (auto *e = error(l, r.k == Reason::Freed ? "E0420" : "E0419",
                                 name(p) + (below ? " is used after part of it was " : " is used after it was ") +
                                     (r.k == Reason::Freed ? "freed" : "moved")))
        e->note(r.loc, r.k == Reason::Freed ? "freed here" : "moved here");
      Path k = g.first;
      s.gone.erase(k);
      return;
    }
  }

  void read(State &s, const Operand &o, Loc l, bool isFree = false) {
    if (o.k == Operand::Const)
      return;
    checkDerefs(s, o.place, false, l);
    checkPresent(s, o.place, l, false, isFree);
    if (o.k != Operand::Move)
      return;
    // What may be moved out of?
    for (size_t i = 0; i < o.place.proj.size(); i++) {
      auto k = o.place.proj[i].k;
      Type *t = tc.strip(placeType(tc, B, o.place, i));
      bool raw = t->isPtrLike() && t->own == Own::Raw;
      if (k == Proj::Deref && raw) // unsafe code answers for itself
        return;
      if (k == Proj::Index && !(t->k == TK::Ptr && raw)) {
        if (auto *e = error(l, "E0421", "cannot move an owned value out of an array element"))
          e->help(t->k == TK::Array ? "borrow it with '&', take it with 'replace', or release all elements with 'drop'"
                                    : "borrow it with '&', or take it with 'replace(&mut place, new_value)'");
        return;
      }
      if (k == Proj::Index)
        return;
      if (k == Proj::Deref && t->own == Own::Borrowed) {
        if (unsafe_)
          return;
        if (auto *e = error(l, "E0421", "cannot move " + name(o.place) + " out of a borrow"))
          e->help("borrow it instead, or take the parent by '@owned'");
        return;
      }
    }
    Path q = path(o.place);
    erasePrefix(s.gone, q);
    s.gone[q] = {isFree ? Reason::Freed : Reason::Moved, l};
    erasePrefix(s.owing, q);
    erasePrefix(s.nonnull, q);
    erasePrefix(s.blank, q);
    s.blank.insert(q);
  }

  // Facts about the parts of a value, relative to the value itself.
  struct Facts {
    std::set<Path> owing, nonnull, blank;
  };
  static Path tail(const Path &p, size_t n) { return Path(p.begin() + n, p.end()); }

  // What is known about an operand. Must run before `read` moves it.
  Facts facts(State &s, const Operand &o) {
    Facts f;
    if (o.k == Operand::Const) {
      if (o.cv.k == Value::Null)
        f.blank.insert(Path{});
      if (o.cv.k != Value::Null)
        leaves({}, o.ty, [&](Path q) { f.owing.insert(q); });
      if (o.cv.k == Value::Agg)
        f.owing.clear(); // constants own nothing
      return f;
    }
    bool exact;
    Path q = path(o.place, &exact);
    if (!exact) {
      if (o.k == Operand::Move)
        leaves({}, o.ty, [&](Path x) { f.owing.insert(x); });
      return f;
    }
    for (auto &n : s.nonnull)
      if (prefix(q, n))
        f.nonnull.insert(tail(n, q.size()));
    for (auto &n : s.blank)
      if (prefix(q, n))
        f.blank.insert(tail(n, q.size()));
      else if (prefix(n, q))
        f.blank.insert(Path{});
    if (o.k == Operand::Move) {
      bool tracked = std::find(q.begin() + 1, q.end(), kDeref) == q.end();
      if (tracked) {
        for (auto &w : s.owing)
          if (prefix(q, w))
            f.owing.insert(tail(w, q.size()));
      } else {
        leaves({}, o.ty, [&](Path x) { f.owing.insert(x); });
      }
    }
    return f;
  }
  static void nest(Facts &into, const Facts &f, const Path &at) {
    auto add = [&](std::set<Path> &a, const std::set<Path> &b) {
      for (auto &p : b) {
        Path q = at;
        q.insert(q.end(), p.begin(), p.end());
        a.insert(q);
      }
    };
    add(into.owing, f.owing);
    add(into.nonnull, f.nonnull);
    add(into.blank, f.blank);
    // `h->next = h` in a loop would otherwise give longer paths for ever. What is
    // certain about a value may always be forgotten.
    auto deep = [](const Path &p) { return p.size() > 24; };
    std::erase_if(into.nonnull, deep);
    std::erase_if(into.blank, deep);
  }

  void write(State &s, const Place &p, const Facts &f, Loc l) {
    checkDerefs(s, p, false, l);
    bool exact;
    Path q = path(p, &exact);
    // The storage being written to must exist.
    for (auto &g : s.gone) {
      if (!prefix(g.first, q) || (exact && g.first.size() == q.size()))
        continue;
      bool through = !exact || std::find(q.begin() + g.first.size(), q.end(), kDeref) != q.end();
      if (through) {
        checkPresent(s, p, l, true);
        break;
      }
    }
    bool behind = std::find(q.begin() + 1, q.end(), kDeref) != q.end();
    if ((behind || !exact) && !unsafe_ && !settled(s, q, placeType(tc, B, p)))
      if (auto *e = error(l, "E0417", "assigning to " + name(p) + " may leak the value it owns"))
        e->help("take the old value out with 'replace(&mut place, new_value)'");
    unblank(s, q);
    if (!exact)
      return;
    auto o = s.owing.lower_bound(q);
    if (o != s.owing.end() && prefix(q, *o) && !unsafe_) {
      if (auto *e = error(l, "E0417", "assigning to " + name(p) + " would leak the value it owns"))
        e->help("free or move the old value first");
    }
    // Initializing one field of an uninitialized struct leaves its siblings.
    for (size_t n = 1; n < q.size(); n++) {
      Path up(q.begin(), q.begin() + n);
      auto g = s.gone.find(up);
      if (g == s.gone.end())
        continue;
      Reason r = g->second;
      Place at = p;
      at.proj.resize(n - 1);
      Type *t = tc.strip(placeType(tc, B, at));
      if (t->k != TK::Struct)
        break;
      s.gone.erase(g);
      for (size_t i = 0; i < tc.complete(t)->fields.size(); i++) {
        Path sib = up;
        sib.push_back(code({Proj::Field, (int)i}));
        s.gone[sib] = r;
      }
    }
    erasePrefix(s.gone, q);
    erasePrefix(s.owing, q);
    erasePrefix(s.nonnull, q);
    bool tracked = std::find(q.begin() + 1, q.end(), kDeref) == q.end();
    Facts n;
    nest(n, f, q);
    if (tracked)
      s.owing.insert(n.owing.begin(), n.owing.end());
    s.nonnull.insert(n.nonnull.begin(), n.nonnull.end());
    s.blank.insert(n.blank.begin(), n.blank.end());
  }

  void assign(State &s, const Inst &i) {
    const Rvalue &r = i.rv;
    Facts f;
    std::vector<std::pair<Path, Reason>> hollow;
    switch (r.k) {
    case Rvalue::Use: case Rvalue::Cast: {
      if (r.k == Rvalue::Cast && r.cast == CastK::Ptr) { // unsafe code changes the pointer's meaning
        leaves({}, r.ty, [&](Path q) { f.owing.insert(q); });
        read(s, r.a, i.loc);
        break;
      }
      f = facts(s, r.a);
      if (r.k == Rvalue::Cast && r.cast == CastK::ToNullable)
        f.nonnull.insert(Path{});
      if (r.k == Rvalue::Cast && r.cast == CastK::ToNonNull && !f.nonnull.count(Path{}) && !unsafe_) {
        std::string n = r.a.k == Operand::Const || !named(r.a.place) ? "this pointer" : name(r.a.place);
        if (auto *e = error(i.loc, "E0405", n + " may be null, but " + tc.str(r.ty) + " may not"))
          e->help("test it first: 'if (p != null) { ... }' or 'guard p = ... else { ... }'");
      }
      // On the way to a call through a temporary, `free(p)` for example, a
      // pointer may have lost its contents. The call decides if that is fine.
      if (r.a.k == Operand::Move && B.locals[i.dest.local].name.empty()) {
        Path q = path(r.a.place);
        for (auto &g : s.gone)
          if (g.first.size() > q.size() && prefix(q, g.first) && g.first[q.size()] == kDeref)
            hollow.push_back({tail(g.first, q.size()), g.second});
      }
      read(s, r.a, i.loc, !hollow.empty());
      if (r.a.k == Operand::Move) {
        if (auto g = s.gone.find(path(r.a.place)); g != s.gone.end())
          g->second.k = Reason::Moved;
        origin_[i.dest.local] = path(r.a.place);
      }
      break;
    }
    case Rvalue::Bin: case Rvalue::Un:
      read(s, r.a, i.loc);
      if (r.k == Rvalue::Bin)
        read(s, r.b, i.loc);
      break;
    case Rvalue::Ref: case Rvalue::RefRange: {
      checkDerefs(s, r.place, r.reborrow, i.loc);
      size_t missing = s.gone.size();
      if (r.reborrow) {
        Operand o;
        o.k = Operand::Copy;
        o.place = r.place;
        o.place.proj.pop_back();
        o.ty = r.ty;
        f = facts(s, o);
        f.owing.clear();
        checkPresent(s, o.place, i.loc, false);
      } else {
        checkPresent(s, r.place, i.loc, false);
      }
      if (r.k == Rvalue::RefRange)
        read(s, r.a, i.loc), read(s, r.b, i.loc);
      if (r.mut) { // whoever gets the borrow may store null behind it
        Path q = path(r.place);
        for (auto it = s.nonnull.begin(); it != s.nonnull.end();)
          it = prefix(q, *it) && (*it).size() >= q.size() ? s.nonnull.erase(it) : std::next(it);
        unblank(s, q);
        // ... or an owned value, which is then up to this function to release.
        if (std::find(q.begin() + 1, q.end(), kDeref) == q.end() && s.gone.size() == missing)
          leaves(q, placeType(tc, B, unpath(q)), [&](Path x) {
            for (auto &g : s.gone)
              if (prefix(g.first, x))
                return;
            s.owing.insert(std::move(x));
          });
      }
      break;
    }
    case Rvalue::Agg:
      for (size_t n = 0; n < r.ops.size(); n++) {
        Path at;
        Type *t = tc.strip(r.ty);
        if (r.variant >= 0 && t->k == TK::Union)
          at.push_back(code({Proj::Downcast, r.variant}));
        Facts g = facts(s, r.ops[n]);
        if (t->k == TK::Array || t->k == TK::Closure) { // the parts share one obligation
          if (!g.owing.empty())
            f.owing.insert(Path{});
        } else {
          at.push_back(code({Proj::Field, (int)n}));
          nest(f, g, at);
        }
        read(s, r.ops[n], i.loc);
      }
      if (tc.strip(r.ty)->k == TK::Slice || !tc.needsFree(r.ty))
        f.owing.clear();
      break;
    case Rvalue::Discr:
      checkDerefs(s, r.place, false, i.loc);
      checkPresent(s, r.place, i.loc, true);
      break;
    }
    if (tc.shallow(B.locals[i.dest.local].ty)->k == TK::Error) // after a type error the parts mean nothing
      f = {}, hollow.clear();
    write(s, i.dest, f, i.loc);
    for (auto &[t, why] : hollow) {
      Path q = path(i.dest);
      q.insert(q.end(), t.begin(), t.end());
      s.gone[q] = why;
    }
  }

  // free(p) releases p itself; what it points to must own nothing by then.
  void checkContents(State &s, const Operand &a, Loc l) {
    bool exact;
    Path q = path(a.place, &exact), bad;
    Type *t = tc.strip(a.ty);
    if (!exact || t->k != TK::Ptr || unsafe_ || covered(s.blank, q))
      return;
    q.push_back(kDeref);
    if (settled(s, q, t->elem, &bad))
      return;
    auto from = origin_.find(a.place.local);
    Path shown = from == origin_.end() ? Path{a.place.local} : from->second;
    shown.insert(shown.end(), bad.begin() + 1, bad.end());
    if (auto *e = error(l, "E0422", "this frees memory while " + name(unpath(shown)) + " may still own a value"))
      e->help("move that value out and release it first");
  }

  void dead(State &s, const Inst &i) {
    Path q = {i.dest.local};
    auto o = s.owing.lower_bound(q);
    if (o != s.owing.end() && prefix(q, *o) && !unsafe_) {
      Local &v = B.locals[i.dest.local];
      Place at = i.dest;
      for (size_t k = 1; k < o->size(); k++)
        at.proj.push_back({(Proj::Kind)(((*o)[k] >> 24) - 1), (*o)[k] & 0xFFFFFF});
      for (size_t k = 0; k < at.proj.size(); k++) // the insides of a Vec are not the user's business
        if (Type *t = tc.strip(placeType(tc, B, at, k)); at.proj[k].k == Proj::Field && t->mod && t->mod->isPrelude) {
          at.proj.resize(k);
          break;
        }
      DiagRecord *e = nullptr;
      if (v.name.empty())
        e = error(v.loc, "E0422", "this expression returns ownership of a value that is never released");
      else if (at.proj.empty() || std::any_of(at.proj.begin(), at.proj.end(), [](Proj &p) { return p.k == Proj::Downcast; }))
        e = error(v.loc, "E0422", "'" + v.name + "' owns a value that is not released on every path");
      else
        e = error(v.loc, "E0422", name(at) + " is not released on every path");
      if (e) {
        if (i.loc.begin != v.loc.begin)
          e->note(i.loc, "it goes out of scope here");
        if (Type *t = tc.strip(placeType(tc, B, at)); t->k == TK::Closure)
          e->help(t->closure() == ClosureKind::Once ? "call it or move it" : "release it with 'drop(...)', or add 'defer drop(...)' after creating it");
        else
          e->help(t->k == TK::Array ? "move it, or release its elements with 'drop(" + v.name + ")'"
                  : tc.isFat(v.ty) ? "drop it, move it, or add 'defer drop(...)' after creating it"
                  : tc.strip(v.ty)->isPtrLike() ? "free it, move it, or add 'defer free(...)' after creating it"
                                            : "consume it, or add 'defer drop(...)' after creating it");
      }
    }
    erasePrefix(s.owing, q);
    erasePrefix(s.nonnull, q);
    erasePrefix(s.blank, q);
    erasePrefix(s.gone, q);
    s.gone[q] = {Reason::Uninit, B.locals[i.dest.local].loc};
  }

  template <class Out> void flow(int b, State &s, Out out) {
    Block &bl = B.blocks[b];
    for (auto &i : bl.stmts) {
      unsafe_ = i.isUnsafe;
      switch (i.k) {
      case Inst::Assign: assign(s, i); break;
      case Inst::Dead: dead(s, i); break;
      case Inst::Zero:
        erasePrefix(s.gone, {i.dest.local});
        s.blank.insert({i.dest.local});
        break;
      case Inst::Live: checkPresent(s, i.dest, i.loc, true); break;
      case Inst::Assert: read(s, i.args[0], i.loc); break;
      case Inst::Call: {
        auto &c = i.callee;
        bool isFree = c.k == Callee::Fn && c.mod->isPrelude && !c.env.self &&
                      (c.decl->name == "free" || c.decl->name == "free_array" || c.decl->name == "dealloc");
        if (c.k == Callee::Pointer || c.k == Callee::Closure || c.k == Callee::Release)
          read(s, c.ptr, i.loc, c.k == Callee::Release);
        for (auto &a : i.args) {
          if (isFree && a.k == Operand::Move)
            checkContents(s, a, i.loc);
          read(s, a, i.loc, isFree);
          if (isFree && a.k == Operand::Move)
            if (auto from = origin_.find(a.place.local); from != origin_.end())
              if (auto g = s.gone.find(from->second); g != s.gone.end())
                g->second.k = Reason::Freed;
        }
        Facts f;
        leaves({}, B.locals[i.dest.local].ty, [&](Path q) { f.owing.insert(q); });
        if (c.k == Callee::Fn && c.mod->isPrelude && !c.env.self && c.decl->name == "alloc")
          f.blank.insert({code({Proj::Downcast, 0}), code({Proj::Field, 0}), kDeref});
        write(s, i.dest, f, i.loc);
        break;
      }
      }
    }
    Term &t = bl.term;
    unsafe_ = t.isUnsafe;
    bool exact = false;
    Path q = t.place.local >= 0 ? path(t.place, &exact) : Path{};
    switch (t.k) {
    case Term::Goto:
      out(t.t, s);
      break;
    case Term::Br: {
      State y = s;
      if (exact && t.onNull) {
        erasePrefix(s.owing, q); // null owns nothing
        erasePrefix(s.nonnull, q);
        s.blank.insert(q);
        y.nonnull.insert(q);
      }
      if (exact && t.onFlag) {
        s.gone.erase(q);
        // The flag is only cleared by moving the whole variable. If parts were
        // put back since, they still count.
        bool refilled = false;
        for (auto &g : y.gone)
          refilled |= g.first.size() > q.size() && prefix(q, g.first) && g.first[q.size()] != kDeref;
        if (!refilled || y.gone.count(q))
          erasePrefix(y.owing, q);
      }
      out(t.t, std::move(s));
      out(t.f, std::move(y));
      break;
    }
    case Term::Switch: {
      auto keepOnly = [&](State &x, int variant) {
        Type *u = tc.strip(placeType(tc, B, t.place));
        for (int v = 0; v < (int)u->variants.size(); v++)
          if (v != variant) {
            Path k = q;
            k.push_back(code({Proj::Downcast, v}));
            erasePrefix(x.owing, k);
          }
      };
      for (auto &c : t.cases) {
        State y = s;
        if (exact && t.onVariant)
          keepOnly(y, c.first);
        out(c.second, std::move(y));
        if (exact && t.onVariant) {
          Path k = q;
          k.push_back(code({Proj::Downcast, (int)c.first}));
          erasePrefix(s.owing, k);
        }
      }
      out(t.f, std::move(s));
      break;
    }
    default:
      break;
    }
  }

  Program &P;
  TypeCtx &tc;
  FnInst &F;
  Body &B;
  std::map<int, Path> origin_; // where a temporary's value was moved from
  bool report_ = false, unsafe_ = false;
};

} // namespace

void checkOwnership(Program &p, FnInst &f) { Checker(p, f).run(); }

} // namespace c30
