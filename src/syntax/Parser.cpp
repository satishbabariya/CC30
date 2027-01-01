#include "syntax/Parser.h"
#include <cstring>
#include <functional>
#include <map>
#include <type_traits>
#include <unordered_set>

namespace c30 {
namespace {

struct ParseError {
  Loc loc;
  std::string msg, code, help;
};

const std::unordered_set<std::string> kPrimNames = {"i8",  "i16", "i32",   "i64",   "u8",     "u16", "u32", "u64",
                                                    "f32", "f64", "usize", "isize", "string", "int", "char"};

class Parser {
public:
  Parser(Diag &d, uint32_t file, bool prelude, bool legacy)
      : d_(d), t_(lex(d, file, legacy)), legacy_(legacy), prelude_(prelude) {
    marks_.resize(t_.size());
  }

  ModuleAST run() {
    ModuleAST m;
    while (cur().kind != Tok::End) {
      size_t start = p_;
      try {
        topLevel(m);
      } catch (ParseError &e) {
        report(e);
        noStruct_ = inArm_ = false;
        recover(start);
      }
    }
    return m;
  }
  TokenLayout layout() { return std::move(layout_); }

private:
  TokenLayout layout_; // for the formatter
  std::vector<uint16_t> &marks_ = layout_.marks;
  void mark(size_t i, unsigned m) {
    marks_[i] |= m;
    marked_ = std::max(marked_, i + 1);
  }
  // --- token helpers ---
  const Token &cur(size_t o = 0) const { return t_[std::min(p_ + o, t_.size() - 1)]; }
  bool at(const char *s) const { return cur().is(s); }
  bool atIdent(const char *s) const { return cur().isIdent(s); }
  Loc prevLoc() const { return t_[p_ ? p_ - 1 : 0].loc; }
  bool accept(const char *s) {
    if (!at(s))
      return false;
    p_++;
    return true;
  }
  static std::string describe(const Token &t) {
    switch (t.kind) {
    case Tok::End: return "end of file";
    case Tok::Str: return "string literal";
    case Tok::Char: return "character literal";
    case Tok::Int: case Tok::Float: return "number";
    default: return "'" + t.text + "'";
    }
  }
  [[noreturn]] void fail(Loc l, std::string m, std::string help = "", std::string code = "E0101") {
    throw ParseError{l, std::move(m), std::move(code), std::move(help)};
  }
  void expect(const char *s, const char *where = "") {
    if (accept(s))
      return;
    fail(cur().loc, std::string("expected '") + s + "'" + where + ", found " + describe(cur()));
  }
  [[noreturn]] void noConditional() {
    fail(cur().loc, "there is no '? :' operator; '?' passes on an error", "use 'match cond { true => a, false => b }'");
  }
  // A comma between what has other brackets than (), [] and {}.
  bool innerComma() {
    if (at(","))
      mark(p_, Inner);
    return accept(",");
  }
  // Closes a generic argument list, splitting '>>' when lists nest.
  void expectGt() {
    mark(p_, TightBefore);
    if (at(">>")) {
      splits_.push_back({p_, t_[p_]});
      t_[p_].text = ">";
      t_[p_].loc.begin++;
      return;
    }
    expect(">");
  }
  std::string ident(const char *what) {
    if (cur().kind != Tok::Ident)
      fail(cur().loc, std::string("expected ") + what + ", found " + describe(cur()));
    return t_[p_++].text;
  }
  // Bounds the recursion of the parser and of everything that walks its trees.
  struct Nest {
    Parser &p;
    Nest(Parser &q) : p(q) {
      if (p.depth_ >= 256)
        p.fail(p.cur().loc, "this is nested too deeply");
      p.depth_++;
    }
    ~Nest() { p.depth_--; }
  };

  // Runs f; on a syntax error rewinds and returns false.
  bool attempt(const std::function<bool()> &f) {
    size_t save = p_;
    size_t splits = splits_.size(); // '>>' tokens may be split while guessing
    bool ok = false, ns = noStruct_, arm = inArm_;
    uint16_t first = marks_[save];
    try {
      ok = f();
    } catch (ParseError &) {
    }
    if (!ok) {
      noStruct_ = ns;
      inArm_ = arm;
      p_ = save;
      for (; marked_ > save; marked_--)
        marks_[marked_ - 1] = 0;
      mark(save, first);
      for (; splits_.size() > splits; splits_.pop_back())
        t_[splits_.back().first] = splits_.back().second;
    }
    return ok;
  }
  void report(ParseError &e) {
    auto &r = d_.error(e.loc, e.code, e.msg);
    if (!e.help.empty())
      r.help(e.help);
  }
  // Skips to the next plausible top-level declaration.
  void recover(size_t start) {
    int depth = 0;
    for (size_t i = start; i < p_; i++) {
      if (t_[i].is("{")) depth++;
      if (t_[i].is("}")) depth--;
    }
    if (p_ == start)
      p_++;
    while (cur().kind != Tok::End) {
      if (at("{")) depth++;
      if (at("}")) depth--;
      bool end = depth <= 0 && (at("}") || at(";"));
      p_++;
      if (end)
        return;
    }
  }

  // --- declarations ---
  std::string dottedName() {
    std::string n = ident("module name");
    while (accept("."))
      n += "." + ident("module name");
    return n;
  }

  // "linux/list.h" is the module linux.list.
  static std::string legacyName(const std::string &header) {
    std::string n = header.substr(0, header.rfind('.') > header.rfind('/') + 1 ? header.rfind('.') : header.size());
    for (char &c : n)
      c = c == '/' ? '.' : isalnum((unsigned char)c) ? c : '_';
    return n;
  }

  void topLevel(ModuleAST &m) {
    mark(p_, Item);
    Loc l = cur().loc;
    if (accept("module")) {
      if (!m.name.empty() || !m.decls.empty() || !m.imports.empty())
        d_.error(l, "E0601", "'module' must be the first declaration in the file");
      m.nameLoc = cur().loc;
      m.name = dottedName();
      expect(";");
      return;
    }
    if (atIdent("version") && (cur(1).kind == Tok::Float || cur(1).kind == Tok::Int)) {
      p_++;
      while (cur().kind == Tok::Float || cur().kind == Tok::Int || at(".")) // RFC-0014 §3
        p_++;
      expect(";");
      return;
    }
    if (at("import")) {
      m.imports.push_back(import());
      return;
    }
    m.decls.push_back(decl());
  }

  ImportDecl import() {
    expect("import");
    ImportDecl i;
    i.loc = cur().loc;
    if (atIdent("legacy") && cur(1).kind == Tok::Str) {
      p_++;
      i.header = cur().text;
      if (i.header.empty() || i.header.find_first_of("\"\\\n\r<>") != std::string::npos)
        fail(cur().loc, "this is not the name of a header");
      i.name = legacyName(i.header);
      p_++;
    } else {
      i.name = dottedName();
    }
    i.loc = i.loc.to(prevLoc());
    expect(";");
    return i;
  }

  std::vector<Attr> attributes() {
    std::vector<Attr> as;
    while (at("@") && !atQualifier()) {
      Attr a;
      a.loc = cur().loc;
      p_++;
      if (cur().kind != Tok::Ident && cur().kind != Tok::Keyword)
        fail(cur().loc, "expected attribute name");
      a.name = t_[p_++].text;
      if (at("("))
        a.args = callArgs();
      a.loc = a.loc.to(prevLoc());
      as.push_back(std::move(a));
      mark(p_, SoftItem);
    }
    if (at("#"))
      fail(cur().loc, "'#' is not valid here", "attributes are written '@name', and compile-time logic uses 'comptime'");
    return as;
  }

  // `fn $release(@owned Self* self);` is implemented by the compiler.
  static DeclP releaseMember(const Decl &protocol) {
    auto f = std::make_unique<Decl>();
    f->kind = Decl::Fn;
    f->loc = f->nameLoc = protocol.nameLoc;
    f->name = kRelease;
    Param p;
    p.name = "self";
    p.loc = f->loc;
    p.type = std::make_unique<TypeExpr>();
    p.type->kind = TypeExpr::Ptr;
    p.type->quals.owned = true;
    p.type->elem = std::make_unique<TypeExpr>();
    p.type->elem->kind = TypeExpr::Path;
    p.type->elem->path = {"Self"};
    p.type->loc = p.type->elem->loc = f->loc;
    f->params.push_back(std::move(p));
    return f;
  }

  DeclP decl() {
    uint32_t start = cur().loc.begin;
    auto d = decl1();
    d->start = start;
    d->end = prevLoc().end;
    return d;
  }
  DeclP decl1() {
    auto d = std::make_unique<Decl>();
    d->attrs = attributes();
    d->loc = cur().loc;
    for (;;) {
      if (accept("export")) d->exported = true;
      else if (at("unsafe") && cur(1).is("fn")) p_++, d->isUnsafe = true;
      else break;
    }
    if (accept("extern")) {
      d->isExtern = true;
      if (cur().kind == Tok::Str) {
        if (cur().text != "C")
          fail(cur().loc, "unknown ABI \"" + cur().text + "\"", "only extern \"C\" is supported");
        p_++;
      }
    }
    if (at("comptime")) {
      Loc l = cur().loc;
      p_++;
      if (at("if")) {
        comptimeIf(*d);
        return d;
      }
      if (at("{")) {
        d->kind = Decl::ComptimeBlock;
        d->body = block();
        return d;
      }
      d->isComptime = true;
      if (!at("fn")) {
        d->kind = Decl::Const;
        d->type = type();
        globalTail(*d);
        return d;
      }
      d->loc = l;
    }
    if (at("fn")) {
      fnDecl(*d);
    } else if (accept("struct")) {
      d->kind = Decl::Struct;
      nameAndGenerics(*d);
      fieldList(*d);
      accept(";");
    } else if (accept("union")) {
      d->kind = Decl::Union;
      nameAndGenerics(*d);
      // `Name,` / `Name(...)` starts a tagged union, `Type name;` a raw one.
      if (cur(1).kind == Tok::Ident && (cur(2).is("(") || cur(2).is(",") || cur(2).is("}")))
        variantList(*d);
      else {
        d->kind = Decl::RawUnion;
        fieldList(*d);
      }
      accept(";");
    } else if (accept("enum")) {
      d->kind = Decl::Enum;
      nameAndGenerics(*d);
      if (at(":"))
        mark(p_, SpaceBefore);
      if (accept(":"))
        d->type = type();
      variantList(*d);
      accept(";");
    } else if (accept("type")) {
      d->kind = Decl::Alias;
      nameAndGenerics(*d);
      expect("=");
      Loc l = cur().loc;
      if (cur().kind == Tok::Ident && cur(1).is("(")) {
        d->type = std::make_unique<TypeExpr>();
        d->type->kind = TypeExpr::Computed;
        d->type->loc = l;
        d->type->expr = expr();
      } else {
        d->type = type();
      }
      expect(";");
    } else if (accept("protocol")) {
      d->kind = Decl::Protocol;
      nameAndGenerics(*d);
      mark(p_, Body | OfItem);
      expect("{");
      if (d->attr("dynamic"))
        d->members.push_back(releaseMember(*d));
      while (!accept("}")) {
        mark(p_, Item);
        auto f = std::make_unique<Decl>();
        f->loc = cur().loc;
        f->isUnsafe = accept("unsafe");
        fnDecl(*f);
        d->members.push_back(std::move(f));
      }
    } else if (accept("impl")) {
      d->kind = Decl::Impl;
      if (at("<"))
        generics(*d);
      d->type = type();
      if (accept("for")) {
        if (d->type->kind != TypeExpr::Path || d->type->path.size() != 1 || !d->type->args.empty())
          fail(d->type->loc, "expected a protocol name");
        d->protocol = d->type->path[0];
        d->type = type();
      }
      mark(p_, Body | OfItem);
      expect("{");
      while (!accept("}")) {
        mark(p_, Item);
        uint32_t start = cur().loc.begin;
        auto as = attributes();
        auto f = std::make_unique<Decl>();
        f->start = start;
        f->attrs = std::move(as);
        f->loc = cur().loc;
        f->exported = accept("export");
        f->isUnsafe = accept("unsafe");
        f->isComptime = accept("comptime");
        fnDecl(*f);
        f->end = prevLoc().end;
        d->members.push_back(std::move(f));
      }
    } else if (accept("const")) {
      d->kind = Decl::Const;
      d->type = type();
      globalTail(*d);
    } else if (accept("static")) {
      d->kind = Decl::Static;
      d->type = type();
      globalTail(*d);
    } else if (atIdent("init") && (cur(1).is("{") || cur(1).is(";"))) {
      d->kind = Decl::Init;
      d->name = "init";
      d->nameLoc = cur().loc;
      p_++;
      if (!accept(";")) // the init block of a module interface
        d->body = block();
    } else if (at("let") || at("var")) {
      fail(cur().loc, "'" + cur().text + "' is only allowed inside functions",
           "use 'const', 'comptime' or 'static' at module level");
    } else if (atIdent("thread_local")) {
      p_++;
      accept("static");
      d->kind = Decl::Static;
      d->threadLocal = true;
      d->type = type();
      globalTail(*d);
    } else {
      std::string h;
      attempt([&] {
        type();
        if (cur().kind == Tok::Ident) {
          p_++;
          if (at("("))
            h = "functions are declared with 'fn name(...) -> Type'";
          else if (at("=") || at(";"))
            h = "module-level variables are declared with 'const', 'comptime' or 'static'";
        }
        return false;
      });
      fail(cur().loc, "expected a declaration, found " + describe(cur()), h);
    }
    d->loc = d->loc.to(prevLoc());
    return d;
  }

  void comptimeIf(Decl &d) {
    size_t start = p_;
    d.kind = Decl::ComptimeIf;
    expect("if");
    expect("(");
    d.value = expr();
    expect(")");
    auto body = [&](std::vector<DeclP> &out, std::vector<ImportDecl> &imports) {
      mark(p_, Body | OfItem);
      expect("{");
      while (!accept("}")) {
        mark(p_, Item);
        if (at("import"))
          imports.push_back(import());
        else
          out.push_back(decl());
      }
    };
    body(d.members, d.imports);
    markElse(start);
    if (accept("else")) {
      if (at("if")) {
        auto e = std::make_unique<Decl>();
        e->loc = cur().loc;
        comptimeIf(*e);
        d.elseMembers.push_back(std::move(e));
      } else {
        body(d.elseMembers, d.elseImports);
      }
    }
  }

  void globalTail(Decl &d) {
    d.nameLoc = cur().loc;
    d.name = ident("a name");
    if (accept("="))
      d.value = expr();
    expect(";");
    d.loc = d.loc.to(prevLoc());
  }

  void nameAndGenerics(Decl &d) {
    d.nameLoc = cur().loc;
    // `alloc` and friends are ordinary names; `join`/`spawn` stay reserved.
    d.name = prelude_ && (at("atomic") || at("spawn") || at("join")) ? t_[p_++].text : ident("a name");
    if (at("<"))
      generics(d);
  }

  void generics(Decl &d) {
    mark(p_, TightBefore | TightAfter);
    expect("<");
    do {
      GenericParam g;
      g.loc = cur().loc;
      if (accept("comptime")) {
        if (ident("'usize'") != "usize")
          fail(prevLoc(), "a generic number has type usize");
        g.isNumber = true;
      }
      g.name = ident("a type parameter");
      if (!g.isNumber && accept(":"))
        do
          g.bounds.push_back(ident("a protocol name"));
        while (accept("+"));
      if (at("=")) {
        if (d.kind == Decl::Fn || d.kind == Decl::Impl || d.kind == Decl::Protocol)
          fail(cur().loc, "only types can have default arguments");
        p_++;
        g.def = typeArg();
      } else if (!d.generics.empty() && d.generics.back().def) {
        fail(g.loc, "'" + g.name + "' needs a default, because the parameter before it has one");
      }
      d.generics.push_back(std::move(g));
    } while (innerComma());
    expectGt();
  }

  // A type, or a number for a parameter such as `comptime usize N`.
  TypeExprP typeArg() {
    if (cur().kind != Tok::Int)
      return type();
    auto t = std::make_unique<TypeExpr>();
    t->kind = TypeExpr::Number;
    t->loc = cur().loc;
    t->expr = primary();
    return t;
  }

  void fnDecl(Decl &d) {
    d.kind = Decl::Fn;
    expect("fn");
    nameAndGenerics(d);
    mark(p_, TightBefore | List);
    expect("(");
    while (!accept(")")) {
      if (accept("...")) {
        d.variadic = true;
        expect(")");
        break;
      }
      Param p = param();
      for (auto &q : d.params)
        if (q.name == p.name && p.name != "_")
          d_.error(p.loc, "E0608", "parameter '" + p.name + "' is declared twice");
      d.params.push_back(std::move(p));
      if (!at(")"))
        expect(",");
    }
    if (accept("->"))
      d.type = type();
    d.loc = d.loc.to(prevLoc());
    if (at("{"))
      d.body = scopeBlock();
    else
      expect(";", " or a function body");
  }

  Param param() {
    Param p;
    p.loc = cur().loc;
    p.isComptime = accept("comptime");
    bool word = cur().kind == Tok::Ident;
    if (word && cur(1).is(":")) { // name: Type
      p.name = p.label = ident("a parameter");
      expect(":");
      p.type = type();
    } else if (word && cur(1).kind == Tok::Ident && cur(2).is(":")) { // label name: Type
      p.label = ident("a label");
      p.name = ident("a parameter");
      if (p.label == "_")
        p.label.clear();
      expect(":");
      p.type = type();
    } else { // Type name
      p.type = type();
      p.name = ident("a parameter name");
    }
    p.loc = p.loc.to(prevLoc());
    return p;
  }

  void fieldList(Decl &d) {
    if (at(";")) {
      if (!d.generics.empty())
        fail(d.nameLoc, "a struct that C defines cannot be generic");
      d.opaque = true;
      return;
    }
    mark(p_, Body | OfItem);
    expect("{");
    while (!accept("}")) {
      mark(p_, Item);
      Field f;
      f.loc = cur().loc;
      f.isPrivate = accept("private");
      f.isConst = accept("const");
      if (!f.isConst)
        accept("var");
      f.type = type();
      f.loc = cur().loc;
      f.name = ident("a field name");
      expect(";", " after the field");
      d.fields.push_back(std::move(f));
    }
  }

  void variantList(Decl &d) {
    mark(p_, List | OfItem);
    expect("{");
    while (!accept("}")) {
      Field f;
      f.loc = cur().loc;
      f.name = ident("a variant name");
      if (at("("))
        mark(p_, TightBefore | List);
      if (accept("(")) {
        if (d.kind == Decl::Enum)
          fail(f.loc, "enum variants cannot carry data", "use a tagged 'union' instead");
        while (!accept(")")) {
          f.payload.push_back(type());
          if (!at(")"))
            expect(",");
        }
      }
      if (accept("=")) {
        if (d.kind != Decl::Enum)
          fail(prevLoc(), "union variants cannot have explicit values");
        f.value = expr();
      }
      d.fields.push_back(std::move(f));
      if (!at("}"))
        expect(",");
    }
  }

  // --- types ---
  bool atQualifier() const {
    if (!at("@"))
      return false;
    auto &n = cur(1).text;
    if (n == "move" && cur(2).text == "closure")
      return true;
    return n == "owned" || n == "borrowed" || n == "mut" || n == "nullable" || n == "raw";
  }

  TypeExprP type() {
    Nest n(*this);
    Loc l = cur().loc;
    // One group for each pointer, the outermost first.
    std::vector<Quals> groups(1);
    bool constPointee = false;
    for (;;) {
      Quals &q = groups.back();
      if (atQualifier()) {
        auto &n = cur(1).text;
        bool owner = n == "owned" || n == "borrowed" || n == "raw" || n == "move";
        bool next = owner ? q.owned || q.borrowed || q.raw || q.move : n == "mut" ? q.mut || q.owned || q.raw : q.nullable;
        if (next)
          groups.push_back({});
        Quals &g = groups.back();
        (n == "owned" ? g.owned : n == "borrowed" ? g.borrowed : n == "mut" ? g.mut : n == "nullable" ? g.nullable : n == "raw" ? g.raw : g.move) = true;
        p_ += 2;
      } else if (at("const")) { // const T*: the default for borrows already
        p_++;
        constPointee = true;
      } else {
        break;
      }
    }
    Loc quals = l.to(prevLoc());
    for (auto &q : groups) {
      if (q.mut && (q.move || q.owned || q.raw))
        fail(quals, "conflicting ownership qualifiers");
      if (constPointee && q.mut)
        fail(quals, "'const' conflicts with '@mut'");
      if (q.mut)
        q.borrowed = true;
    }
    auto t = baseType();
    for (;;) {
      auto wrap = [&](TypeExpr::Kind k) {
        auto n = std::make_unique<TypeExpr>();
        n->kind = k;
        n->elem = std::move(t);
        n->loc = l;
        t = std::move(n);
      };
      if (accept("*")) {
        mark(p_ - 1, TightBefore);
        wrap(TypeExpr::Ptr);
        if (accept("?")) {
          mark(p_ - 1, TightBefore);
          t->quals.nullable = true;
        }
      } else if (at("[")) {
        mark(p_, TightBefore);
        p_++;
        if (accept("]")) {
          wrap(TypeExpr::Slice);
        } else {
          auto n = expr();
          expect("]");
          wrap(TypeExpr::Array);
          t->expr = std::move(n);
        }
      } else {
        break;
      }
    }
    // Qualifiers describe pointers from the outermost inwards, looking through arrays.
    TypeExpr *target = t.get();
    for (size_t n = 0; n < groups.size(); n++) {
      if (n > 0) {
        bool inner = target->kind == TypeExpr::Ptr || target->kind == TypeExpr::Slice;
        target = target->elem.get();
        if (!inner)
          fail(quals, "conflicting ownership qualifiers", "each pointer has one; the first describes the last '*'");
      }
      while (target->kind == TypeExpr::Array)
        target = target->elem.get();
      if (n > 0 && target->kind != TypeExpr::Ptr && target->kind != TypeExpr::Slice && target->kind != TypeExpr::Closure &&
          !(target->kind == TypeExpr::Path && target->path.back() == "array"))
        fail(quals, "conflicting ownership qualifiers", "each pointer has one; the first describes the last '*'");
      Quals q = groups[n];
      q.nullable |= target->quals.nullable;
      q.move |= target->quals.move;
      if (q.any())
        target->quals = q;
    }
    t->loc = l.to(prevLoc());
    return t;
  }

  TypeExprP baseType() {
    auto t = std::make_unique<TypeExpr>();
    t->loc = cur().loc;
    if (at("fn") || at("closure")) {
      t->kind = at("fn") ? TypeExpr::Fn : TypeExpr::Closure;
      p_++;
      mark(p_, TightBefore | List);
      expect("(");
      while (!accept(")")) {
        t->args.push_back(type());
        if (!at(")"))
          expect(",");
      }
      if (accept("->"))
        t->elem = type();
      if (t->kind == TypeExpr::Closure && at("@") && cur(1).text == "move") { // `closure() -> void @move`, RFC-0008 §3.1
        p_ += 2;
        t->quals.move = true;
      }
    } else if (accept("(")) {
      expect(")", " in unit type");
      t->kind = TypeExpr::Unit;
    } else if (accept("void")) {
      t->kind = TypeExpr::Unit;
    } else if (accept("bool")) {
      t->path = {"bool"};
    } else if (accept("type")) {
      t->path = {"type"};
    } else {
      if (!accept("atomic")) {
        accept("struct");
        t->path.push_back(ident("a type"));
      } else {
        t->path.push_back("atomic");
        if (!at("<"))
          fail(cur().loc, "'atomic' needs the type of its value", "write 'atomic<i32>'");
      }
      while (at("::")) {
        p_++;
        t->path.push_back(ident("a type"));
      }
      if (accept("<")) {
        mark(p_ - 1, TightBefore | TightAfter);
        do
          t->args.push_back(typeArg());
        while (innerComma());
        expectGt();
      }
    }
    t->loc = t->loc.to(prevLoc());
    return t;
  }

  // --- statements ---
  StmtP mk(Stmt::Kind k, Loc l) {
    auto s = std::make_unique<Stmt>();
    s->kind = k;
    s->loc = l;
    return s;
  }

  StmtP block(unsigned m = OfItem) {
    auto s = mk(Stmt::Block, cur().loc);
    mark(p_, Body | m);
    expect("{");
    while (!accept("}")) {
      if (cur().kind == Tok::End)
        fail(s->loc, "this '{' is never closed");
      mark(p_, Item);
      s->body.push_back(stmt());
    }
    s->loc = s->loc.to(prevLoc());
    return s;
  }
  // A block that scoped threads started inside it end with.
  StmtP scopeBlock(unsigned m = OfItem) {
    bool outer = spawns_;
    spawns_ = false;
    auto s = block(m);
    s->spawns = spawns_;
    spawns_ = outer;
    return s;
  }
  // The body of if/while/for: a block, or a single statement.
  StmtP body() {
    if (at("{"))
      return block();
    auto s = mk(Stmt::Block, cur().loc);
    mark(p_, Nested);
    s->body.push_back(stmt());
    s->loc = s->loc.to(prevLoc());
    return s;
  }

  // An 'else' at the current token belongs to the 'if' at `start`.
  void markElse(size_t start) {
    if (at("else")) {
      mark(p_, Else);
      layout_.elses[p_] = start;
    }
  }

  StmtP stmt() {
    Nest n(*this);
    Loc l = cur().loc;
    auto done = [&](StmtP s) {
      s->loc = l.to(prevLoc());
      return s;
    };
    if (at("{"))
      return scopeBlock();
    if (accept("unsafe")) {
      auto s = mk(Stmt::Unsafe, l);
      s->s1 = block();
      return done(std::move(s));
    }
    if (at("comptime"))
      return comptimeStmt();
    if (at("if"))
      return ifStmt();
    if (accept("while")) {
      if (accept("let")) {
        auto s = mk(Stmt::WhileLet, l);
        s->pat = pattern();
        expect("=");
        s->e = noStruct([&] { return expr(); });
        s->s1 = block();
        return done(std::move(s));
      }
      auto s = mk(Stmt::While, l);
      expect("(");
      s->e = expr();
      expect(")");
      s->s1 = body();
      return done(std::move(s));
    }
    if (accept("do")) {
      auto s = mk(Stmt::DoWhile, l);
      s->s1 = body();
      expect("while");
      expect("(");
      s->e = expr();
      expect(")");
      expect(";");
      return done(std::move(s));
    }
    if (accept("for"))
      return forStmt(l);
    if (accept("return")) {
      auto s = mk(Stmt::Return, l);
      if (!at(";") && !(inArm_ && (at(",") || at("}"))))
        s->e = expr();
      stmtEnd();
      return done(std::move(s));
    }
    if (at("break") || at("continue")) {
      auto s = mk(at("break") ? Stmt::Break : Stmt::Continue, l);
      p_++;
      stmtEnd();
      return s;
    }
    if (at("defer") || at("defer_on_err")) {
      auto s = mk(Stmt::Defer, l);
      s->onErr = at("defer_on_err");
      p_++;
      s->s1 = stmt();
      return done(std::move(s));
    }
    if (atIdent("guard")) {
      const Token &n = cur(1);
      static const std::set<std::string> name = {"=", ".", "->", "[", "++", "--", ";", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<=", ">>="};
      if (n.kind != Tok::Punct || !name.count(n.text)) {
        p_++;
        return guardStmt(l);
      }
    }
    if (at("switch") || at("goto"))
      fail(l, "'" + cur().text + "' is only available in legacy mode, which is not implemented yet",
           at("switch") ? "use 'match'" : "");
    if (at("let") || at("var") || at("const"))
      return letStmt();
    if (at("static"))
      fail(l, "function-local 'static' variables are not supported", "declare it at module level");
    // C-style `Type name = init;`
    StmtP bare;
    if (attempt([&] {
          bare = mk(Stmt::Let, l);
          bare->type = type();
          if (cur().kind != Tok::Ident || !(cur(1).is("=") || cur(1).is(";")))
            return false;
          bare->nameLoc = cur().loc;
          bare->name = ident("a name");
          return true;
        })) {
      if (accept("="))
        bare->e = expr();
      stmtEnd();
      return done(std::move(bare));
    }
    auto s = mk(Stmt::ExprS, l);
    s->e = expr();
    if (s->e->kind == Expr::Match)
      accept(";");
    else
      stmtEnd();
    return done(std::move(s));
  }

  // The arm `pat => return x,` ends at the comma instead of a semicolon.
  bool inArm_ = false;
  void stmtEnd() {
    if (inArm_ && (at(",") || at("}")))
      return;
    if (at("}"))
      fail(cur().loc, "expected ';'", "a block has no implicit value; write 'return ...;'");
    if (at(":"))
      noConditional();
    expect(";");
  }

  StmtP letStmt() {
    auto s = mk(Stmt::Let, cur().loc);
    s->mut = at("let") ? Stmt::LetM : at("var") ? Stmt::VarM : Stmt::ConstM;
    p_++;
    if (cur().kind == Tok::Ident && (cur(1).is("=") || cur(1).is(";") || cur(1).is(":"))) {
      s->nameLoc = cur().loc;
      s->name = ident("a name");
      if (accept(":"))
        s->type = type();
    } else {
      s->type = type();
      s->nameLoc = cur().loc;
      if (s->mut == Stmt::LetM && at("("))
        fail(cur().loc, "'let' cannot destructure", "use 'guard let ... else { ... }' or 'if let'");
      s->name = ident("a variable name");
    }
    if (accept("="))
      s->e = expr();
    stmtEnd();
    s->loc = s->loc.to(prevLoc());
    return s;
  }

  StmtP ifStmt() {
    Nest n(*this);
    Loc l = cur().loc;
    size_t start = p_;
    expect("if");
    StmtP s;
    if (accept("let")) {
      s = mk(Stmt::IfLet, l);
      s->pat = pattern();
      expect("=");
      s->e = noStruct([&] { return expr(); });
      s->s1 = block();
    } else {
      s = mk(Stmt::If, l);
      expect("(", " after 'if'");
      s->e = expr();
      expect(")");
      s->s1 = body();
    }
    markElse(start);
    if (accept("else"))
      s->s2 = at("if") ? ifStmt() : body();
    s->loc = l.to(prevLoc());
    return s;
  }

  StmtP forStmt(Loc l) {
    expect("(");
    if ((at("let") || at("var")) && cur(1).kind == Tok::Ident && cur(2).isIdent("in")) {
      auto s = mk(Stmt::ForIn, l);
      s->mut = at("let") ? Stmt::LetM : Stmt::VarM;
      p_++;
      s->nameLoc = cur().loc;
      s->name = ident("a name");
      p_++;
      s->e = expr();
      expect(")");
      s->s1 = body();
      s->loc = l.to(prevLoc());
      return s;
    }
    auto s = mk(Stmt::For, l);
    if (!accept(";"))
      s->init = stmt();
    if (!at(";"))
      s->e = expr();
    expect(";");
    if (!at(")"))
      s->e2 = expr();
    expect(")");
    s->s1 = body();
    s->loc = l.to(prevLoc());
    return s;
  }

  StmtP guardStmt(Loc l) {
    StmtP s;
    if (accept("let")) {
      s = mk(Stmt::GuardLet, l);
      s->pat = pattern();
      expect("=");
      s->e = noStruct([&] { return expr(); });
    } else if (cur().kind == Tok::Ident && cur(1).is("=")) {
      s = mk(Stmt::GuardBind, l);
      s->nameLoc = cur().loc;
      s->name = ident("a name");
      expect("=");
      s->e = noStruct([&] { return expr(); });
    } else {
      s = mk(Stmt::Guard, l);
      s->e = noStruct([&] { return expr(); });
    }
    expect("else");
    s->s1 = block();
    s->loc = l.to(prevLoc());
    return s;
  }

  StmtP comptimeStmt() {
    Loc l = cur().loc;
    p_++;
    if (at("if")) {
      auto s = ifStmt();
      if (s->kind != Stmt::If)
        fail(l, "'comptime if let' is not supported");
      for (Stmt *i = s.get(); i && i->kind == Stmt::If; i = i->s2.get())
        i->kind = Stmt::ComptimeIf;
      return s;
    }
    if (at("{")) {
      auto s = mk(Stmt::ComptimeBlock, l);
      s->s1 = block();
      return s;
    }
    if (accept("for")) {
      auto s = forStmt(l);
      if (s->kind != Stmt::For || !s->init || s->init->kind != Stmt::Let || !s->e || !s->e2)
        fail(l, "'comptime for' needs the form (var T i = a; cond; step)");
      s->kind = Stmt::ComptimeFor;
      return s;
    }
    auto s = mk(Stmt::Let, l);
    s->mut = Stmt::ComptimeM;
    accept("let");
    if (!(cur().kind == Tok::Ident && cur(1).is("=")))
      s->type = type();
    s->nameLoc = cur().loc;
    s->name = ident("a name");
    expect("=");
    s->e = expr();
    expect(";");
    s->loc = l.to(prevLoc());
    return s;
  }

  // --- patterns (RFC-0018 §5) ---
  PatternP mkp(Pattern::Kind k, Loc l) {
    auto p = std::make_unique<Pattern>();
    p->kind = k;
    p->loc = l;
    return p;
  }
  PatternP pattern() {
    Nest n(*this);
    Loc l = cur().loc;
    auto p = pattern1();
    if (!at("|"))
      return p;
    auto o = mkp(Pattern::Or, l);
    o->subs.push_back(std::move(p));
    while (accept("|"))
      o->subs.push_back(pattern1());
    o->loc = l.to(prevLoc());
    return o;
  }
  bool atLiteral() const {
    auto k = cur().kind;
    return k == Tok::Int || k == Tok::Float || k == Tok::Char || k == Tok::Str || at("true") || at("false") ||
           at("null") || (at("-") && (cur(1).kind == Tok::Int || cur(1).kind == Tok::Float));
  }
  ExprP rangeEnd() {
    if (atLiteral() || at("("))
      return unary();
    auto e = mke(Expr::Path, cur().loc);
    do
      e->path.push_back({ident("the last value of the range"), {}});
    while (accept("::"));
    e->loc = e->loc.to(prevLoc());
    return e;
  }
  PatternP pattern1() {
    Loc l = cur().loc;
    if (atIdent("_")) {
      p_++;
      return mkp(Pattern::Wild, l);
    }
    if (accept("&")) {
      mark(p_ - 1, TightAfter);
      auto p = mkp(Pattern::Ref, l);
      p->subs.push_back(pattern1());
      p->loc = l.to(prevLoc());
      return p;
    }
    if (at("(") && cur(1).is(")")) { // the unit value, as in Ok(())
      p_ += 2;
      return mkp(Pattern::Wild, l);
    }
    if (atLiteral()) {
      auto p = mkp(Pattern::Lit, l);
      p->lo = unary();
      if (accept("..")) {
        p->kind = Pattern::Range;
        p->hi = rangeEnd();
      }
      p->loc = l.to(prevLoc());
      return p;
    }
    if (atIdent("ref") && cur(1).kind == Tok::Ident) {
      p_++;
      auto p = mkp(Pattern::Name, l);
      p->byRef = true;
      p->path = {ident("a name")};
      p->loc = l.to(prevLoc());
      return p;
    }
    auto p = mkp(Pattern::Name, l);
    p->path.push_back(ident("a pattern"));
    while (accept("::"))
      p->path.push_back(ident("a variant name"));
    p->loc = l.to(prevLoc());
    p->lo = mke(Expr::Path, p->loc); // it may name a constant
    for (auto &n : p->path)
      p->lo->path.push_back({n, {}});
    if (accept("..")) {
      p->kind = Pattern::Range;
      p->hi = rangeEnd();
      p->loc = l.to(prevLoc());
      return p;
    }
    if (at("("))
      mark(p_, TightBefore | List);
    else if (at("{"))
      mark(p_, List);
    if (accept("(")) {
      p->kind = Pattern::Variant;
      while (!accept(")")) {
        p->subs.push_back(pattern());
        if (!at(")"))
          expect(",");
      }
    } else if (accept("{")) {
      p->kind = Pattern::Struct;
      while (!accept("}")) {
        Loc fl = cur().loc;
        bool ref = atIdent("ref") && cur(1).kind == Tok::Ident;
        p_ += ref;
        p->fieldNames.push_back(ident("a field name"));
        if (!ref && accept(":")) {
          p->subs.push_back(pattern());
        } else {
          auto b = mkp(p->fieldNames.back() == "_" ? Pattern::Wild : Pattern::Name, fl);
          b->path = {p->fieldNames.back()};
          b->byRef = ref;
          p->subs.push_back(std::move(b));
        }
        if (!at("}"))
          expect(",");
      }
    }
    p->loc = l.to(prevLoc());
    return p;
  }

  // --- expressions ---
  bool noStruct_ = false;
  template <class F> std::invoke_result_t<F> noStruct(F f) {
    bool save = noStruct_;
    noStruct_ = true;
    auto r = f();
    noStruct_ = save;
    return r;
  }
  template <class F> std::invoke_result_t<F> withStruct(F f) {
    bool save = noStruct_, arm = inArm_;
    noStruct_ = inArm_ = false;
    auto r = f();
    noStruct_ = save;
    inArm_ = arm;
    return r;
  }

  ExprP mke(Expr::Kind k, Loc l) {
    auto e = std::make_unique<Expr>();
    e->kind = k;
    e->loc = l;
    return e;
  }

  ExprP expr() {
    auto a = binary(0);
    static const char *const kAssign[] = {"=", "+=", "-=", "*=", "/=", "%=", "<<=", ">>=", "&=", "|=", "^="};
    for (const char *op : kAssign)
      if (at(op)) {
        p_++;
        auto e = mke(Expr::Assign, a->loc);
        e->op = std::string(op, strlen(op) - 1);
        e->a = std::move(a);
        e->b = expr();
        e->loc = e->loc.to(prevLoc());
        return e;
      }
    return a;
  }

  static int prec(const std::string &o) {
    static const std::map<std::string, int> k = {
        {"||", 1}, {"&&", 2}, {"|", 3},  {"^", 4},  {"&", 5}, {"==", 6}, {"!=", 6}, {"<", 7},  {"<=", 7},
        {">", 7},  {">=", 7}, {"<<", 8}, {">>", 8}, {"+", 9}, {"-", 9},  {"*", 10}, {"/", 10}, {"%", 10}};
    auto i = k.find(o);
    return i == k.end() ? 0 : i->second;
  }

  ExprP binary(int min) {
    auto a = unary();
    for (int n = 0;;) {
      int p = cur().kind == Tok::Punct ? prec(cur().text) : 0;
      if (!p || p <= min)
        return a;
      if (++n > 1000) // each operator is one more level of the tree
        fail(cur().loc, "this expression is too long");
      auto e = mke(Expr::Binary, a->loc);
      e->op = t_[p_++].text;
      e->a = std::move(a);
      e->b = binary(p);
      e->loc = e->loc.to(prevLoc());
      a = std::move(e);
    }
  }

  // After `(Type)`: does what follows make this a cast? A lone path is
  // ambiguous with a parenthesized value, so it needs an operand that cannot
  // continue an expression.
  bool castFollows(const TypeExpr &t) {
    auto k = cur().kind;
    if (k == Tok::Int || k == Tok::Float || k == Tok::Char || k == Tok::Str || k == Tok::Ident || at("true") ||
        at("false") || at("null") || at("sizeof") || at("match") || at("!") || at("~"))
      return !atIdent("in");
    if (at("("))
      return true;
    bool sure = t.kind != TypeExpr::Path || t.quals.any() || !t.args.empty() || t.path[0] == "bool" ||
                kPrimNames.count(t.path[0]);
    return sure && (at("-") || at("!") || at("~") || at("*") || at("&") || at("["));
  }

  bool atCaptureList() const {
    auto &m = cur(1);
    return at("[") && m.kind == Tok::Ident && (m.text == "borrow" || m.text == "move" || m.text == "copy" || m.text == "mut") &&
           cur(2).kind == Tok::Ident && (cur(3).is(",") || cur(3).is("]"));
  }

  // RFC-0017 §3: `|i32 x| x + 1`, `move || { ... }`, `[copy x, move buf] || { ... }`
  ExprP closure() {
    auto e = mke(Expr::Closure, cur().loc);
    if (accept("[")) {
      e->flag = true;
      do {
        CaptureItem c;
        c.loc = cur().loc;
        c.mode = ident("a capture mode");
        if (c.mode != "borrow" && c.mode != "move" && c.mode != "copy" && c.mode != "mut")
          fail(c.loc, "expected 'borrow', 'mut', 'move' or 'copy' before the name of a captured variable");
        c.name = ident("a variable");
        c.loc = c.loc.to(prevLoc());
        e->captures.push_back(std::move(c));
      } while (innerComma());
      expect("]");
      if (!at("|") && !at("||"))
        fail(cur().loc, "expected '|' after the capture list, found " + describe(cur()));
    } else if (cur().kind == Tok::Ident) {
      e->op = ident("a capture mode");
    }
    auto f = std::make_unique<Decl>();
    f->kind = Decl::Fn;
    f->name = "closure";
    f->nameLoc = cur().loc;
    if (at("||"))
      mark(p_, SpaceBefore); // not an operator
    if (!accept("||")) {
      mark(p_, TightAfter);
      expect("|");
      while (!accept("|")) {
        Param p;
        p.loc = cur().loc;
        if (!(cur().kind == Tok::Ident && (cur(1).is(",") || cur(1).is("|"))))
          p.type = type();
        p.name = ident("a parameter name");
        p.loc = p.loc.to(prevLoc());
        for (auto &q : f->params)
          if (q.name == p.name && p.name != "_")
            d_.error(p.loc, "E0608", "parameter '" + p.name + "' is declared twice");
        f->params.push_back(std::move(p));
        if (!at("|") && !innerComma())
          expect(",");
      }
      mark(p_ - 1, TightBefore);
    }
    f->loc = e->loc.to(prevLoc());
    if (at("{")) {
      f->body = withStruct([&] { return scopeBlock(0); });
    } else {
      f->value = expr();
      f->body = mk(Stmt::Block, f->value->loc);
    }
    e->fn = std::move(f);
    e->loc = e->loc.to(prevLoc());
    return e;
  }

  ExprP unary() {
    Nest n(*this);
    Loc l = cur().loc;
    auto wrap = [&](Expr::Kind k, const std::string &op) {
      if (op == "move" && at("("))
        mark(p_, TightBefore);
      else if (op != "move" && !cur(-1).isIdent("mut"))
        mark(p_ - 1, TightAfter);
      auto e = mke(k, l);
      e->op = op;
      e->a = unary();
      e->loc = l.to(prevLoc());
      return e;
    };
    if (at("-") || at("!") || at("~")) {
      auto op = t_[p_++].text;
      return wrap(Expr::Unary, op);
    }
    if (accept("*"))
      return wrap(Expr::Deref, "*");
    if (accept("&")) {
      bool m = atIdent("mut");
      p_ += m;
      if (m)
        mark(p_ - 2, TightAfter);
      auto e = wrap(Expr::Ref, "&");
      e->flag = m;
      return e;
    }
    if (at("++") || at("--")) {
      auto op = t_[p_++].text;
      auto e = wrap(Expr::IncDec, op);
      e->flag = true;
      return e;
    }
    if (at("|") || at("||") || atCaptureList() ||
        ((atIdent("move") || atIdent("copy") || atIdent("mut")) && (cur(1).is("|") || cur(1).is("||"))))
      return closure();
    if (atIdent("move") && (cur(1).is("(") || cur(1).kind == Tok::Ident)) { // move(x), match move x
      p_++;
      return wrap(Expr::Move, "move");
    }
    if (at("(") && !notCast_.count(p_)) {
      TypeExprP t;
      size_t open = p_;
      if (attempt([&] {
            p_++;
            t = type();
            expect(")");
            mark(p_ - 1, TightAfter);
            return castFollows(*t);
          })) {
        auto e = mke(Expr::Cast, l);
        e->type = std::move(t);
        e->a = unary();
        e->loc = l.to(prevLoc());
        return e;
      }
      notCast_.insert(open); // inner parentheses would be tried again and again
    }
    return postfix(primary());
  }

  std::vector<Arg> callArgs() {
    return withStruct([&] {
      std::vector<Arg> as;
      mark(p_, TightBefore | List);
      expect("(");
      while (!accept(")")) {
        Arg a;
        if (cur().kind == Tok::Ident && cur(1).is(":")) {
          a.label = ident("a label");
          p_++;
        } else if (cur().kind == Tok::Ident && cur(1).is("=") ) { // @deprecated(since="1.0")
          a.label = ident("a name");
          p_++;
        }
        a.value = expr();
        as.push_back(std::move(a));
        if (!at(")"))
          expect(",");
      }
      return as;
    });
  }

  ExprP postfix(ExprP a) {
    for (int n = 0;;) {
      if (++n > 1000)
        fail(cur().loc, "this expression is too long");
      ExprP e;
      if (at("(")) {
        e = mke(Expr::Call, a->loc);
        e->args = callArgs();
        e->a = std::move(a);
      } else if (at(".") || at("->")) {
        e = mke(Expr::Member, a->loc);
        e->flag = at("->");
        mark(p_, TightBefore | TightAfter | Member);
        p_++;
        if (cur().kind != Tok::Ident && cur().kind != Tok::Keyword)
          fail(cur().loc, "expected a member name, found " + describe(cur()));
        e->op = t_[p_++].text;
        e->a = std::move(a);
        if (at("<")) // arena.alloc<i32>(4, 0)
          attempt([&] {
            mark(p_, TightBefore | TightAfter);
            p_++;
            PathSeg s{e->op, {}};
            do
              s.args.push_back(typeArg());
            while (innerComma());
            expectGt();
            if (!at("("))
              return false;
            e->path.push_back(std::move(s));
            return true;
          });
      } else if (accept("[")) {
        mark(p_ - 1, TightBefore);
        withStruct([&] {
          ExprP lo;
          if (!at(".."))
            lo = expr();
          if (accept("..")) {
            e = mke(Expr::SliceOf, a->loc);
            if (!at("]"))
              e->c = expr();
          } else {
            e = mke(Expr::Index, a->loc);
          }
          e->b = std::move(lo);
          expect("]");
          return 0;
        });
        e->a = std::move(a);
      } else if (accept("?")) {
        mark(p_ - 1, TightBefore);
        auto k = cur().kind;
        if (k == Tok::Int || k == Tok::Float || k == Tok::Char || k == Tok::Str || k == Tok::Ident || at("true") || at("false") || at("null"))
          noConditional();
        e = mke(Expr::Try, a->loc);
        e->a = std::move(a);
      } else if (at("++") || at("--")) {
        e = mke(Expr::IncDec, a->loc);
        mark(p_, TightBefore);
        e->op = t_[p_++].text;
        e->a = std::move(a);
      } else {
        return a;
      }
      e->loc = e->loc.to(prevLoc());
      a = std::move(e);
    }
  }

  void fieldInits(Expr &e) {
    withStruct([&] {
      mark(p_, List);
      expect("{");
      while (!accept("}")) {
        FieldInit f;
        f.loc = cur().loc;
        mark(p_, SpaceBefore | TightAfter);
        expect(".", " before a field name");
        f.name = ident("a field name");
        expect("=");
        f.value = expr();
        e.fields.push_back(std::move(f));
        if (!at("}"))
          expect(",");
      }
      return 0;
    });
    e.loc = e.loc.to(prevLoc());
  }

  ExprP primary() {
    const Token t = cur();
    Loc l = t.loc;
    ExprP e;
    switch (t.kind) {
    case Tok::Int:
      e = mke(Expr::Int, l);
      e->ival = t.ival;
      e->op = t.suffix;
      p_++;
      return e;
    case Tok::Float:
      e = mke(Expr::Float, l);
      e->fval = t.fval;
      e->op = t.suffix;
      p_++;
      return e;
    case Tok::Char:
      e = mke(Expr::Char, l);
      e->ival = t.ival;
      p_++;
      return e;
    case Tok::Str:
      e = mke(Expr::Str, l);
      e->str = t.text;
      p_++;
      return e;
    default:
      break;
    }
    if (at("true") || at("false")) {
      e = mke(Expr::Bool, l);
      e->flag = at("true");
      p_++;
      return e;
    }
    if (accept("null"))
      return mke(Expr::Null, l);
    if (accept("(")) {
      if (accept(")"))
        return mke(Expr::Unit, l.to(prevLoc()));
      e = withStruct([&] { return expr(); });
      expect(")");
      return e;
    }
    if (accept("[")) {
      e = mke(Expr::ArrayLit, l);
      mark(p_ - 1, List);
      withStruct([&] {
        while (!accept("]")) {
          Arg a;
          a.value = expr();
          e->args.push_back(std::move(a));
          if (!at("]"))
            expect(",");
        }
        return 0;
      });
      e->loc = l.to(prevLoc());
      return e;
    }
    if (at("{") && cur(1).is(".")) {
      e = mke(Expr::StructLit, l);
      fieldInits(*e);
      return e;
    }
    if (at("sizeof") || atIdent("alignof")) {
      e = mke(at("sizeof") ? Expr::SizeOf : Expr::AlignOf, l);
      p_++;
      mark(p_, TightBefore);
      expect("(");
      e->type = type();
      expect(")");
      e->loc = l.to(prevLoc());
      return e;
    }
    if (accept("match")) {
      e = mke(Expr::Match, l);
      e->a = noStruct([&] { return expr(); });
      withStruct([&] {
        mark(p_, Body | List);
        expect("{");
        while (!accept("}")) {
          MatchArm arm;
          mark(p_, Item);
          arm.pat = pattern();
          if (accept("if"))
            arm.guard = expr();
          expect("=>");
          inArm_ = true;
          if (at("{") && !cur(1).is("."))
            inArm_ = false, arm.body = block(OfItem | ArmBlock);
          else if (at("return") || at("break") || at("continue"))
            arm.body = stmt();
          else
            arm.expr = expr();
          inArm_ = false;
          bool isBlock = arm.body && arm.body->kind == Stmt::Block;
          e->arms.push_back(std::move(arm));
          if (!accept(",") && !at("}") && !isBlock)
            expect(",", " between match arms");
        }
        return 0;
      });
      e->loc = l.to(prevLoc());
      return e;
    }
    if (at("spawn")) {
      e = mke(Expr::Path, l);
      e->path.push_back({"spawn", {}});
      p_++;
      return e;
    }
    if (at("type") || at("void") || at("bool")) {
      e = mke(Expr::Path, l); // a type used as a comptime value
      e->path.push_back({t.text, {}});
      p_++;
      return e;
    }
    if (t.kind == Tok::Ident) {
      spawns_ |= t.text == "spawn_scoped";
      return pathExpr();
    }
    if (at("if"))
      fail(l, "'if' is a statement, not an expression", "use 'match cond { true => a, false => b }'");
    fail(l, "expected an expression, found " + describe(t));
  }

  ExprP pathExpr() {
    Loc l = cur().loc;
    auto e = mke(Expr::Path, l);
    for (;;) {
      PathSeg s;
      s.name = ident("a name");
      if (at("<"))
        attempt([&] {
          mark(p_, TightBefore | TightAfter);
          p_++;
          std::vector<TypeExprP> as;
          bool number = false;
          do {
            as.push_back(typeArg());
            number |= as.back()->kind == TypeExpr::Number;
          } while (innerComma());
          expectGt();
          // `f(i < 4, j > (k))` compares, `make<i32, 4>()` is a call.
          if (number && !isTypeish(s.name) && (as.back()->kind != TypeExpr::Number || !at("(")))
            return false;
          // After '>' these cannot continue a comparison.
          if (!at("(") && !at("::") && !at(",") && !at(")") && !at(";") && !(at("{") && (cur(1).is(".") || (cur(1).is("}") && isTypeish(s.name)))))
            return false;
          s.args = std::move(as);
          return true;
        });
      e->path.push_back(std::move(s));
      if (!accept("::"))
        break;
    }
    e->loc = l.to(prevLoc());
    if (at("{") && !noStruct_ && (cur(1).is(".") || cur(1).is("}"))) {
      auto t = std::make_unique<TypeExpr>();
      t->loc = e->loc;
      for (auto &s : e->path)
        t->path.push_back(s.name);
      t->args = std::move(e->path.back().args);
      auto lit = mke(Expr::StructLit, l);
      lit->type = std::move(t);
      fieldInits(*lit);
      return lit;
    }
    return e;
  }
  static bool isTypeish(const std::string &n) { return n[0] >= 'A' && n[0] <= 'Z'; }

  Diag &d_;
  std::vector<Token> t_;
  size_t marked_ = 0; // no marks from here on
  size_t p_ = 0;
  std::vector<std::pair<size_t, Token>> splits_;
  bool legacy_;         // the translation of a C header
  bool prelude_;        // may declare names that are keywords
  bool spawns_ = false; // saw 'spawn_scoped' since the enclosing block began
  std::set<size_t> notCast_; // '(' tokens already known not to start a cast
  int depth_ = 0;
};

} // namespace

ModuleAST parseModule(Diag &diag, uint32_t file, bool prelude, bool legacy, TokenLayout *layout) {
  Parser p(diag, file, prelude, legacy);
  ModuleAST m = p.run();
  if (layout)
    *layout = p.layout();
  m.file = file;
  return m;
}

} // namespace c30
