// Borrow checking with non-lexical lifetimes (RFC-0020 §5). Each `&x` creates
// a loan. A forward pass finds which loans each variable may carry; a loan is
// active while some variable that carries it is still going to be used.
#include "analysis/Analysis.h"
#include <algorithm>
#include <deque>

namespace c30 {
using namespace mir;
namespace {

using Loans = std::set<int>;

struct Loan {
  Place place;
  bool mut = false;
  bool param = false; // stands for whatever a borrowed parameter points to
  bool capture = false; // made by a closure that borrows a variable
  bool lend = false;    // a copy of a closure, which the original need not outlive
  Loc loc;
};

enum class Access { Read, Write, Move, Borrow, BorrowMut, Dead };

class Checker {
public:
  Checker(Program &p, FnInst &f) : P(p), tc(p.tc), F(f), B(f.body), n_(f.body.locals.size()) {}

  void run() {
    carries_.resize(n_);
    bool any = false;
    for (size_t i = 0; i < n_; i++)
      any |= carries_[i] = tc.hasBorrow(B.locals[i].ty);
    if (!any)
      return;
    repeats_ = B.captures >= 0 && tc.strip(B.locals[B.captures].ty)->isPtrLike() && remembers();
    liveness();
    defs_.resize(n_);
    for (size_t b = 0; b < B.blocks.size(); b++)
      for (size_t i = 0; i < B.blocks[b].stmts.size(); i++)
        if (Inst &x = B.blocks[b].stmts[i]; (x.k == Inst::Assign || x.k == Inst::Call) && x.dest.local >= 0 && x.dest.proj.empty())
          defs_[x.dest.local].push_back({b, i});
    for (size_t b = 0; b < B.blocks.size(); b++) // whoever borrows a variable may assign to it
      for (size_t i = 0; i < B.blocks[b].stmts.size(); i++)
        if (Inst &x = B.blocks[b].stmts[i]; x.k == Inst::Assign && x.rv.k == Rvalue::Ref && x.rv.mut && x.rv.place.proj.empty())
          defs_[x.rv.place.local].push_back({b, i});
    std::vector<std::map<int, Loans>> in(B.blocks.size());
    std::vector<bool> seen(B.blocks.size());
    for (unsigned i = 1; i <= B.params; i++)
      if (carries_[i]) {
        Loan l;
        l.param = true;
        l.loc = B.locals[i].loc;
        l.place.local = i;
        loans_.push_back(l);
        in[0][i] = {(int)loans_.size() - 1};
      }
    seen[0] = true;
    std::deque<int> work = {0};
    while (!work.empty()) {
      int b = work.front();
      work.pop_front();
      auto s = in[b];
      block(b, s);
      if (again(b)) { // only what the closure captured stays
        std::erase_if(s, [&](auto &v) { return v.first != B.captures; });
        for (auto &v : s)
          std::erase_if(v.second, [&](int l) { return loans_[l].place.local != B.captures; });
      }
      for (int to : successors(b)) {
        bool ch = !seen[to];
        seen[to] = true;
        for (auto &v : s)
          for (int l : v.second)
            ch |= in[to][v.first].insert(l).second;
        if (ch && std::find(work.begin(), work.end(), to) == work.end())
          work.push_back(to);
      }
    }
    report_ = true;
    for (size_t b = 0; b < B.blocks.size(); b++)
      if (seen[b]) {
        auto s = in[b];
        block(b, s);
      }
  }

private:
  // A closure can be called again, and finds what it stored in the variables
  // that it captured. So its end leads back to its start.
  bool again(int b) { return repeats_ && B.blocks[b].term.k == Term::Return; }
  std::vector<int> successors(int b) {
    Term &t = B.blocks[b].term;
    std::vector<int> r;
    if (again(b))
      r.push_back(0);
    if (t.k == Term::Goto || t.k == Term::Br)
      r.push_back(t.t);
    if (t.k == Term::Br || t.k == Term::Switch)
      r.push_back(t.f);
    for (auto &c : t.cases)
      r.push_back(c.second);
    return r;
  }

  // --- liveness of variables that can carry loans ---

  template <class F> void uses(const Inst &i, F f) {
    auto op = [&](const Operand &o) {
      if (o.k != Operand::Const)
        f(o.place.local);
    };
    op(i.rv.a);
    op(i.rv.b);
    for (auto &o : i.rv.ops)
      op(o);
    for (auto &o : i.args)
      op(o);
    op(i.callee.ptr);
    if (i.k == Inst::Assign && (i.rv.k == Rvalue::Ref || i.rv.k == Rvalue::RefRange || i.rv.k == Rvalue::Discr))
      f(i.rv.place.local);
    if ((i.k == Inst::Assign || i.k == Inst::Call) && !i.dest.proj.empty())
      f(i.dest.local);
  }
  using Bits = std::vector<bool>;
  void before(const Inst &i, Bits &live) {
    if (((i.k == Inst::Assign || i.k == Inst::Call) && i.dest.proj.empty()) || (i.k == Inst::Dead && !(repeats_ && i.dest.local == B.captures)))
      live[i.dest.local] = false;
    uses(i, [&](int v) {
      if (carries_[v])
        live[v] = true;
    });
  }
  void termUses(const Term &t, Bits &live) {
    if (t.k == Term::Return && carries_[0])
      live[0] = true;
    if (t.cond.k != Operand::Const && t.cond.place.local >= 0 && carries_[t.cond.place.local])
      live[t.cond.place.local] = true;
  }
  void liveness() {
    liveOut_.assign(B.blocks.size(), Bits(n_));
    std::vector<Bits> liveIn = liveOut_;
    for (bool ch = true; ch;) {
      ch = false;
      for (size_t b = B.blocks.size(); b--;) {
        Bits live(n_);
        for (int s : successors(b))
          for (size_t v = 0; v < n_; v++)
            if (liveIn[s][v] && (!again(b) || (int)v == B.captures))
              live[v] = true;
        liveOut_[b] = live;
        termUses(B.blocks[b].term, live);
        auto &st = B.blocks[b].stmts;
        for (size_t i = st.size(); i--;)
          before(st[i], live);
        if (live != liveIn[b]) {
          liveIn[b] = std::move(live);
          ch = true;
        }
      }
    }
  }

  // Can the next call of this closure use a borrow that this one stored in a
  // captured variable? Not if it gives all of those new values first.
  bool remembers() {
    auto &vars = F.captures->fields;
    auto step = [&](const Place &p, Bits &live, bool dest) {
      if (p.local != B.captures)
        return;
      if (p.proj.size() < 2) {
        live.assign(live.size(), true);
        return;
      }
      int v = p.proj[1].i; // after the step to the captures
      live[v] = !dest || p.proj.size() != (B.capturedByRef[v] ? 3 : 2);
    };
    std::vector<Bits> in(B.blocks.size(), Bits(vars.size()));
    for (bool ch = true; ch;) {
      ch = false;
      for (size_t b = B.blocks.size(); b--;) {
        Bits live(vars.size());
        for (int s : successors(b))
          for (size_t v = 0; v < live.size(); v++)
            if (in[s][v])
              live[v] = true;
        auto op = [&](const Operand &o) {
          if (o.k != Operand::Const)
            step(o.place, live, false);
        };
        op(B.blocks[b].term.cond);
        auto &st = B.blocks[b].stmts;
        for (size_t n = st.size(); n--;) {
          Inst &i = st[n];
          if (i.k == Inst::Assign || i.k == Inst::Call)
            step(i.dest, live, true);
          if (i.k == Inst::Assign && (i.rv.k == Rvalue::Ref || i.rv.k == Rvalue::RefRange || i.rv.k == Rvalue::Discr))
            step(i.rv.place, live, false);
          for (auto *o : {&i.rv.a, &i.rv.b, &i.callee.ptr})
            op(*o);
          for (auto &o : i.rv.ops)
            op(o);
          for (auto &o : i.args)
            op(o);
        }
        if (live != in[b]) {
          in[b] = std::move(live);
          ch = true;
        }
      }
    }
    for (size_t v = 0; v < vars.size(); v++)
      if (Type *t = tc.strip(vars[v].type); in[0][v] && tc.hasBorrow(B.capturedByRef[v] ? t->elem : t))
        return true;
    return false;
  }

  // --- loans ---

  // How a place is reached: directly, or through someone else's pointer.
  struct Route {
    bool shared = false, foreign = false;
  };
  Route route(const Place &p, size_t from = 0) {
    Route r;
    for (size_t i = from; i < p.proj.size(); i++) {
      if (p.proj[i].k != Proj::Deref)
        continue;
      Type *t = tc.strip(placeType(tc, B, p, i));
      if (t->own == Own::Raw || (t->own == Own::Borrowed && !t->mut))
        r.shared = r.foreign = true; // protected (or not) by whoever made the pointer
      else if (t->own == Own::Borrowed)
        r.foreign = true;
    }
    return r;
  }

  Loans held(std::map<int, Loans> &s, const Operand &o) {
    if (o.k == Operand::Const || !carries_[o.place.local] || !tc.hasBorrow(o.ty))
      return {};
    return s[o.place.local];
  }

  // `c = c->next`: once c points elsewhere, a borrow that went through its old
  // value no longer says anything about c. Whoever holds such a borrow also
  // holds the ones that c itself had, and those stay (see Rvalue::Ref).
  void forget(std::map<int, Loans> &s, const Place &d, Loans &l) {
    if (std::any_of(d.proj.begin(), d.proj.end(), [](const Proj &p) { return p.k == Proj::Index; }))
      return; // one element of many
    auto old = [&](int id) {
      const Loan &y = loans_[id];
      return !y.param && y.place.local == d.local && y.place.proj.size() > d.proj.size() &&
             std::equal(d.proj.begin(), d.proj.end(), y.place.proj.begin()) && route(y.place, d.proj.size()).foreign;
    };
    std::erase_if(l, old);
    for (auto &[v, held] : s)
      std::erase_if(held, old);
  }

  void store(std::map<int, Loans> &s, const Place &d, Loans l, Loc loc) {
    int v = d.local;
    for (int id : l) // `x = f(&x)`, where the result still points into x
      if (report_ && !unsafe_ && d.proj.empty() && carries_[v] && conflicts(loans_[id], d, Access::Write)) {
        P.diag.error(loc, "E2002", "cannot store a borrow of '" + rootName(d) + "' in '" + placeName(tc, B, d) + "' itself")
            .note(loans_[id].loc, "borrowed here");
        break;
      }
    forget(s, d, l);
    if (d.proj.empty()) {
      if (carries_[v])
        s[v] = l;
      return;
    }
    if (l.empty())
      return;
    // Where the memory being written may be. `*p` of a parameter that always
    // points to the same thing is there, and not in what was stored in it.
    Loans via = s[v];
    if (d.proj[0].k == Proj::Deref && std::none_of(d.proj.begin() + 1, d.proj.end(), [](const Proj &p) { return p.k == Proj::Deref; }))
      if (Loans own; v >= 1 && v <= (int)B.params && (direct(v, own), !own.empty()))
        via = own;
    if (carries_[v])
      s[v].insert(l.begin(), l.end());
    if (route(d).foreign) {
      // `c->at = &mut c->at->next` leaves only one way to the next one.
      Loans rest;
      Place to = expand(d);
      for (int y : l) {
        Place from = expand(loans_[y].place);
        if (loans_[y].param || from.local != to.local || from.proj.size() <= to.proj.size() || from.proj[to.proj.size()].k != Proj::Deref ||
            !std::equal(to.proj.begin(), to.proj.end(), from.proj.begin()))
          rest.insert(y);
      }
      storeBehind(s, via, rest, loc, {}, d);
    }
  }
  // Something carrying `l` was written into memory reached through `via`.
  // `own` are loans that may have been written there too, but only where the
  // types allow it: a call can store an argument behind itself.
  // Adds the loans held by variables that `l` leads to.
  Loans reach(std::map<int, Loans> &s, Loans l) {
    std::vector<int> work(l.begin(), l.end());
    while (!work.empty()) {
      Loan &t = loans_[work.back()];
      work.pop_back();
      if (t.param || !carries_[t.place.local] || !tc.hasBorrow(placeType(tc, B, t.place)))
        continue;
      auto at = s.find(t.place.local);
      if (at == s.end())
        continue;
      for (int y : at->second)
        if (l.insert(y).second)
          work.push_back(y);
    }
    return l;
  }
  // Does y point to memory that belongs to this closure itself?
  bool ownCapture(const Loan &y) {
    if (y.param || y.place.local != B.captures)
      return false;
    for (size_t i = 1; i < y.place.proj.size(); i++) // the first step leads to the captures
      if (y.place.proj[i].k == Proj::Deref && tc.strip(placeType(tc, B, y.place, i))->own != Own::Owned)
        return false;
    return true;
  }
  // The loans of the very memory that variable v points to, as far as it is known
  // what v points to. The others that it carries may be of what is stored there.
  void direct(int v, Loans &out) {
    if (v >= 1 && v <= (int)B.params) {
      for (size_t n = 0; n < loans_.size() && loans_[n].param; n++)
        if (loans_[n].place.local == v && defs_[v].empty())
          out.insert(n);
      return;
    }
    if (defs_[v].size() != 1)
      return;
    Inst &x = B.blocks[defs_[v][0].first].stmts[defs_[v][0].second];
    const Rvalue &r = x.rv;
    if (x.k != Inst::Assign)
      return;
    if (r.k == Rvalue::Ref || r.k == Rvalue::RefRange) {
      if (auto it = loanIds_.find(defs_[v][0]); it != loanIds_.end())
        out.insert(it->second);
      if (!r.place.proj.empty() && r.place.proj[0].k == Proj::Deref)
        direct(r.place.local, out);
    } else if ((r.k == Rvalue::Use || (r.k == Rvalue::Cast && (r.cast == CastK::ToNullable || r.cast == CastK::ToNonNull))) &&
               r.a.k != Operand::Const && r.a.place.proj.empty()) {
      direct(r.a.place.local, out);
    }
  }
  Loans directOf(const Operand &o) {
    Loans r;
    if (o.k == Operand::Const || !o.ty)
      return r;
    Type *t = tc.strip(o.ty);
    if (o.place.proj.empty() && t->isPtrLike() && t->own == Own::Borrowed)
      direct(o.place.local, r);
    return r;
  }
  // `(*q).f` where q is always `&mut x.g` is `x.g.f`.
  Place expand(Place p) {
    for (int n = 0; n < 100 && !p.proj.empty() && p.proj[0].k == Proj::Deref && defs_[p.local].size() == 1; n++) {
      Inst &x = B.blocks[defs_[p.local][0].first].stmts[defs_[p.local][0].second];
      if (x.k != Inst::Assign || p.local <= (int)B.params)
        break;
      if (x.rv.k == Rvalue::Ref) {
        Place q = x.rv.place;
        q.proj.insert(q.proj.end(), p.proj.begin() + 1, p.proj.end());
        p = q;
      } else if (x.rv.k == Rvalue::Use && x.rv.a.k != Operand::Const) {
        Place q = x.rv.a.place;
        q.proj.insert(q.proj.end(), p.proj.begin(), p.proj.end());
        p = q;
      } else {
        break;
      }
    }
    return p;
  }
  // May y be a borrow of something that parameter p gives mutable access to?
  // Stored behind p as well, it would leave two ways to the same memory, and
  // no caller could tell. So that is an error, and callers need not expect it.
  bool partOf(std::map<int, Loans> &s, const Loan &y, int p, const Place &into) {
    if (y.param)
      return false;
    Place at = expand(y.place);
    if (!route(at).foreign)
      return false;
    if (p == B.captures) { // each captured variable counts on its own
      if (at.local != p || at.proj.size() <= 2 || into.local < 0)
        return false;
      if (into.local == p)
        return into.proj.size() > 1 && into.proj[1] == at.proj[1];
      Loans to = reach(s, s[into.local]); // a pointer with several targets
      return std::any_of(to.begin(), to.end(), [&](int z) {
        const Place &x = loans_[z].place;
        return x.local == p && x.proj.size() > 1 && x.proj[1] == at.proj[1];
      });
    }
    if (y.capture || at.local == p)
      return at.local == p && !y.capture;
    Loans from = reach(s, s[at.local]);
    return std::any_of(from.begin(), from.end(), [&](int z) { return loans_[z].param && loans_[z].place.local == p; }) &&
           tc.leadsTo(B.locals[p].ty, placeType(tc, B, y.place));
  }
  void storeBehind(std::map<int, Loans> &s, const Loans &via, const Loans &l, Loc loc, const Loans &own = {}, Place into = {}) {
    if (into.local >= 0)
      into = expand(into);
    // No closure stores a borrow of a captured variable in that same variable,
    // see partOf(), so what loan `at` leads to will not hold `at` itself.
    auto stored = [&](Type *into, int at) {
      Loans r = l;
      for (int y : own)
        if (y == at && loans_[y].capture)
          continue;
        else if (loans_[y].param || tc.canPointInto(into, placeType(tc, B, loans_[y].place, loans_[y].place.proj.size())))
          r.insert(y);
      return r;
    };
    // `via` may lead to a variable that holds further mutable borrows, whose
    // targets are then within reach as well.
    std::vector<int> work(via.begin(), via.end());
    Loans seen = via;
    std::set<std::tuple<int, Type *, int>> targets; // variable, type of the part that is lent, loan
    for (size_t i = 0; i < work.size(); i++) {
      Loan &t = loans_[work[i]];
      if (t.param || !carries_[t.place.local])
        continue;
      targets.insert({t.place.local, placeType(tc, B, t.place, t.place.proj.size()), work[i]});
      if (Type *at = placeType(tc, B, t.place); !tc.stores(at) && !tc.runs(at))
        continue; // nothing there leads further
      for (int y : s[t.place.local])
        if ((loans_[y].param || loans_[y].mut) && seen.insert(y).second)
          work.push_back(y);
    }
    for (auto [v, part, at] : targets) {
      Loans add = stored(part, at);
      s[v].insert(add.begin(), add.end());
    }
    bool told = false;
    for (int x : work) {
      Loan &t = loans_[x];
      if (!t.param || !tc.stores(B.locals[t.place.local].ty))
        continue;
      bool captures = t.place.local == B.captures;
      for (int y : stored(B.locals[t.place.local].ty, x))
        if (captures && report_ && !unsafe_ && (ownCapture(loans_[y]) || (loans_[y].param && loans_[y].place.local != B.captures)))
          P.diag.error(loc, "E0406", loans_[y].param ? "what '" + rootName(loans_[y].place) + "' refers to may not outlive this call of the closure"
                                                     : "'" + placeName(tc, B, loans_[y].place) + "' belongs to the closure and cannot be borrowed for longer")
              .note(loans_[y].loc, loans_[y].param ? "passed in here" : "borrowed here")
              .note("a closure may only keep borrows that it captured");
        else if (!loans_[y].param && !route(loans_[y].place).foreign && report_ && !unsafe_)
          P.diag.error(loc, "E0406", "borrow of '" + rootName(loans_[y].place) + "' escapes through a parameter")
              .note(loans_[y].loc, "borrowed here")
              .note("the caller could use it after this function returns");
        else if (report_ && !unsafe_ && !told && (told = partOf(s, loans_[y], t.place.local, into)))
          P.diag.error(loc, "E0406", "a borrow of what '" + part(loans_[y].place) + "' gives access to cannot be stored behind it as well")
              .note(loans_[y].loc, "borrowed here")
              .help("store an index, or something that does not borrow");
    }
  }

  std::string part(const Place &p) { // the parameter or captured variable
    Place at = expand(p);
    if (at.local == B.captures && at.proj.size() > 1)
      at.proj.resize(2);
    else
      at.proj.clear();
    return placeName(tc, B, at);
  }
  std::string rootName(const Place &p) {
    auto &n = B.locals[p.local].name;
    return n.empty() ? "a temporary value" : n;
  }

  bool conflicts(const Loan &l, const Place &p, Access a) {
    if (l.param || l.place.local != p.local)
      return false;
    if (!l.mut && (a == Access::Read || a == Access::Borrow))
      return false;
    if (a == Access::Dead)
      return !l.lend && !route(l.place).foreign;
    if (a == Access::Write && l.place.proj.size() > p.proj.size()) {
      // Pointing a borrowed pointer elsewhere does not touch its old target.
      bool same = std::equal(p.proj.begin(), p.proj.end(), l.place.proj.begin());
      if (same && route(l.place, p.proj.size()).foreign)
        return false;
    }
    return overlap(l.place, p);
  }
  // RFC-0020 §9.1: two places in the same variable are apart if their paths
  // lead to different fields of one struct. Elements count as the same one.
  bool overlap(const Place &a, const Place &b) {
    for (size_t i = 0; i < a.proj.size() && i < b.proj.size(); i++) {
      const Proj &x = a.proj[i], &y = b.proj[i];
      if (x == y || (x.k == Proj::Index && y.k == Proj::Index))
        continue;
      return x.k != Proj::Field || y.k != Proj::Field;
    }
    return true;
  }

  void access(std::map<int, Loans> &s, const Bits &live, const Place &p, Access a, Loc l, int bb, size_t at) {
    if (!report_ || unsafe_)
      return;
    if (a != Access::Dead && route(p).shared && a != Access::Write)
      return; // reading through a shared pointer never conflicts
    for (auto &[v, held] : s) {
      if (!live[v])
        continue;
      // A borrow of something that holds borrows keeps those in use as well.
      for (int id : reach(s, held)) {
        Loan &k = loans_[id];
        if (!conflicts(k, p, a))
          continue;
        std::string n = placeName(tc, B, p), root = rootName(p);
        DiagRecord *e;
        if (B.locals[p.local].isGuard) { // accessed again only to release the lock
          if (a == Access::Dead)
            return;
          auto &r = P.diag.error(k.loc, "E0807", "a borrow of the locked value is used after the lock is released");
          r.note(l, "the lock is released at the end of the block that this is in");
          if (Loc u; laterUse(v, bb, at, u))
            r.note(u, "borrow later used here");
          return;
        }
        const char *kind = k.mut ? "mutable borrow occurs here" : "immutable borrow occurs here";
        switch (a) {
        case Access::BorrowMut:
          e = &P.diag.error(l, "E2001", "cannot borrow '" + n + "' as mutable " +
                                            (k.mut ? "more than once at a time" : "because it is also borrowed as immutable"));
          break;
        case Access::Borrow:
          e = &P.diag.error(l, "E2001", "cannot borrow '" + n + "' because it is already borrowed as mutable");
          break;
        case Access::Write:
          e = &P.diag.error(l, "E2002", "cannot mutate '" + n + "' because it is borrowed");
          break;
        case Access::Read:
          e = &P.diag.error(l, "E2005", "cannot read '" + n + "' while it is mutably borrowed");
          break;
        case Access::Move:
          e = &P.diag.error(l, "E2006", "cannot move or free '" + n + "' while it is borrowed");
          break;
        default:
          if (k.capture) {
            e = &P.diag.error(k.loc, "E1702", "closure borrows '" + root + "' which does not live long enough");
            e->note(l, "'" + root + "' goes out of scope here while the closure can still run")
                .help("write 'move' before the parameters to give the closure its own copy or ownership");
            break;
          }
          e = &P.diag.error(k.loc, "E0406", (B.locals[p.local].name.empty() ? root : "'" + root + "'") + " does not live long enough");
          e->note(l, B.locals[p.local].name.empty() ? "it is destroyed here" : "'" + root + "' goes out of scope here while still borrowed");
        }
        if (a != Access::Dead)
          e->note(k.loc, kind);
        Loc u;
        if (laterUse(v, bb, at, u))
          e->note(u, "borrow later used here");
        if (repeats_ && v == B.captures && k.loc.begin >= l.begin)
          e->note("the closure can be called again and still has this borrow then");
        return;
      }
    }
  }

  // The next use of variable v after instruction `at` of block bb.
  bool laterUse(int v, int bb, size_t at, Loc &out) {
    std::deque<std::pair<int, size_t>> q = {{bb, at}};
    std::set<int> seen;
    while (!q.empty()) {
      auto [b, from] = q.front();
      q.pop_front();
      auto &st = B.blocks[b].stmts;
      for (size_t i = from; i < st.size(); i++) {
        bool hit = false;
        uses(st[i], [&](int x) { hit |= x == v; });
        if (hit) {
          out = st[i].loc;
          return true;
        }
      }
      if (B.blocks[b].term.k == Term::Return && v == 0) {
        out = B.blocks[b].term.loc;
        return true;
      }
      for (int s : successors(b))
        if (seen.insert(s).second)
          q.push_back({s, 0});
    }
    return false;
  }

  void block(int b, std::map<int, Loans> &s) {
    auto &st = B.blocks[b].stmts;
    // Liveness before and after each instruction, from the end backwards.
    std::vector<Bits> after;
    Bits live = liveOut_[b];
    if (report_) {
      termUses(B.blocks[b].term, live);
      after.resize(st.size() + 1);
      for (size_t i = st.size(); i--;) {
        after[i + 1] = live;
        before(st[i], live);
      }
      after[0] = live;
    }
    static const Bits none;
    for (size_t i = 0; i < st.size(); i++) {
      Inst &x = st[i];
      unsafe_ = x.isUnsafe;
      const Bits &pre = report_ ? after[i] : none, &post = report_ ? after[i + 1] : none;
      auto operand = [&](const Operand &o) {
        if (o.k != Operand::Const && o.place.local >= 0)
          access(s, pre, o.place, o.k == Operand::Move ? Access::Move : Access::Read, x.loc, b, i);
      };
      switch (x.k) {
      case Inst::Dead:
        if (repeats_ && x.dest.local == B.captures)
          break;
        access(s, post, x.dest, Access::Dead, x.loc, b, i + 1);
        s.erase(x.dest.local);
        break;
      case Inst::Zero: case Inst::Live:
        break;
      case Inst::Assert:
        operand(x.args[0]);
        break;
      case Inst::Assign: {
        const Rvalue &r = x.rv;
        Loans l;
        if (r.k == Rvalue::Ref || r.k == Rvalue::RefRange) {
          operand(r.a);
          operand(r.b);
          access(s, pre, r.place, r.mut ? Access::BorrowMut : Access::Borrow, x.loc, b, i);
          Route via = route(r.place);
          if (via.foreign || r.lend)
            l = s[r.place.local];
          if (!via.shared && !unsafe_)
            l.insert(loanAt(b, i, r, x.loc));
        } else if (r.k == Rvalue::Discr) {
          access(s, pre, r.place, Access::Read, x.loc, b, i);
        } else {
          for (auto *o : {&r.a, &r.b}) {
            operand(*o);
            auto h = held(s, *o);
            l.insert(h.begin(), h.end());
          }
          for (auto &o : r.ops) {
            operand(o);
            auto h = held(s, o);
            l.insert(h.begin(), h.end());
          }
          if (r.ty && !tc.hasBorrow(r.ty)) {
            if (tc.strip(r.ty)->k == TK::Closure && !l.empty() && report_ && !unsafe_) {
              Loan &k = loans_[*l.begin()];
              P.diag.error(x.loc, "E1703", "a '@move closure' cannot hold borrows, but this one borrows from '" + rootName(k.place) + "'")
                  .note(k.loc, k.param ? "borrowed by the caller" : "borrowed here")
                  .help("capture with 'move' instead, and only values that are not borrows themselves");
            }
            l.clear();
          }
        }
        access(s, post, x.dest, Access::Write, x.loc, b, i + 1);
        store(s, x.dest, l, x.loc);
        break;
      }
      case Inst::Call: {
        Loans l;
        for (auto &o : x.args) {
          operand(o);
          auto h = held(s, o);
          l.insert(h.begin(), h.end());
        }
        Loans code; // what the closure being called has captured
        if (x.callee.k == Callee::Closure || x.callee.k == Callee::Release) {
          operand(x.callee.ptr);
          code = held(s, x.callee.ptr);
          l.insert(code.begin(), code.end());
        }
        // A callee may store what it was given behind any mutable borrow
        // whose target can hold borrows. The types may also allow it to store a
        // part of an argument in the argument itself; library code never does.
        bool library = x.callee.k == Callee::Fn && x.callee.mod && x.callee.mod->isPrelude;
        std::vector<Loans> given;
        for (auto &o : x.args)
          given.push_back(held(s, o));
        // What may be stored somewhere: no function stores a borrow of `*p` in
        // `*p`, see partOf(), and no closure one of its own memory.
        auto inside = [&](const Operand &o, const Loans &of) {
          Loans r = reach(s, of);
          for (int y : directOf(o))
            r.erase(y);
          return r;
        };
        Loans captured = code;
        for (int y : directOf(x.callee.ptr))
          captured.erase(y);
        for (size_t n = 0; n < x.args.size(); n++) {
          auto &o = x.args[n];
          if (o.k == Operand::Const || !tc.stores(o.ty))
            continue;
          Loans others = captured;
          for (size_t m = 0; m < given.size(); m++)
            if (m != n)
              others.insert(given[m].begin(), given[m].end());
          // Safe code can only make pointers to what the arguments contain.
          Loans usable;
          for (int y : others)
            for (int z : reach(s, {y}))
              if (tc.canPointInto(o.ty, placeType(tc, B, loans_[z].place, loans_[z].place.proj.size()), loans_[z].param, true)) {
                usable.insert(y);
                break;
              }
          others = usable;
          storeBehind(s, s[o.place.local], others, x.loc, library ? Loans{} : inside(o, given[n]), o.place.with(Proj::Deref));
        }
        // A closure that runs can store one thing it captured in another.
        if (x.callee.k == Callee::Closure && tc.runs(x.callee.ptr.ty))
          storeBehind(s, code, {}, x.loc, inside(x.callee.ptr, code));
        for (size_t n = 0; n < x.args.size(); n++)
          if (x.args[n].k != Operand::Const && tc.runs(x.args[n].ty))
            storeBehind(s, given[n], {}, x.loc, inside(x.args[n], given[n]));
        bool self = x.callee.k == Callee::Fn && x.callee.decl && lendsSelf(*x.callee.decl, x.callee.impl);
        if (self)
          l = given[0];
        // The result may borrow from any argument, or only from what is stored there.
        Type *result = placeType(tc, B, x.dest);
        if (carries_[x.dest.local] && tc.hasBorrow(result)) {
          l = self ? Loans{} : code;
          for (size_t n = 0; n < (self ? 1 : given.size()); n++) {
            Loans part = given[n];
            if (Loans d = directOf(x.args[n]); !d.empty() && !tc.mayLend(tc.strip(x.args[n].ty)->elem, result))
              for (int y : d) {
                // One that forget() removed leads to what its variable pointed to
                // then. Those loans are in `part`, unlike what it holds now.
                if (!part.erase(y) && !loans_[y].param && route(loans_[y].place).foreign)
                  continue;
                if (auto &in = s[loans_[y].place.local]; carries_[loans_[y].place.local])
                  part.insert(in.begin(), in.end());
              }
            l.insert(part.begin(), part.end());
          }
        }
        access(s, post, x.dest, Access::Write, x.loc, b, i + 1);
        store(s, x.dest, l, x.loc);
        break;
      }
      }
    }
    if (B.blocks[b].term.k == Term::Return)
      checkReturn(s, B.blocks[b].term.loc);
  }

  // RFC-0020 §5.3: a method that borrows `self` and returns a borrow returns a
  // part of `self`. Its other arguments are free again after the call.
  static bool lendsSelf(const Decl &d, const Decl *impl) {
    auto borrow = [](const TypeExpr *t) {
      return t && (t->quals.borrowed || ((t->kind == TypeExpr::Ptr || t->kind == TypeExpr::Slice) && !t->quals.owned && !t->quals.raw));
    };
    return impl && !d.params.empty() && d.params[0].name == "self" && borrow(d.params[0].type.get()) && d.type && d.type->quals.borrowed;
  }
  void checkReturn(const std::map<int, Loans> &s, Loc l) {
    auto it = s.find(0);
    if (!report_ || it == s.end() || !lendsSelf(*F.decl, F.impl))
      return;
    for (int n : it->second)
      if (Loan &k = loans_[n]; k.param && k.place.local != 1) {
        P.diag.error(l, "E2007", "this method returns a borrow of '" + rootName(k.place) + "' instead of 'self'")
            .note(k.loc, "only borrowed during the call")
            .help("a method that borrows 'self' returns a part of it; use a function outside of 'impl' for other borrows");
        return;
      }
  }

  int loanAt(int b, size_t i, const Rvalue &r, Loc l) {
    auto [it, fresh] = loanIds_.insert({{b, i}, (int)loans_.size()});
    if (fresh) {
      Loan k;
      k.place = r.place;
      k.mut = r.mut;
      k.capture = r.capture;
      k.lend = r.lend;
      k.loc = l;
      loans_.push_back(k);
    }
    return it->second;
  }

  Program &P;
  TypeCtx &tc;
  FnInst &F;
  Body &B;
  size_t n_;
  std::vector<bool> carries_;
  std::vector<Bits> liveOut_;
  std::vector<std::vector<std::pair<int, size_t>>> defs_; // where each whole variable may get a value
  std::vector<Loan> loans_;
  std::map<std::pair<int, size_t>, int> loanIds_;
  bool report_ = false, unsafe_ = false;
  bool repeats_ = false; // a closure that can be called more than once
};

} // namespace

void checkBorrows(Program &p, FnInst &f) { Checker(p, f).run(); }

} // namespace c30
