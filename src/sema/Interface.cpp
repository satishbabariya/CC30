// Module interface files, `.c30i` (RFC-0021 §7.2).
//
// An interface is CC30 source with everything that other modules need to
// compile: what the module exports, the private declarations that this depends
// on, and the bodies of generic and comptime functions. Other functions have no
// body and variables no value.
//
// Comments that start with "//@" say where the text comes from, so that panic
// messages and debuggers name the original file: "//@ path" on the first line,
// and "//@ 12" before text that starts on line 12.
#include "sema/Program.h"
#include "syntax/Lexer.h"
#include <algorithm>

namespace c30 {
namespace {

class Writer {
public:
  Writer(Diag &d, Module *m) : d_(d), m_(m), src_(d.file(m->ast.file).text) {
    Diag quiet;
    toks_ = lex(quiet, quiet.addFile(m->path, src_),
                std::any_of(m->imports.begin(), m->imports.end(), [](Module *i) { return i->isLegacy; }));
  }

  std::string run() {
    for (auto &d : m_->ast.decls)
      if (d->name.size())
        own_.insert(d->name);
    // What is needed grows with what was found to be needed.
    for (bool more = true; more;) {
      more = false;
      for (auto &d : m_->ast.decls)
        if (!d->shared && wanted(*d)) {
          more = d->shared = true;
          decl(*d);
        }
      for (auto &d : m_->ast.decls)
        if (d->shared && d->kind == Decl::Impl)
          for (auto &f : d->members)
            if (!f->shared && (f->exported || !d->protocol.empty() || kImplicit.count(f->name) || used_.count(f->name))) {
              more = f->shared = true;
              function(*f, generic(*d));
            }
    }
    std::string out = "//@ " + m_->path + "\n";
    if (!m_->name.empty())
      out += "module " + m_->name + ";\n";
    for (auto *i : m_->imports)
      out += i->isLegacy ? "import legacy \"" + i->path.substr(1, i->path.size() - 2) + "\";\n" : "import " + i->name + ";\n";
    std::vector<Decl *> all;
    for (auto &d : m_->ast.decls)
      if (d->shared)
        all.push_back(d.get());
    std::sort(all.begin(), all.end(), [](Decl *a, Decl *b) { return a->start < b->start; });
    for (auto *d : all)
      out += "\n" + decl(*d);
    return out;
  }

private:
  // Methods that the language calls by itself.
  inline static const std::set<std::string> kImplicit = {"drop", "as_slice", "as_mut_slice"};

  static bool generic(const Decl &d) {
    return !d.generics.empty() || std::any_of(d.params.begin(), d.params.end(), [](const Param &p) { return p.isComptime; });
  }
  bool wanted(const Decl &d) const {
    switch (d.kind) {
    case Decl::ComptimeIf: case Decl::ComptimeBlock:
      return false;
    case Decl::Init:
      return true;
    case Decl::Impl: { // needed wherever both the type and the protocol are
      auto known = [&](const std::string &n) { return !own_.count(n) || used_.count(n); };
      return (d.protocol.empty() || known(d.protocol)) && known(d.type->kind == TypeExpr::Path ? d.type->path.back() : "");
    }
    default:
      return !d.attr("test") && (d.exported || used_.count(d.name));
    }
  }

  // The tokens from `b` to `e`. With `exact`, every token keeps its line and column.
  std::string text(uint32_t b, uint32_t e, bool exact) {
    std::string out;
    uint32_t at = b;
    auto it = std::lower_bound(toks_.begin(), toks_.end(), b, [](const Token &t, uint32_t x) { return t.loc.begin < x; });
    if (exact) {
      unsigned line, col;
      d_.lineCol({m_->ast.file, b, b}, line, col);
      out = "//@ " + std::to_string(line) + "\n" + std::string(col - 1, ' ');
    }
    for (; it != toks_.end() && it->kind != Tok::End && it->loc.begin < e; ++it) {
      bool newline = false, gap = false;
      for (uint32_t i = at; i < it->loc.begin; i++) {
        char c = src_[i];
        gap = true;
        newline |= c == '\n';
        if (exact)
          out += c == '\n' || c == '\t' ? c : ' '; // comments become spaces
      }
      if (!exact && gap)
        out += newline ? "\n" : " ";
      if (!exact && newline && !it->is("}"))
        out += "    ";
      out += src_.substr(it->loc.begin, it->loc.end - it->loc.begin);
      at = it->loc.end;
      if (it->kind == Tok::Ident)
        used_.insert(it->text);
    }
    return out;
  }

  std::string function(const Decl &f, bool inGeneric) {
    if (!f.body)
      return text(f.start, f.end, false) + "\n";
    if (inGeneric || f.isComptime || generic(f))
      return text(f.start, f.end, true) + "\n//@ 0\n";
    return text(f.start, f.body->loc.begin, false) + ";\n";
  }

  std::string decl(const Decl &d) {
    switch (d.kind) {
    case Decl::Init:
      return "init;\n";
    case Decl::Fn:
      return function(d, false);
    case Decl::Static:
      if (!d.isExtern)
        return text(d.start, d.nameLoc.end, false) + ";\n";
      break;
    case Decl::Impl: {
      auto open = std::find_if(toks_.begin(), toks_.end(), [&](const Token &t) { return t.loc.begin >= d.type->loc.end && t.is("{"); });
      std::string out = text(d.start, open->loc.end, false) + "\n";
      for (auto &f : d.members)
        if (f->shared)
          out += function(*f, generic(d));
      return out + "}\n";
    }
    default:
      break;
    }
    return text(d.start, d.end, false) + "\n";
  }

  Diag &d_;
  Module *m_;
  const std::string &src_;
  std::vector<Token> toks_;
  std::set<std::string> used_, own_;
};

} // namespace

std::string interfaceOf(Diag &d, Module *m) { return Writer(d, m).run(); }

} // namespace c30
