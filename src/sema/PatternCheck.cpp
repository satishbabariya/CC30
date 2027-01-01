// Exhaustiveness and reachability of patterns (RFC-0018 §6), following
// Maranget's "Warnings for pattern matching".
#include "sema/Lower.h"
#include <algorithm>

namespace c30 {
namespace {

using Row = std::vector<Pat>;

Pat wild(Type *t) {
  Pat p;
  p.ty = t;
  return p;
}
bool isWild(const Pat &p) { return p.k == Pat::Wild || p.k == Pat::Bind; }

// Splits or-patterns in the first column into separate rows.
void expand(const Row &r, std::vector<Row> &out) {
  if (!r.empty() && r[0].k == Pat::Or) {
    for (auto &s : r[0].subs) {
      Row n = r;
      n[0] = s;
      expand(n, out);
    }
    return;
  }
  out.push_back(r);
}

struct Checker {
  TypeCtx &tc;

  std::string show(__int128 v) { return Value::integer(v).key(); }

  // Integer-like types are matched as ranges over their full domain.
  bool domain(Type *t, __int128 &lo, __int128 &hi) {
    if (t->k == TK::Bool) {
      lo = 0;
      hi = 1;
      return true;
    }
    if (t->k != TK::Int)
      return false;
    lo = t->isSigned ? -((__int128)1 << (t->bits - 1)) : 0;
    hi = ((__int128)1 << (t->bits - t->isSigned)) - 1;
    return true;
  }

  std::vector<Type *> parts(Type *t, int variant) {
    if (t->k == TK::Union)
      return t->variants[variant].payload;
    std::vector<Type *> r;
    if (t->k == TK::Struct)
      for (auto &f : t->fields)
        r.push_back(f.type);
    if (t->k == TK::Ptr && variant == 0) // variant 1 is null
      r.push_back(t->elem);
    return r;
  }

  // Rows that can match constructor `variant` (or range [lo,hi]), with the
  // first column replaced by the constructor's parts.
  Row specialize(const Row &r, const std::vector<Type *> &ps, bool &ok, int variant, __int128 lo, __int128 hi) {
    Row n;
    const Pat &h = r[0];
    ok = true;
    if (isWild(h)) {
      for (auto *t : ps)
        n.push_back(wild(t));
    } else if (h.k == Pat::IntRange) {
      ok = h.lo <= lo && hi <= h.hi;
    } else if (h.k == Pat::Variant) {
      ok = h.variant == variant;
      n = h.subs;
    } else {
      ok = h.k == Pat::Null ? variant == 1 : h.k == Pat::Struct || (h.k == Pat::Deref && variant == 0);
      n = h.subs;
    }
    n.insert(n.end(), r.begin() + 1, r.end());
    return n;
  }

  bool tryCtor(const std::vector<Row> &rows, const Row &q, int variant, __int128 lo, __int128 hi,
               std::vector<std::string> *w) {
    Type *t = tc.strip(q[0].ty);
    auto ps = parts(t, variant);
    std::vector<Row> next;
    for (auto &r : rows) {
      bool ok;
      Row n = specialize(r, ps, ok, variant, lo, hi);
      if (ok)
        next.push_back(std::move(n));
    }
    bool ok;
    Row nq = specialize(q, ps, ok, variant, lo, hi);
    if (!ok || !useful(next, nq, w))
      return false;
    if (w) {
      std::string s;
      std::vector<std::string> sub(w->begin(), w->begin() + ps.size());
      w->erase(w->begin(), w->begin() + ps.size());
      auto join = [&] {
        std::string j;
        for (size_t i = 0; i < sub.size(); i++)
          j += (i ? ", " : "") + sub[i];
        return j;
      };
      if (t->k == TK::Bool) {
        s = lo ? "true" : "false";
      } else if (t->k == TK::Int) {
        __int128 a, b;
        domain(t, a, b);
        s = lo == a && hi == b ? "_" : lo == hi ? show(lo) : show(lo) + ".." + show(hi);
      } else if (t->k == TK::Ptr) {
        s = variant ? "null" : "&" + sub[0];
      } else if (t->k == TK::Struct) {
        s = t->decl->name + " { " + join() + " }";
      } else {
        s = t->variants[variant].name + (sub.empty() ? "" : "(" + join() + ")");
      }
      w->insert(w->begin(), s);
    }
    return true;
  }

  bool useful(const std::vector<Row> &in, const Row &q, std::vector<std::string> *w) {
    if (q.empty())
      return in.empty();
    if (q[0].k == Pat::Or) {
      std::vector<Row> alts;
      expand(q, alts);
      return std::any_of(alts.begin(), alts.end(), [&](Row &a) { return useful(in, a, w); });
    }
    std::vector<Row> rows;
    for (auto &r : in)
      expand(r, rows);
    Type *t = tc.strip(q[0].ty);
    tc.complete(t);
    __int128 lo, hi;
    if (domain(t, lo, hi)) {
      if (!isWild(q[0]))
        lo = q[0].lo, hi = q[0].hi;
      // Cut the queried range wherever some row's range starts or ends.
      std::vector<__int128> cuts = {lo};
      for (auto &r : rows)
        if (r[0].k == Pat::IntRange) {
          if (r[0].lo > lo && r[0].lo <= hi) cuts.push_back(r[0].lo);
          if (r[0].hi >= lo && r[0].hi < hi) cuts.push_back(r[0].hi + 1);
        }
      std::sort(cuts.begin(), cuts.end());
      cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
      Row nq = q;
      for (size_t i = 0; i < cuts.size(); i++)
        if (tryCtor(rows, nq = [&] { Row x = q; x[0] = wild(q[0].ty); return x; }(), 0, cuts[i],
                    i + 1 < cuts.size() ? cuts[i + 1] - 1 : hi, w))
          return true;
      return false;
    }
    if (t->k == TK::Enum || t->k == TK::Union) {
      for (int v = 0; v < (int)t->variants.size(); v++)
        if ((isWild(q[0]) || q[0].variant == v) && tryCtor(rows, q, v, 0, 0, w))
          return true;
      return false;
    }
    bool structured = q[0].k == Pat::Struct || q[0].k == Pat::Deref;
    for (auto &r : rows)
      structured |= r[0].k == Pat::Struct || r[0].k == Pat::Deref;
    if (structured && t->k == TK::Ptr && t->nullable && t->own != Own::Raw && tryCtor(rows, q, 1, 0, 0, w))
      return true;
    if (structured)
      return tryCtor(rows, q, 0, 0, 0, w);
    // Strings, floats, pointers: an open domain, so only wildcards cover it.
    std::vector<Row> rest;
    for (auto &r : rows) {
      bool same = isWild(r[0]) || (r[0].k == q[0].k && ((q[0].k == Pat::StrLit && r[0].name == q[0].name) ||
                                                        (q[0].k == Pat::FloatLit && r[0].f == q[0].f) ||
                                                        q[0].k == Pat::Null));
      if (same)
        rest.push_back(Row(r.begin() + 1, r.end()));
    }
    if (!useful(rest, Row(q.begin() + 1, q.end()), w))
      return false;
    if (w)
      w->insert(w->begin(), "_");
    return true;
  }
};

} // namespace

bool patternUseful(TypeCtx &tc, const std::vector<std::vector<Pat>> &rows, const std::vector<Pat> &q,
                   std::vector<std::string> *witness) {
  return Checker{tc}.useful(rows, q, witness);
}

} // namespace c30
