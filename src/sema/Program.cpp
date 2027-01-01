#include "sema/Program.h"
#include "analysis/Analysis.h"
#include <cerrno>
#include "legacy/Header.h"
#include "syntax/Parser.h"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>

namespace c30 {

namespace fs = std::filesystem;

// Generated from lib/prelude.c30 at build time.
extern const char kPreludeSource[];

static bool readFile(const std::string &p, std::string &out) {
  std::ifstream f(p, std::ios::binary);
  if (!f)
    return false;
  std::stringstream s;
  s << f.rdbuf();
  out = s.str();
  return true;
}

Program::Program(Diag &d, Options o) : diag(d), opts(std::move(o)), tc(opts.pointerSize) {
  tc.completer = [this](Type *t) { completeType(t); };
}

// --- modules (RFC-0006, RFC-0021 §7) ---

Module *Program::loadFile(const std::string &path, const std::string &text, const std::string &expect, Loc from) {
  auto m = std::make_unique<Module>();
  m->path = path;
  uint32_t file = diag.addFile(path, text);
  m->isInterface = fs::path(path).extension() == ".c30i";
  if (m->isInterface)
    m->path = diag.readOrigins(file);
  m->ast = parseModule(diag, file, path == "<prelude>");
  m->name = m->ast.name;
  if (!expect.empty() && m->name != expect)
    diag.error(from, "E0603", "expected '" + path + "' to declare 'module " + expect + ";'");
  modules_.push_back(std::move(m));
  return modules_.back().get();
}

bool Program::load(const std::vector<std::string> &files, const std::string &root, const std::string &stdlib) {
  root_ = root;
  stdlib_ = stdlib;
  prelude_ = loadFile("<prelude>", kPreludeSource, "", {});
  prelude_->isPrelude = true;
  prelude_->name = "core";
  prelude_->state = 2;
  collect(prelude_, prelude_->ast.decls);
  resultDecl_ = prelude_->symbols.at("Result");
  tc.atomicDecl = prelude_->symbols.at("atomic");
  tc.mutexDecl = prelude_->symbols.at("Mutex");
  resolveComptimeIfs(prelude_, prelude_->ast.decls);
  auto &roots = roots_;
  for (auto &f : files) {
    std::string text;
    if (!readFile(f, text)) {
      fprintf(stderr, "error: cannot read '%s'\n", f.c_str());
      return false;
    }
    Module *m = loadFile(f, text, "", {});
    for (auto *o : roots)
      if (!m->name.empty() && o->name == m->name)
        diag.error(m->ast.nameLoc, "E0604", "module '" + m->name + "' is already defined in '" + o->path + "'");
    roots.push_back(m);
  }
  order_.push_back(prelude_);
  std::vector<Module *> stack;
  for (auto *m : roots)
    visit(m, stack);
  if (diag.errors())
    return false;
  collectHeaders();
  for (auto *m : order_)
    resolveComptimeIfs(m, m->ast.decls);
  if (opts.makeInterfaces || !opts.interfaces.empty())
    for (auto *m : order_)
      if (!m->isPrelude && !m->isLegacy && !m->isInterface)
        m->interface = interfaceOf(diag, m);
  return true;
}

Module *Program::loadHeader(Module *from, const ImportDecl &i) {
  std::vector<std::string> dirs = {fs::path(from->path).parent_path().string()};
  if (dirs[0].empty())
    dirs[0] = ".";
  std::error_code ec;
  std::string key = fs::exists(fs::path(dirs[0]) / i.header, ec) ? (fs::path(dirs[0]) / i.header).lexically_normal().string() : i.header;
  auto [it, fresh] = headers_.insert({key, nullptr});
  if (!fresh && it->second)
    return it->second;
  dirs.insert(dirs.end(), opts.includeDirs.begin(), opts.includeDirs.end());
  Header h = readHeader(i.header, dirs, opts.clangFlags);
  if (!h.error.empty()) {
    diag.error(i.loc, "E0611", "cannot import the C header '" + i.header + "'").note(h.error);
    return nullptr;
  }
  auto m = std::make_unique<Module>();
  m->path = "<" + i.header + ">";
  m->ast = parseModule(diag, diag.addFile(m->path, h.source), false, true);
  m->name = i.name;
  m->isLegacy = true;
  m->missing = std::move(h.skipped);
  m->headerFiles = std::move(h.files);
  m->state = 2;
  order_.push_back(m.get());
  modules_.push_back(std::move(m));
  return it->second = modules_.back().get();
}

// Headers include each other, so the same declaration can be found in several
// of them. It has to be one type or function for all.
void Program::collectHeaders() {
  std::map<std::string, Decl *> same;     // by text
  std::map<std::string, Decl *> complete; // structs by name; null if they differ
  auto isStruct = [](Decl &d) { return d.kind == Decl::Struct || d.kind == Decl::RawUnion; };
  for (bool opaque : {false, true})
    for (auto *m : order_)
      for (auto &d : m->ast.decls) {
        if (!m->isLegacy || d->opaque != opaque)
          continue;
        owner_[d.get()] = m;
        Decl *use = d.get();
        if (auto c = complete.find(d->name); opaque && c != complete.end() && c->second) {
          use = c->second;
        } else {
          use = same.insert({diag.file(d->loc.file).text.substr(d->loc.begin, d->loc.end - d->loc.begin), use}).first->second;
          if (!opaque && isStruct(*d))
            if (auto [it, fresh] = complete.insert({d->name, use}); !fresh && it->second != use)
              it->second = nullptr;
        }
        m->symbols.insert({d->name, use});
      }
}

void Program::explainMissing(DiagRecord &r, Module *from, const std::string &name) {
  auto look = [&](Module *m) {
    auto it = m->missing.find(name);
    if (it != m->missing.end())
      r.note("'" + name + "' in " + m->path + " cannot be used: " + it->second);
    return it != m->missing.end();
  };
  if (look(from))
    return;
  for (auto *m : from->imports)
    if (look(m))
      return;
}

bool Program::checkComplete(Type *t, Loc l) {
  t = tc.strip(t);
  while (t->k == TK::Array)
    t = tc.strip(t->elem);
  if (t->k == TK::Dynamic) {
    diag.error(l, "E0357", "a value of protocol type " + tc.str(t) + " can only be used through a pointer")
        .help("its size depends on the type that implements the protocol");
    return false;
  }
  if (!t->isNominal() || !t->decl->opaque)
    return true;
  diag.error(l, "E0357", "the contents of " + tc.str(t) + " are not known here, so it can only be used through a pointer");
  return false;
}

// Depth-first over imports, producing a topological order.
bool Program::visit(Module *m, std::vector<Module *> &stack) {
  if (m->state == 2)
    return true;
  m->state = 1;
  stack.push_back(m);
  follow(m, m->ast.imports, stack);
  collect(m, m->ast.decls);
  followChosen(m, m->ast.decls, stack);
  stack.pop_back();
  m->state = 2;
  order_.push_back(m);
  return true;
}

int Program::choose(Module *m, Decl &d) {
  Value v;
  if (!d.chosen)
    d.chosen = eval(*d.value, tc.boolT, m, {}, v) ? (v.i ? 1 : 2) : -1;
  return d.chosen;
}

// Imports inside of `comptime if`. Their conditions are evaluated before C
// headers and the declarations inside of any `comptime if` are known.
void Program::followChosen(Module *m, std::vector<DeclP> &decls, std::vector<Module *> &stack) {
  std::function<bool(const std::vector<DeclP> &)> any = [&](const std::vector<DeclP> &ds) {
    return std::any_of(ds.begin(), ds.end(), [&](const DeclP &d) {
      return !d->imports.empty() || !d->elseImports.empty() || (d->kind == Decl::ComptimeIf && (any(d->members) || any(d->elseMembers)));
    });
  };
  if (!any(decls))
    return;
  for (auto &d : decls)
    if (d->kind == Decl::ComptimeIf && (!d->imports.empty() || !d->elseImports.empty() || any(d->members) || any(d->elseMembers)))
      if (int c = choose(m, *d); c > 0) {
        follow(m, c == 1 ? d->imports : d->elseImports, stack);
        followChosen(m, c == 1 ? d->members : d->elseMembers, stack);
      }
}

void Program::follow(Module *m, const std::vector<ImportDecl> &imports, std::vector<Module *> &stack) {
  for (auto &i : imports) {
    Module *dep = nullptr;
    if (!i.header.empty()) {
      dep = loadHeader(m, i);
      if (dep && std::find(m->imports.begin(), m->imports.end(), dep) == m->imports.end())
        m->imports.push_back(dep);
      continue;
    }
    for (auto &o : modules_)
      if (o->name == i.name && !o->isPrelude && !o->isLegacy)
        dep = o.get();
    if (!dep) {
      std::string rel = i.name;
      std::replace(rel.begin(), rel.end(), '.', '/');
      std::string tried;
      std::vector<std::string> bases = {opts.interfaces, root_};
      bases.insert(bases.end(), opts.sourceDirs.begin(), opts.sourceDirs.end());
      bases.push_back(stdlib_);
      for (auto &base : bases)
        for (auto &suffix : &base == &bases[0] ? std::vector<std::string>{".c30i"} : std::vector<std::string>{".c30", "/mod.c30"}) {
          if (dep || base.empty())
            continue;
          std::string p = (fs::path(base) / (rel + suffix)).lexically_normal().string(), text;
          if (readFile(p, text))
            dep = loadFile(p, text, i.name, i.loc);
          else
            tried += (tried.empty() ? "" : ", ") + p;
        }
      if (!dep) {
        diag.error(i.loc, "E0605", "cannot find module '" + i.name + "'").note("looked for " + tried);
        continue;
      }
    }
    if (dep->state == 1) {
      std::string path;
      for (auto it = std::find(stack.begin(), stack.end(), dep); it != stack.end(); ++it)
        path += (*it)->name + " -> ";
      diag.error(i.loc, "E0606", "cyclic import of module '" + i.name + "'").note(path + dep->name);
      continue;
    }
    visit(dep, stack);
    if (std::find(m->imports.begin(), m->imports.end(), dep) == m->imports.end())
      m->imports.push_back(dep);
  }
}

void Program::collect(Module *m, std::vector<DeclP> &decls) {
  for (auto &d : decls) {
    owner_[d.get()] = m;
    for (auto &x : d->members)
      owner_[x.get()] = m;
    if (d->kind == Decl::Impl)
      impls_.push_back({m, d.get()});
    if (d->name.empty())
      continue;
    auto [it, fresh] = m->symbols.insert({d->name, d.get()});
    if (!fresh) {
      if (d->kind == Decl::Init)
        diag.error(d->nameLoc, "E0607", "a module may have only one 'init' block");
      else
        diag.error(d->nameLoc, "E0608", "'" + d->name + "' is already defined in this module")
            .note(it->second->nameLoc, "first defined here");
    }
  }
}

// RFC-0016 §10: `comptime if` selects which declarations exist.
void Program::resolveComptimeIfs(Module *m, std::vector<DeclP> &decls) {
  for (size_t i = 0; i < decls.size(); i++) {
    if (decls[i]->kind != Decl::ComptimeIf)
      continue;
    Decl &d = *decls[i];
    int c = choose(m, d);
    if (c < 0)
      continue;
    auto chosen = std::move(c == 1 ? d.members : d.elseMembers);
    collect(m, chosen);
    resolveComptimeIfs(m, chosen);
    for (auto &c : chosen)
      m->ast.decls.push_back(std::move(c)); // `decls` may alias this vector
  }
}

Decl *Program::lookupIn(Module *m, Module *from, const std::string &name, Loc loc, bool quiet) {
  auto it = m->symbols.find(name);
  if (it == m->symbols.end())
    return nullptr;
  if (m != from && !it->second->exported && !quiet) {
    diag.error(loc, "E0602", "'" + name + "' is private to module '" + m->name + "'")
        .help("mark it 'export' to use it from other modules");
  }
  return it->second;
}

Decl *Program::lookup(Module *from, const std::string &name, Module *&owner, Loc loc, bool quiet) {
  auto it = from->symbols.find(name);
  if (it != from->symbols.end()) {
    owner = from;
    return it->second;
  }
  Decl *found = nullptr;
  auto imports = [&](bool legacy) {
    Module *in = nullptr;
    for (auto *m : from->imports) {
      auto j = m->symbols.find(name);
      if (m->isLegacy != legacy || j == m->symbols.end() || !j->second->exported || j->second == found)
        continue;
      if (found) {
        if (quiet)
          return true;
        diag.error(loc, "E0609", "'" + name + "' is exported by both '" + in->name + "' and '" + m->name + "'")
            .help("write '" + in->name.substr(in->name.rfind('.') + 1) + "::" + name + "' to choose one");
        return true;
      }
      found = j->second;
      owner = owner_.at(found);
      in = m;
    }
    return found != nullptr;
  };
  if (imports(false))
    return found;
  auto p = prelude_->symbols.find(name);
  if (p != prelude_->symbols.end() && (from == prelude_ || p->second->exported)) {
    owner = prelude_;
    return p->second;
  }
  // C headers declare so much that everything else comes first.
  static const std::set<std::string> kVariants = {"Ok", "Err", "Some", "None"};
  if (!kVariants.count(name) && imports(true))
    return found;
  for (auto *m : from->imports)
    if (m->symbols.count(name)) { // private: lookupIn explains
      owner = m;
      return lookupIn(m, from, name, loc, quiet);
    }
  return nullptr;
}

// Matches a leading module qualifier: `net::ipv4::send` or `ipv4::send`.
Module *Program::findImport(Module *from, const std::vector<PathSeg> &path, size_t &used) {
  for (size_t n = path.size() - 1; n >= 1; n--) {
    std::string dotted;
    for (size_t i = 0; i < n; i++)
      dotted += (i ? "." : "") + path[i].name;
    for (auto *m : from->imports)
      if (m->name == dotted || (n == 1 && m->name.size() > dotted.size() &&
                                m->name.compare(m->name.size() - dotted.size() - 1, std::string::npos, "." + dotted) == 0)) {
        used = n;
        return m;
      }
  }
  return nullptr;
}

// --- types ---

bool Program::rightKind(const GenericParam &g, Type *t, Loc l) {
  if (t->k == TK::Error || g.isNumber == (t->k == TK::Number))
    return true;
  diag.error(l, "E0310", "'" + g.name + "' stands for a " + (g.isNumber ? "number" : "type") + ", but " + tc.str(t) + " is a " +
                             (g.isNumber ? "type" : "number"))
      .note(g.loc, "declared here");
  return false;
}

Type *Program::defaultArg(Decl *d, Module *m, const std::vector<Type *> &before, size_t i) {
  GenericEnv env;
  for (size_t k = 0; k < i; k++)
    env.types.push_back({d->generics[k].name, before[k]});
  TypeScope own{m, &env, PtrDefault::Required, false};
  own.numbers = true;
  return resolveType(*d->generics[i].def, own);
}

void Program::settle(Type *t) {
  t = tc.shallow(t);
  if (!tc.hasInfer(t))
    return;
  if (t->elem)
    settle(t->elem);
  for (size_t i = 0; i < t->args.size(); i++)
    if (tc.shallow(t->args[i])->k == TK::Infer && t->isNominal() && t->decl->generics[i].def)
      tc.unify(t->args[i], defaultArg(t->decl, t->mod, t->args, i));
    else
      settle(t->args[i]);
}

Type *Program::nominalType(Decl *d, Module *m, const std::vector<TypeExprP> &args, const TypeScope &s, Loc loc) {
  std::vector<Type *> as;
  TypeScope in = s;
  in.numbers = true;
  for (auto &a : args)
    as.push_back(resolveType(*a, in));
  size_t want = d->generics.size(), need = 0;
  while (need < want && !d->generics[need].def)
    need++;
  if (as.size() < want && ((as.empty() && s.inferArgs) || (s.inferRest && as.size() >= need)))
    while (as.size() < want)
      as.push_back(tc.infer());
  if (as.size() > want || as.size() < need) {
    diag.error(loc, "E0310", "'" + d->name + "' takes " + (need < want ? std::to_string(need) + " to " : "") + std::to_string(want) +
                                 " generic argument" + (want == 1 ? "" : "s") + ", but " + std::to_string(as.size()) + " given");
    return tc.error;
  }
  while (as.size() < want)
    as.push_back(defaultArg(d, m, as, as.size()));
  for (size_t i = 0; i < want; i++)
    if (Type *t = tc.shallow(as[i]); t->k != TK::Infer && !rightKind(d->generics[i], t, i < args.size() ? args[i]->loc : loc))
      return tc.error;
  if (std::any_of(as.begin(), as.end(), [](Type *t) { return t->k == TK::Error; }))
    return tc.error;
  static const std::map<Decl::Kind, TK> k = {{Decl::Struct, TK::Struct},     {Decl::Union, TK::Union},
                                             {Decl::RawUnion, TK::RawUnion}, {Decl::Enum, TK::Enum},
                                             {Decl::Alias, TK::Alias},
                                             {Decl::Protocol, TK::Dynamic}};
  if (d == tc.atomicDecl)
    if (Type *e = tc.strip(as[0]); e->k != TK::Int && e->k != TK::Bool && e->k != TK::Infer && !(e->k == TK::Ptr && e->own == Own::Raw && !tc.isFat(e))) {
      diag.error(loc, "E0803", "there is no atomic " + tc.str(as[0])).help("use an integer, bool or @raw pointer, or protect the value with a Mutex");
      return tc.error;
    }
  Type *t = tc.nominal(k.at(d->kind), d, m, std::move(as));
  // RFC-0003 §10 makes aliases strong. That only makes sense for scalars:
  // `type CopyFn = fn(...)` and similar names are used interchangeably with
  // their definition throughout the RFCs.
  if (t->k == TK::Alias) {
    Type *b = tc.complete(t)->base;
    if (!b) { // still being resolved
      diag.error(loc, "E0351", "type '" + d->name + "' is defined in terms of itself").help("use a struct");
      return tc.error;
    }
    if (m->isLegacy || (b->k != TK::Int && b->k != TK::Float && b->k != TK::Bool)) // C's typedefs are weak
      return b;
  }
  return t;
}

bool Program::waits(const Expr &e, const GenericEnv &env) {
  if (e.kind == Expr::Path && e.path.size() == 1)
    if (Type *n = env.findType(e.path[0].name); n && tc.shallow(n)->k == TK::Infer)
      return true;
  for (auto *x : {e.a.get(), e.b.get(), e.c.get()})
    if (x && waits(*x, env))
      return true;
  return std::any_of(e.args.begin(), e.args.end(), [&](const Arg &a) { return waits(*a.value, env); });
}

Type *Program::resolveType(const TypeExpr &t, const TypeScope &s) {
  auto own = [&](Type *p) {
    const Quals &q = t.quals;
    Own o = Own::Raw;
    bool mut = q.mut;
    if (s.mod->isLegacy)
      o = Own::Raw;
    else if (q.owned)
      o = Own::Owned;
    else if (q.borrowed)
      o = Own::Borrowed;
    else if (q.raw)
      o = Own::Raw;
    else
      switch (s.def) {
      case PtrDefault::Raw: o = Own::Raw; break;
      case PtrDefault::Borrowed: o = Own::Borrowed; break;
      case PtrDefault::Owned: o = Own::Owned; break;
      case PtrDefault::Local: o = Own::Unspec; break;
      case PtrDefault::Required:
        diag.error(t.loc, "E0410", "this pointer must declare its ownership")
            .help("add @owned, @borrowed or @raw");
        return tc.error;
      }
    if (p->k == TK::Slice)
      return tc.slice(p->elem, o, mut);
    return tc.ptr(p->elem, o, mut, q.nullable);
  };
  switch (t.kind) {
  case TypeExpr::Unit: return tc.voidT;
  case TypeExpr::Ptr: {
    Type *e = resolveType(*t.elem, s);
    return e->k == TK::Error ? e : own(tc.ptr(e, Own::Raw, false, true));
  }
  case TypeExpr::Slice: {
    Type *e = resolveType(*t.elem, s);
    return e->k == TK::Error ? e : own(tc.slice(e, Own::Raw, false));
  }
  case TypeExpr::Array: {
    Type *e = resolveType(*t.elem, s);
    Value v;
    if (t.expr->kind == Expr::Path && t.expr->path.size() == 1 && s.env)
      if (Type *n = s.env->findType(t.expr->path[0].name); n && (tc.shallow(n)->k == TK::Infer || tc.shallow(n)->k == TK::Error))
        return e->k == TK::Error ? e : tc.array(e, n);
    if (s.env && waits(*t.expr, *s.env)) // as in `T[N + 1]`; the call checks it once N is known
      return e->k == TK::Error ? e : tc.array(e, tc.infer());
    if (!eval(*t.expr, tc.usize, s.mod, s.env ? *s.env : GenericEnv(), v))
      return tc.error;
    if (e->k == TK::Void) {
      diag.error(t.loc, "E0311", "array elements cannot have type void");
      return tc.error;
    }
    return e->k == TK::Error ? e : tc.array(e, (uint64_t)v.i);
  }
  case TypeExpr::Fn: case TypeExpr::Closure: {
    TypeScope ps = s, rs = s;
    ps.def = PtrDefault::Borrowed;
    rs.def = PtrDefault::Owned;
    std::vector<Type *> ps2;
    for (auto &a : t.args)
      ps2.push_back(resolveType(*a, ps));
    Type *ret = t.elem ? resolveType(*t.elem, rs) : tc.voidT;
    const Quals &q = t.quals;
    bool isClosure = t.kind == TypeExpr::Closure;
    if (q.any() && (!isClosure || q.raw || q.nullable || (q.borrowed && !q.mut))) {
      diag.error(t.loc, "E0411", "this qualifier needs a pointer type, but '" +
                                     std::string(isClosure ? "closure(...)" : "fn(...)") + "' is a value")
          .help(isClosure ? "a closure type may be '@mut', '@owned' or '@move'" : "remove the qualifier");
      return tc.error;
    }
    if (!isClosure)
      return tc.fn(std::move(ps2), ret);
    return tc.closure(std::move(ps2), ret, q.owned ? ClosureKind::Owned : q.move ? ClosureKind::Once
                                           : q.mut ? ClosureKind::Mut : ClosureKind::Shared);
  }
  case TypeExpr::Computed: {
    Value v;
    if (!eval(*t.expr, tc.meta, s.mod, s.env ? *s.env : GenericEnv(), v))
      return tc.error;
    return v.type;
  }
  case TypeExpr::Number: {
    Value v;
    if (!eval(*t.expr, tc.usize, s.mod, s.env ? *s.env : GenericEnv(), v))
      return tc.error;
    return tc.number((uint64_t)v.i);
  }
  case TypeExpr::Path: break;
  }

  const std::string &n = t.path[0];
  Type *r = nullptr;
  if (t.path.size() == 1) {
    if (n == "array" && t.args.size() == 1) {
      Type *e = resolveType(*t.args[0], s);
      return e->k == TK::Error ? e : own(tc.slice(e, Own::Raw, false));
    }
    if (s.env)
      r = n == "Self" && s.env->self ? s.env->self : s.env->findType(n);
    if (!r && s.env && s.numbers)
      if (auto *c = s.env->findConst(n); c && tc.strip(c->second) == tc.usize && t.args.empty())
        return tc.number((uint64_t)c->first.i);
    if (r && tc.shallow(r)->k == TK::Number && !s.numbers) {
      diag.error(t.loc, "E0313", "'" + n + "' is a number, not a type");
      return tc.error;
    }
    if (!r)
      r = tc.prim(n);
    if (r && !t.args.empty()) {
      diag.error(t.loc, "E0310", "'" + n + "' does not take generic arguments");
      return tc.error;
    }
  }
  if (!r) {
    Module *m = nullptr;
    Decl *d = nullptr;
    if (t.path.size() == 1) {
      d = lookup(s.mod, n, m, t.loc);
    } else {
      std::vector<PathSeg> segs;
      for (auto &p : t.path)
        segs.push_back({p, {}});
      size_t used = 0;
      m = findImport(s.mod, segs, used);
      if (m && used == segs.size() - 1)
        d = lookupIn(m, s.mod, t.path.back(), t.loc);
      if (d)
        m = owner_.at(d);
    }
    std::string full;
    for (auto &p : t.path)
      full += (full.empty() ? "" : "::") + p;
    if (!d && s.numbers && std::islower((unsigned char)full[0])) {
      diag.error(t.loc, "E0312", "'" + full + "' is neither a type nor a constant").help("a generic number has to be known at compile time");
      return tc.error;
    }
    if (!d) {
      explainMissing(diag.error(t.loc, "E0312", "unknown type '" + full + "'"), m ? m : s.mod, t.path.back());
      return tc.error;
    }
    if (s.numbers && d->kind == Decl::Const && t.args.empty()) {
      auto c = constant(d, m);
      if (tc.strip(c.second) == tc.usize && c.first.k == Value::Int)
        return tc.number((uint64_t)c.first.i);
      if (c.second->k != TK::Error)
        diag.error(t.loc, "E0304", "a generic number has type usize, but '" + full + "' has type " + tc.str(c.second));
      return tc.error;
    }
    if (d->kind != Decl::Struct && d->kind != Decl::Union && d->kind != Decl::RawUnion && d->kind != Decl::Enum &&
        d->kind != Decl::Alias && !(d->kind == Decl::Protocol && d->attr("dynamic"))) {
      auto &x = diag.error(t.loc, "E0313", "'" + full + "' is not a type");
      if (d->kind == Decl::Protocol)
        x.help("use it as a bound, as in '<T: " + full + ">', or declare it '@dynamic protocol' to point to any type that implements it");
      return tc.error;
    }
    r = nominalType(d, m, t.args, s, t.loc);
  }
  if (r->isPtrLike() && t.quals.any())
    return own(r);
  // `@owned File f`: a value already owns its contents, so @owned adds nothing.
  if ((t.quals.borrowed || t.quals.raw || t.quals.nullable) && r->k != TK::Error && r->k != TK::String) {
    diag.error(t.loc, "E0411", "this qualifier needs a pointer type, but '" + tc.str(r) + "' is a value");
    return tc.error;
  }
  return r;
}

bool Program::containsByValue(Type *in, Type *what, std::set<Type *> &seen) {
  in = tc.shallow(in);
  while (in->k == TK::Array)
    in = tc.shallow(in->elem);
  if (in == what)
    return true;
  if (!in->isNominal() || !seen.insert(in).second)
    return false;
  if (!in->completing)
    tc.complete(in);
  for (auto &f : in->fields)
    if (containsByValue(f.type, what, seen))
      return true;
  for (auto &v : in->variants)
    for (auto *p : v.payload)
      if (containsByValue(p, what, seen))
        return true;
  return false;
}

void Program::completeType(Type *t) {
  Decl *d = t->decl;
  struct Depth {
    int &n;
    ~Depth() { n--; }
  } depth{++completing_};
  if (completing_ > 64) {
    diag.error(d->nameLoc, "E0317", "'" + d->name + "' contains an endless series of larger types");
    t->base = tc.error; // for aliases
    return;
  }
  GenericEnv env;
  for (size_t i = 0; i < d->generics.size(); i++)
    env.types.push_back({d->generics[i].name, t->args[i]});
  env.self = t;
  TypeScope s{t->mod, &env, PtrDefault::Required, false};
  std::set<std::string> names;
  for (auto &f : d->fields)
    if (!names.insert(f.name).second)
      diag.error(f.loc, "E0608", "'" + f.name + "' is defined twice in '" + d->name + "'");
  switch (t->k) {
  case TK::Alias:
    s.def = PtrDefault::Raw;
    t->base = resolveType(*d->type, s);
    return;
  case TK::Enum: {
    if (d->type) {
      t->base = resolveType(*d->type, s);
      if (t->base->k != TK::Int) {
        diag.error(d->type->loc, "E0314", "an enum must be based on an integer type");
        t->base = tc.i32;
      }
    } else {
      t->base = tc.i32;
    }
    __int128 next = 0, max = ((__int128)1 << (t->base->bits - t->base->isSigned)) - 1;
    std::map<std::string, std::string> used;
    for (auto &f : d->fields) {
      Value v;
      if (f.value && eval(*f.value, t->base, t->mod, env, v))
        next = v.i;
      if (next > max)
        diag.error(f.loc, "E0315", "value of '" + f.name + "' does not fit in " + tc.str(t->base));
      auto [it, fresh] = used.insert({Value::integer(next).key(), f.name});
      if (!fresh)
        diag.error(f.loc, "E0316", "'" + f.name + "' has the same value as '" + it->second + "'");
      t->variants.push_back({f.name, {}, next++});
    }
    return;
  }
  case TK::Union:
    for (auto &f : d->fields) {
      VariantT v{f.name, {}, (__int128)t->variants.size()};
      for (auto &p : f.payload)
        if (v.payload.push_back(resolveType(*p, s)); !checkComplete(v.payload.back(), p->loc))
          v.payload.back() = tc.error;
      t->variants.push_back(std::move(v));
    }
    break;
  default:
    for (auto &f : d->fields) {
      Type *ft = resolveType(*f.type, s);
      if (!checkComplete(ft, f.type->loc))
        ft = tc.error;
      if (t->k == TK::RawUnion && !t->mod->isPrelude && ft->k != TK::Error && tc.needsFree(ft))
        diag.error(f.loc, "E0412", "raw union fields cannot be @owned")
            .help("use a tagged union, so that the compiler knows which field is live");
      t->fields.push_back({f.name, ft, f.isConst, f.isPrivate});
    }
  }
  std::set<Type *> seen;
  bool rec = false;
  for (auto &f : t->fields)
    rec = rec || containsByValue(f.type, t, seen);
  for (auto &v : t->variants)
    for (auto *p : v.payload)
      rec = rec || containsByValue(p, t, seen);
  if (rec) {
    diag.error(d->nameLoc, "E0317", "'" + d->name + "' contains itself by value")
        .help("store a pointer, such as '@owned " + d->name + "*?'");
    t->fields.clear();
    t->variants.clear();
  }
}

// --- functions ---

Signature Program::signature(const FnRef &f) {
  Signature s;
  for (auto &p : f.decl->params) {
    TypeScope ts{f.mod, &f.env, PtrDefault::Borrowed, false};
    s.params.push_back(resolveType(*p.type, ts));
  }
  TypeScope ts{f.mod, &f.env, PtrDefault::Owned, false};
  s.ret = f.decl->type ? resolveType(*f.decl->type, ts) : tc.voidT;
  return s;
}

FnRef Program::genericRef(Decl *d, Module *m) {
  FnRef r;
  r.decl = d;
  r.mod = m;
  for (auto &g : d->generics)
    r.env.types.push_back({g.name, tc.infer()});
  return r;
}

bool Program::findMethod(Type *recv, const std::string &name, FnRef &out) {
  recv = tc.shallow(recv);
  unmet_.clear();
  if (recv->k == TK::Dynamic)
    for (auto &x : recv->decl->members)
      if (x->name == name) {
        out = {x.get(), recv->mod, recv->decl, {}};
        out.env.self = recv;
        return true;
      }
  for (auto &[m, impl] : impls_) {
    Decl *fn = nullptr;
    for (auto &x : impl->members)
      if (x->name == name)
        fn = x.get();
    if (!fn)
      continue;
    GenericEnv env;
    for (auto &g : impl->generics)
      env.types.push_back({g.name, tc.infer()});
    Type *target = resolveType(*impl->type, {m, &env, PtrDefault::Raw, false});
    size_t mark = tc.mark();
    if (target->k == TK::Error || !tc.unify(target, recv))
      continue;
    bool ok = true;
    for (auto &g : impl->generics)
      for (auto &b : g.bounds)
        if (ok && !tc.hasInfer(env.findType(g.name)) && !implements(env.findType(g.name), b, m)) {
          ok = false;
          unmet_ = "'" + name + "' needs " + g.name + " to implement '" + b + "', which " + tc.str(env.findType(g.name)) + " does not";
        }
    if (!ok) {
      tc.rollback(mark);
      continue;
    }
    unmet_.clear();
    env.self = recv;
    out = {fn, m, impl, std::move(env)};
    for (auto &g : fn->generics)
      out.env.types.push_back({g.name, tc.infer()});
    return true;
  }
  return false;
}

bool Program::implements(Type *t, const std::string &protocol, Module *from) {
  t = tc.shallow(t);
  if (t->k == TK::Error)
    return true;
  if (protocol == "Numeric")
    return tc.strip(t)->k == TK::Int || tc.strip(t)->k == TK::Float;
  if (protocol == "Copy")
    return tc.isCopy(t);
  Module *pm = nullptr;
  Decl *p = lookup(from, protocol, pm, {});
  return p && implements(t, p);
}

bool Program::implements(Type *t, Decl *p, FnRef *out) {
  t = tc.shallow(t);
  if (t->k == TK::Dynamic && t->decl == p)
    return true;
  for (auto &[m, impl] : impls_) {
    Module *im = nullptr;
    if (impl->protocol.empty() || lookup(m, impl->protocol, im, impl->loc) != p)
      continue;
    GenericEnv env;
    for (auto &g : impl->generics)
      env.types.push_back({g.name, tc.infer()});
    Type *target = resolveType(*impl->type, {m, &env, PtrDefault::Raw, false});
    size_t mark = tc.mark();
    bool ok = target->k != TK::Error && tc.unify(target, t);
    for (auto &g : impl->generics)
      for (auto &b : g.bounds)
        ok = ok && (tc.hasInfer(env.findType(g.name)) || implements(env.findType(g.name), b, m));
    if (ok && out) {
      for (auto &x : env.types)
        x.second = tc.resolve(x.second);
      env.self = t;
      *out = {nullptr, m, impl, env};
    }
    tc.rollback(mark);
    if (ok)
      return true;
  }
  return false;
}

bool Program::checkBounds(const std::vector<GenericParam> &gs, const GenericEnv &env, Module *m, Loc loc) {
  bool ok = true;
  for (auto &g : gs)
    if (Type *t = env.findType(g.name); t && !rightKind(g, tc.shallow(t), loc))
      ok = false;
  for (auto &g : gs)
    for (auto &b : g.bounds) {
      Type *t = env.findType(g.name);
      if (t && tc.shallow(t)->k != TK::Number && !implements(t, b, m)) {
        ok = false;
        diag.error(loc, "E0502", "type '" + tc.str(t) + "' does not implement protocol '" + b + "'")
            .note(g.loc, "required by this bound");
      }
    }
  return ok;
}

FnInst *Program::instance(const FnRef &f) {
  std::string key = std::to_string((uintptr_t)f.decl);
  for (auto &t : f.env.types)
    key += "," + std::to_string((uintptr_t)t.second);
  for (auto &c : f.env.consts)
    key += "," + c.second.first.key();
  if (f.env.self)
    key += "@" + std::to_string((uintptr_t)f.env.self);
  auto &slot = instMap_[key];
  if (slot)
    return slot;
  auto inst = std::make_unique<FnInst>();
  slot = inst.get();
  inst->decl = f.decl;
  inst->mod = f.mod;
  inst->impl = f.impl;
  inst->env = f.env;
  Signature sig = signature(f);
  for (size_t i = 0; i < sig.params.size(); i++)
    if (!f.decl->params[i].isComptime)
      inst->params.push_back(sig.params[i]);
  inst->ret = sig.ret;

  std::string generic, link;
  size_t implN = f.impl ? f.impl->generics.size() : 0;
  for (size_t i = implN; i < f.env.types.size(); i++) {
    generic += (generic.empty() ? "" : ", ") + tc.str(f.env.types[i].second);
    link += "_" + tc.mangle(f.env.types[i].second);
  }
  for (auto &c : f.env.consts) {
    generic += (generic.empty() ? "" : ", ") + c.second.first.key();
    for (char ch : "_" + c.second.first.key())
      if (ch)
        link += isalnum((unsigned char)ch) ? ch : '_';
  }
  std::string mod = f.mod->isPrelude ? "" : f.mod->name;
  std::string self = f.env.self ? tc.str(f.env.self) + "::" : "";
  inst->name = (mod.empty() ? "" : mod + "::") + self + f.decl->name + (generic.empty() ? "" : "<" + generic + ">");
  if (f.decl->isExtern) {
    inst->linkName = f.decl->name;
    if (auto *a = f.decl->attr("link_name"))
      if (!a->args.empty() && a->args[0].value->kind == Expr::Str)
        inst->linkName = a->args[0].value->str;
  } else {
    // RFC-0006: exported symbols are `<module>_<name>`. Internal ones use dots,
    // which cannot collide with C symbols.
    std::string sep = f.decl->exported && !f.mod->isPrelude ? "_" : ".";
    std::string m = f.mod->isPrelude ? "core" : f.mod->name;
    std::replace(m.begin(), m.end(), '.', sep[0]);
    if (m.empty() && sep == ".")
      m = "main";
    inst->linkName = (m.empty() ? "" : m + sep) + (f.env.self ? tc.mangle(f.env.self) + (sep == "." ? "::" : sep) : "") +
                     (sep == "." && f.impl && !f.impl->protocol.empty() ? f.impl->protocol + "::" : "") + f.decl->name + link;
  }
  if (inst->linkName == "main") // the name of the generated entry point
    inst->linkName = "main.main";
  if (f.decl->exported && !f.mod->isPrelude && !f.decl->isExtern) {
    static const std::set<std::string> kRuntime = {"abort", "atoi", "calloc", "dprintf", "fflush", "free",
                                                   "memcmp", "memcpy", "memset", "malloc", "aligned_alloc", "printf", "realloc", "write",
                                                   "pthread_create", "pthread_join", "pthread_detach", "pthread_exit",
                                                   "sched_yield", "syscall", "usleep"};
    if (kRuntime.count(inst->linkName) && !opts.freestanding)
      diag.error(f.decl->nameLoc, "E0610", "exporting '" + inst->linkName + "' would replace a C function that the compiler relies on")
          .help("give the file a 'module' name");
    auto [it, fresh] = exports_.insert({inst->linkName, f.decl});
    if (!fresh && it->second != f.decl)
      diag.error(f.decl->nameLoc, "E0610", "the symbol '" + inst->linkName + "' is exported twice").note(it->second->nameLoc, "also here");
  }
  FnInst *made = slot;
  insts_.push_back(std::move(inst));
  if (f.mod->isPrelude && f.decl->name == "start" && !panicHook_) { // from now on there are threads
    panicHook_ = instance({prelude_->symbols.at("thread_panic"), prelude_, nullptr, {}});
  }
  return made;
}

FnInst *Program::closureInst(const FnInst &in, Decl *fn, const GenericEnv &env) {
  auto d = std::make_unique<Decl>();
  d->kind = Decl::Struct;
  d->loc = d->nameLoc = fn->loc;
  d->name = "captures";
  auto f = std::make_unique<FnInst>();
  f->decl = fn;
  f->mod = in.mod;
  f->env = env;
  f->name = in.name + "::closure";
  f->linkName = (in.linkName.empty() ? "comptime" : in.linkName) + ".closure" + std::to_string(captureDecls_.size());
  f->generation = in.generation;
  f->lowered = true;
  f->captures = tc.nominal(TK::Struct, d.get(), in.mod, {});
  f->captures->completed = true;
  captureDecls_.push_back(std::move(d));
  insts_.push_back(std::move(f));
  return insts_.back().get();
}

FnInst *Program::forwarder(Type *to, Type *from) {
  using namespace mir;
  auto &slot = forwarders_[{to, from}];
  if (slot)
    return slot;
  static Decl decl = [] {
    Decl d;
    d.kind = Decl::Fn;
    d.name = "forward";
    d.body = std::make_unique<Stmt>();
    d.body->kind = Stmt::Block;
    return d;
  }();
  FnInst in;
  in.mod = prelude_;
  in.linkName = "core";
  FnInst *f = closureInst(in, &decl, {});
  f->checked = true; // correct by construction
  f->captures->fields.push_back({"target", from, false, false});
  f->params = to->args;
  Type *env = tc.ptr(f->captures, Own::Borrowed, false, false);
  f->ret = to->elem;
  f->body.locals.push_back({"", f->ret, {}});
  for (auto *p : to->args)
    f->body.locals.push_back({"", p, {}});
  f->params.push_back(env);
  f->body.locals.push_back({"", env, {}});
  f->body.params = f->params.size();
  Inst i{};
  i.k = Inst::Call;
  i.callee.k = from->k == TK::Fn ? Callee::Pointer : Callee::Closure;
  i.callee.ptr.k = Operand::Copy;
  i.callee.ptr.place.local = f->params.size();
  i.callee.ptr.place = i.callee.ptr.place.with(Proj::Deref).with(Proj::Field, 0);
  i.callee.ptr.ty = from;
  for (size_t n = 0; n < to->args.size(); n++) {
    Operand o;
    o.k = Operand::Copy;
    o.place.local = n + 1;
    o.ty = to->args[n];
    i.args.push_back(o);
  }
  i.dest.local = 0;
  f->body.blocks.emplace_back();
  f->body.blocks[0].stmts.push_back(std::move(i));
  f->body.blocks[0].term.k = Term::Return;
  return slot = f;
}

bool Program::analyze(FnInst &f) {
  if (!f.checked && !f.failed && f.decl->body) {
    f.checked = true;
    unsigned before = diag.errors();
    checkOwnership(*this, f);
    checkBorrows(*this, f);
    f.failed = diag.errors() != before;
  }
  return !f.failed;
}

bool Program::lower(FnInst *f) {
  if (f->lowered || f->lowering)
    return !f->failed;
  f->lowering = true;
  if (isDynamic(*f)) { // calls find the function of the type
    f->checked = true;
  } else if (f->decl->body) {
    unsigned before = diag.errors();
    lowerFunction(*this, *f);
    f->failed = diag.errors() != before;
    // What a library function refuses is the fault of the code that uses it.
    FnInst *at = f;
    while (at->mod->isPrelude && at->user && at->user->mod->isPrelude)
      at = at->user;
    if (f->failed && at->mod->isPrelude && at->user)
      diag.last().moveTo(at->usedAt, "checked here");
  } else if (!f->decl->isExtern && !f->mod->isPrelude && !f->mod->isInterface) { // the compiler implements some library functions
    diag.error(f->decl->loc, "E0703", "function '" + f->decl->name + "' has no body")
        .help("functions defined elsewhere are declared 'extern fn'");
    f->failed = true;
  }
  f->lowering = false;
  f->lowered = true;
  return !f->failed;
}

// --- constants and compile-time evaluation ---

std::pair<Value, Type *> Program::constant(Decl *d, Module *m) {
  auto it = consts_.find(d);
  if (it != consts_.end())
    return it->second;
  std::pair<Value, Type *> r{{}, tc.error};
  if (!constActive_.insert(d).second) {
    diag.error(d->nameLoc, "E1605", "'" + d->name + "' is defined in terms of itself");
    return r;
  }
  Type *t = resolveType(*d->type, {m, nullptr, PtrDefault::Borrowed, false});
  auto def = opts.defines.find(d->name);
  if (t->k == TK::Error) {
  } else if (d->isComptime && def != opts.defines.end()) { // -D NAME=value
    const std::string &s = def->second;
    Type *b = tc.strip(t);
    bool ok = true;
    if (b->k == TK::Bool && (s == "true" || s == "false")) {
      r.first = Value::integer(s == "true");
    } else if (b->k == TK::Int) {
      char *end = nullptr;
      errno = 0;
      bool neg = s[0] == '-';
      unsigned long long v = strtoull(s.c_str() + neg, &end, 0);
      r.first = Value::integer(neg ? -(__int128)v : (__int128)v);
      __int128 hi = ((__int128)1 << (b->bits - b->isSigned)) - 1, lo = b->isSigned ? -hi - 1 : 0;
      ok = isdigit((unsigned char)s[neg]) && *end == 0 && errno != ERANGE && r.first.i >= lo && r.first.i <= hi;
    } else if (b->k == TK::String) {
      r.first = Value::str(s);
    } else if (b->k == TK::Enum) {
      ok = false;
      for (auto &v : tc.complete(b)->variants)
        if (v.name == s)
          r.first = Value::integer(v.value), ok = true;
    } else {
      ok = false;
    }
    if (!ok)
      diag.error(d->nameLoc, "E1606", "cannot set '" + d->name + "' of type " + tc.str(t) + " to '" + s + "'");
    r.second = ok ? t : tc.error;
  } else if (!d->value) {
    diag.error(d->nameLoc, "E1607", "'" + d->name + "' needs a value");
  } else if (eval(*d->value, t, m, {}, r.first)) {
    r.second = t;
  }
  constActive_.erase(d);
  return consts_[d] = r;
}

std::unique_ptr<FnInst> Program::synthetic(Module *m, const GenericEnv &env, Type *ret) {
  static Decl anon = [] {
    Decl d;
    d.kind = Decl::Fn;
    d.name = "comptime";
    d.isComptime = true;
    return d;
  }();
  auto f = std::make_unique<FnInst>();
  f->decl = &anon;
  f->mod = m;
  f->env = env;
  f->name = "comptime";
  f->ret = ret;
  return f;
}

bool Program::runSynthetic(FnInst &f, Value &out) {
  unsigned before = diag.errors();
  checkOwnership(*this, f);
  checkBorrows(*this, f);
  return diag.errors() == before && interpret(*this, f, out);
}

bool Program::eval(const Expr &e, Type *want, Module *m, const GenericEnv &env, Value &out, Type **ty,
                   const std::set<std::string> *hidden) {
  if (e.kind == Expr::Int && want && tc.strip(want)->k == TK::Int && e.op.empty() && !ty) { // common case
    if (tc.strip(want)->bits == 64 && !tc.strip(want)->isSigned) {
      out = Value::integer(e.ival);
      return true;
    }
  }
  if (evalDepth_ > 200) {
    diag.error(e.loc, "E1605", "this constant is defined in terms of itself");
    return false;
  }
  evalDepth_++;
  unsigned before = diag.errors();
  auto f = synthetic(m, env, want ? want : tc.infer());
  lowerExprBody(*this, *f, e, want, hidden);
  bool ok = diag.errors() == before && runSynthetic(*f, out);
  if (ty)
    *ty = tc.resolve(f->ret);
  evalDepth_--;
  std::function<bool(const Value &)> escapes = [&](const Value &v) {
    return v.k == Value::Ref || (v.k == Value::Agg && v.fn) || std::any_of(v.elems.begin(), v.elems.end(), escapes);
  };
  if (ok && escapes(out)) {
    diag.error(e.loc, "E1608", "a compile-time value cannot point to compile-time storage or be a closure with captures");
    ok = false;
  }
  return ok;
}

bool Program::evalBlock(const Stmt &s, Module *m, const GenericEnv &env, const std::set<std::string> *hidden) {
  unsigned before = diag.errors();
  auto f = synthetic(m, env, tc.voidT);
  lowerBlockBody(*this, *f, s, hidden);
  Value v;
  return diag.errors() == before && runSynthetic(*f, v);
}

bool Program::evalStep(const std::string &name, Type *t, Value &v, const Expr &step, Module *m,
                       const GenericEnv &env) {
  unsigned before = diag.errors();
  auto f = synthetic(m, env, t);
  lowerStepBody(*this, *f, name, t, v, step);
  return diag.errors() == before && runSynthetic(*f, v);
}

// --- whole-program checks ---

static bool mentionsSelf(const TypeExpr &t) {
  if (t.kind == TypeExpr::Path && t.path.size() == 1 && t.path[0] == "Self")
    return true;
  return (t.elem && mentionsSelf(*t.elem)) || std::any_of(t.args.begin(), t.args.end(), [](auto &a) { return mentionsSelf(*a); });
}

// A call through a pointer has to work without knowing the type behind it.
void Program::checkDynamic(Decl *d) {
  auto bad = [&](Loc l, const std::string &m, const std::string &help) {
    diag.error(l, "E0508", m).help(help);
  };
  if (!d->generics.empty())
    bad(d->nameLoc, "a @dynamic protocol cannot have generic parameters", "declare one protocol per type");
  for (auto &f : d->members) {
    std::string n = "'" + f->name + "' of a @dynamic protocol ";
    if (!f->generics.empty())
      bad(f->nameLoc, n + "cannot be generic", "each type argument would need an entry of its own in the table of functions");
    if (f->params.empty() || f->params[0].name != "self" || f->params[0].type->kind != TypeExpr::Ptr ||
        f->params[0].type->quals.nullable || !mentionsSelf(*f->params[0].type->elem) ||
        f->params[0].type->elem->kind != TypeExpr::Path) {
      bad(f->nameLoc, n + "must take a pointer to 'self' first", "declare it '@borrowed Self* self', or @mut or @owned");
      continue;
    }
    for (size_t i = 1; i < f->params.size(); i++) {
      if (f->params[i].isComptime)
        bad(f->params[i].loc, n + "cannot have comptime parameters", "pass the value at run time");
      if (mentionsSelf(*f->params[i].type))
        bad(f->params[i].loc, n + "can only use 'Self' for its receiver", "the caller does not know which type 'Self' is");
    }
    if (f->type && mentionsSelf(*f->type))
      bad(f->nameLoc, n + "cannot return 'Self'", "the caller does not know which type 'Self' is");
  }
}

void Program::checkImpl(Module *m, Decl *d) {
  GenericEnv env;
  for (auto &g : d->generics)
    env.types.push_back({g.name, tc.infer()});
  Type *self = resolveType(*d->type, {m, &env, PtrDefault::Raw, false});
  if (self->k == TK::Error)
    return;
  env.self = self;
  if (d->protocol.empty()) {
    if (self->decl && self->mod != m)
      diag.error(d->type->loc, "E0503", "methods for '" + tc.str(self) + "' must be defined in its own module");
    return;
  }
  Module *pm = nullptr;
  Decl *p = lookup(m, d->protocol, pm, d->loc);
  if (!p || p->kind != Decl::Protocol) {
    diag.error(d->loc, "E0504", "'" + d->protocol + "' is not a protocol");
    return;
  }
  if (self->k == TK::Dynamic && self->decl == p)
    diag.error(d->loc, "E0507", "'" + p->name + "' is already implemented for '" + tc.str(self) + "'")
        .help("a call through a pointer uses the implementation of the type behind it");
  for (auto &[om, other] : impls_) {
    if (other == d)
      break;
    Module *im = nullptr;
    if (other->protocol.empty() || lookup(om, other->protocol, im, other->loc) != p)
      continue;
    GenericEnv oe;
    for (auto &g : other->generics)
      oe.types.push_back({g.name, tc.infer()});
    Type *t = resolveType(*other->type, {om, &oe, PtrDefault::Raw, false});
    size_t mark = tc.mark();
    bool same = tc.unify(t, self);
    tc.rollback(mark);
    if (same)
      diag.error(d->loc, "E0507", "'" + p->name + "' is already implemented for '" + tc.str(self) + "'")
          .note(other->loc, "other implementation");
  }
  auto find = [](Decl *in, const std::string &n) -> Decl * {
    for (auto &x : in->members)
      if (x->name == n)
        return x.get();
    return nullptr;
  };
  for (auto &want : p->members) {
    if (want->name == kRelease)
      continue;
    Decl *have = find(d, want->name);
    if (!have) {
      diag.error(d->loc, "E0501", "type '" + tc.str(self) + "' does not fully implement protocol '" + p->name + "'")
          .note(want->loc, "missing implementation of this function");
      continue;
    }
    // Compare signatures with method generics identified by position.
    FnRef a{want.get(), pm, nullptr, env}, b{have, m, d, env};
    bool same = want->generics.size() == have->generics.size() && want->params.size() == have->params.size();
    for (size_t i = 0; same && i < want->generics.size(); i++) {
      Type *v = tc.infer();
      a.env.types.push_back({want->generics[i].name, v});
      b.env.types.push_back({have->generics[i].name, v});
    }
    if (same) {
      Signature sa = signature(a), sb = signature(b);
      same = sa.params == sb.params && sa.ret == sb.ret;
      for (size_t i = 0; same && i < want->params.size(); i++)
        same = want->params[i].label == have->params[i].label && want->params[i].isComptime == have->params[i].isComptime;
    }
    if (!same)
      diag.error(have->loc, "E0505", "'" + have->name + "' does not match its declaration in protocol '" + p->name + "'")
          .note(want->loc, "declared here");
    else if (want->isUnsafe != have->isUnsafe) // a caller only sees the protocol, and an implementer has to know the contract
      diag.error(have->loc, "E0505", "'" + have->name + "' is " + (have->isUnsafe ? "unsafe" : "safe") + " here but " +
                                         (have->isUnsafe ? "safe" : "unsafe") + " in protocol '" + p->name + "'")
          .note(want->loc, "declared here");
    else if (have->isComptime && p->attr("dynamic"))
      diag.error(have->loc, "E0505", "'" + have->name + "' is called at run time through '" + p->name + "', so it cannot be comptime")
          .note(want->loc, "declared here");
  }
  for (auto &x : d->members)
    if (!find(p, x->name))
      diag.error(x->loc, "E0506", "protocol '" + p->name + "' has no function '" + x->name + "'");
}

void Program::checkDecl(Module *m, Decl *d) {
  if (m->isLegacy) // looked at when used
    return;
  static const std::set<std::string> known = {"packed", "aligned",   "deprecated", "test",   "wrap",
                                              "saturate", "link_name", "dynamic",    "inline", "noinline"};
  for (auto &a : d->attrs)
    if (!known.count(a.name))
      diag.warn(a.loc, "W0102", "unknown attribute '@" + a.name + "' has no effect");
  for (auto &g : d->generics)
    for (auto &b : g.bounds) {
      Module *o;
      Decl *p = b == "Numeric" || b == "Copy" ? d : lookup(m, b, o, g.loc);
      if (!p || (p != d && p->kind != Decl::Protocol))
        diag.error(g.loc, "E0504", "'" + b + "' is not a protocol");
    }
  switch (d->kind) {
  case Decl::Struct: case Decl::Union: case Decl::RawUnion: case Decl::Enum: case Decl::Alias:
    if (d->kind == Decl::Enum && !d->type)
      diag.warn(d->nameLoc, "W0301", "enum '" + d->name + "' does not specify its underlying type; using i32")
          .help("RFC-0003 §8 requires one: 'enum " + d->name + " : u8 { ... }'");
    if (auto *a = d->attr("aligned"); a && !TypeCtx::alignment(*a))
      diag.error(a->loc, "E0356", "@aligned needs a power of two, at most 65536");
    if (d->generics.empty()) {
      Type *t = nominalType(d, m, {}, {m, nullptr, PtrDefault::Raw, false}, d->loc);
      if (t->isNominal())
        tc.complete(t);
    }
    break;
  case Decl::Const:
    if (Type *t = constant(d, m).second; tc.hasAtomic(t))
      diag.error(d->nameLoc, "E0803", "a constant cannot hold " + tc.str(t) + ", which threads change in place").help("use 'static'");
    break;
  case Decl::Static: {
    Type *t = resolveType(*d->type, {m, nullptr, PtrDefault::Required, false});
    Value v;
    if (d->isExtern) {
      if (d->value)
        diag.error(d->nameLoc, "E0704", "extern variables cannot have a value");
      else if (checkComplete(t, d->type->loc) && t->k != TK::Error && tc.needsFree(t))
        diag.error(d->nameLoc, "E0704", "extern variables cannot own anything").help("use an @raw pointer");
      break;
    }
    if ((d->threadLocal && !d->value && tc.zeroable(t)) || (m->isInterface && !d->value))
      consts_[d] = {Value(), t}; // all zero
    else if (t->k != TK::Error && !d->value)
      diag.error(d->nameLoc, "E1607", "'" + d->name + "' needs a value");
    else if (t->k != TK::Error && eval(*d->value, t, m, {}, v))
      consts_[d] = {v, t};
    break;
  }
  case Decl::ComptimeBlock:
    evalBlock(*d->body, m, {});
    break;
  case Decl::Init: {
    FnInst *f = instance({d, m, nullptr, {}});
    lower(f);
    f->usedAtRuntime = true;
    inits_.push_back({m, f});
    break;
  }
  case Decl::Fn: {
    if (d->isExtern && d->body)
      diag.error(d->loc, "E0704", "extern functions cannot have a body");
    if (d->variadic && !d->isExtern)
      diag.error(d->loc, "E0705", "only extern functions can take '...'");
    bool generic = !d->generics.empty();
    for (auto &p : d->params)
      generic |= p.isComptime;
    if (generic)
      break;
    FnInst *f = instance({d, m, nullptr, {}});
    if (d->isExtern) {
      std::vector<Type *> all = f->params;
      all.push_back(f->ret);
      for (auto *t : all)
        if (tc.isFat(t))
          diag.error(d->loc, "E0704", "C has no counterpart of " + tc.str(t)).help("pass a pointer to the value itself");
      for (auto *t : all)
        if (auto k = tc.strip(t)->k; k == TK::Array || k == TK::Closure)
          diag.error(d->loc, "E0704", "C cannot pass or return " + tc.str(t) + " by value")
              .help(k == TK::Array ? "pass a pointer, or put the array into a struct" : "pass a 'fn' and a pointer to its data");
    }
    lower(f);
    f->usedAtRuntime = !d->isComptime && !m->isPrelude;
    if (d->name == "main" && !m->isPrelude) {
      Type *r = f->ret;
      bool okRet = r->k == TK::Void || r == tc.i32 ||
                   (r->k == TK::Union && r->decl == resultDecl_ && tc.shallow(r->args[0])->k == TK::Void);
      if (!d->params.empty() || !okRet)
        diag.error(d->loc, "E0706", "'main' must be 'fn main()', 'fn main() -> i32' or 'fn main() -> Result<(), E>'");
      if (main_)
        diag.error(d->loc, "E0608", "'main' is defined in more than one module").note(main_->decl->loc, "also here");
      main_ = f;
    }
    if (d->attr("test")) {
      if (!d->params.empty() || f->ret->k != TK::Void)
        diag.error(d->loc, "E0707", "test functions take no parameters and return nothing");
      tests_.push_back(f);
    }
    break;
  }
  case Decl::Impl: {
    checkImpl(m, d);
    if (!d->generics.empty())
      break;
    Type *self = resolveType(*d->type, {m, nullptr, PtrDefault::Raw, false});
    if (self->k == TK::Error)
      break;
    for (auto &x : d->members) {
      bool generic = !x->generics.empty();
      for (auto &p : x->params)
        generic |= p.isComptime;
      if (generic)
        continue;
      FnRef r{x.get(), m, d, {}};
      r.env.self = self;
      FnInst *f = instance(r);
      lower(f);
      f->usedAtRuntime = !x->isComptime && !m->isPrelude;
    }
    break;
  }
  case Decl::Protocol:
    for (auto &f : d->members)
      if (f->body)
        diag.error(f->nameLoc, "E0508", "the functions of a protocol cannot have a body").help("every type that implements it defines them (RFC-0015 §5.5)");
    if (d->attr("dynamic"))
      checkDynamic(d);
    break;
  case Decl::ComptimeIf:
    break;
  }
}

void Program::check() {
  if (!opts.interfaces.empty() && !opts.freestanding) // some other module may start threads
    panicHook_ = instance({prelude_->symbols.at("thread_panic"), prelude_, nullptr, {}});
  for (auto *m : order_)
    for (size_t i = 0; i < m->ast.decls.size(); i++)
      checkDecl(m, m->ast.decls[i].get());
  // Generic instances are created on demand; lowering one can request more.
  for (size_t i = 0; i < insts_.size(); i++)
    lower(insts_[i].get());
  if (opts.interfaces.empty())
    return;
  // Private functions have a symbol as well if a generic function uses them.
  std::map<std::string, FnInst *> symbols;
  for (auto &f : insts_)
    if (isShared(*f) && !f->decl->exported)
      if (auto [it, fresh] = symbols.insert({f->linkName, f.get()}); !fresh)
        diag.error(f->decl->nameLoc, "E0610", "the symbol '" + f->linkName + "' is defined twice").note(it->second->decl->nameLoc, "also here");
}

bool Program::isShared(const FnInst &f) const {
  return !f.captures && f.env.types.empty() && f.env.consts.empty() && !f.mod->isPrelude && (f.mod->isInterface || f.decl->shared);
}

} // namespace c30
