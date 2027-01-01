// 'c30c doc': documentation from the comments before exported declarations
// (RFC-0021 §11). Modules are parsed but not checked.
#include "driver/Build.h"
#include "driver/Tools.h"
#include "syntax/Format.h"
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>

namespace fs = std::filesystem;

namespace c30 {
namespace {

struct Item {
  std::string kind, name, anchor; // anchor: "Name" or "Type.member"
  std::string code;               // the declaration without its body
  std::string doc;                // Markdown
  std::vector<std::string> notes; // such as "Implements Comparable"
  std::vector<Item> members;      // methods, and fields or variants with a comment
};
struct Page {
  std::string module, doc;
  std::string file; // without its extension; no two are the same
  std::vector<Item> items;
};

// --- reading a module ---

class Reader {
public:
  Reader(Diag &d, uint32_t file) : src_(d.file(file).text), ast_(parseModule(d, file, true)) {
    Diag quiet;
    toks_ = lex(quiet, quiet.addFile("", src_), true);
  }

  Page run() {
    Page p;
    p.module = ast_.name;
    if (!toks_.empty() && toks_[0].is("module"))
      p.doc = docAt(0);
    for (auto &d : ast_.decls)
      decl(p, *d, "");
    for (auto &d : ast_.decls)
      impl(p, *d);
    return p;
  }

private:
  size_t tokenAt(uint32_t at) const {
    return std::lower_bound(toks_.begin(), toks_.end(), at, [](const Token &t, uint32_t x) { return t.loc.begin < x; }) - toks_.begin();
  }

  // The '///' and '/**' comments right before token i.
  std::string docAt(size_t i) const {
    size_t at = i ? toks_[i - 1].loc.end : 0, end = toks_[i].loc.begin;
    std::string out;
    while ((at = src_.find('/', at)) < end) {
      if (src_[at + 1] == '/') {
        size_t e = std::min(end, src_.find('\n', at));
        // Not those at the end of a line with code.
        bool doc = src_.compare(at, 3, "///") == 0 && src_[at + 3] != '/' &&
                   (!i || src_.find('\n', toks_[i - 1].loc.end) < at);
        if (doc) {
          at += 3;
          at += src_[at] == ' ';
          out += src_.substr(at, e - std::min(at, e)) + "\n";
        } else {
          out.clear();
        }
        at = e;
      } else {
        size_t b = at;
        int depth = 0;
        do {
          int d = src_.compare(at, 2, "/*") == 0 ? 1 : src_.compare(at, 2, "*/") == 0 ? -1 : 0;
          depth += d;
          at += d ? 2 : 1;
        } while (depth && at < end);
        out.clear();
        if (src_.compare(b, 3, "/**") || at - b < 5)
          continue;
        std::string text = src_.substr(b + 3, at - b - 5);
        for (size_t p = 0; p < text.size();) { // without the stars at the left
          size_t e = std::min(text.size(), text.find('\n', p)), q = std::min(e, text.find_first_not_of(" \t", p));
          if (q < e && text[q] == '*')
            q += q + 1 < e && text[q + 1] == ' ' ? 2 : 1;
          else if (p)
            q = std::min(q, p + 3);
          else if (q > p)
            q = p + 1;
          out += text.substr(q, e - std::min(q, e)) + "\n";
          p = e + 1;
        }
      }
    }
    while (!out.empty() && isspace((unsigned char)out.back()))
      out.pop_back();
    size_t b = out.find_first_not_of("\r\n");
    return b == std::string::npos ? "" : out.substr(b);
  }

  // The source between two offsets without comments.
  std::string text(uint32_t b, uint32_t e) const {
    std::string out;
    for (size_t i = tokenAt(b); i < toks_.size() && toks_[i].kind != Tok::End && toks_[i].loc.begin < e; i++) {
      if (!out.empty() && toks_[i].loc.begin > toks_[i - 1].loc.end) {
        auto gap = std::string_view(src_).substr(toks_[i - 1].loc.end, toks_[i].loc.begin - toks_[i - 1].loc.end);
        out += gap.find('\n') != gap.npos ? '\n' : ' ';
      }
      out += src_.substr(toks_[i].loc.begin, toks_[i].loc.end - toks_[i].loc.begin);
    }
    return out;
  }
  static std::string layout(const std::string &code) {
    Diag quiet;
    std::string out;
    if (!format(quiet, quiet.addFile("", code), out))
      out = code;
    while (!out.empty() && out.back() == '\n')
      out.pop_back();
    return out;
  }
  std::string signature(const Decl &f, uint32_t start) const {
    std::string s = text(start, f.body ? f.body->loc.begin : f.loc.end);
    while (!s.empty() && (isspace((unsigned char)s.back()) || s.back() == ';'))
      s.pop_back();
    return s + ";";
  }
  // The offset of the '{' that ends the head of a declaration.
  uint32_t brace(const Decl &d) const {
    size_t i = tokenAt(d.nameLoc.begin ? d.nameLoc.begin : d.loc.begin);
    while (i + 1 < toks_.size() && !toks_[i].is("{") && !toks_[i].is(";"))
      i++;
    return toks_[i].loc.begin;
  }

  static Item *find(Page &p, const std::string &name) {
    for (auto &i : p.items)
      if (i.name == name)
        return &i;
    return nullptr;
  }

  void decl(Page &p, const Decl &d, const std::string &when) {
    if (d.kind == Decl::ComptimeIf) {
      std::string cond = text(d.value->loc.begin, d.value->loc.end);
      std::string outer = when.empty() ? "" : when + " && ";
      for (auto &m : d.members)
        decl(p, *m, outer + cond);
      for (auto &m : d.elseMembers)
        decl(p, *m, outer + "!(" + cond + ")");
      return;
    }
    if (!d.exported || d.name.empty())
      return;
    Item i;
    i.name = i.anchor = d.name;
    // Inside 'comptime if ... else if' a declaration has no start of its own.
    i.doc = docAt(tokenAt(d.start));
    if (!when.empty())
      i.notes.push_back("Only if `" + when + "`");
    auto field = [&](const Field &f, const char *kind) {
      size_t t = tokenAt(f.loc.begin);
      if (!strcmp(kind, "field"))
        while (t && !toks_[t - 1].is(";") && !toks_[t - 1].is("{"))
          t--;
      Item m;
      m.kind = kind;
      m.name = f.name;
      m.anchor = d.name + "." + f.name;
      m.doc = docAt(t);
      if (!m.doc.empty())
        i.members.push_back(m);
      return t;
    };
    switch (d.kind) {
    case Decl::Fn:
      i.kind = d.isComptime ? "comptime function" : "function";
      i.code = layout(signature(d, d.start));
      break;
    case Decl::Struct: case Decl::RawUnion: {
      i.kind = d.kind == Decl::Struct ? "struct" : "union";
      if (d.opaque) {
        i.code = layout(text(d.start, d.end));
        break;
      }
      std::string s = text(d.start, brace(d)) + " {\n";
      bool hidden = false;
      for (auto &f : d.fields) {
        size_t t = f.isPrivate ? 0 : field(f, "field");
        if (f.isPrivate)
          hidden = true;
        else
          s += text(toks_[t].loc.begin, f.loc.end) + ";\n";
      }
      i.code = layout(s + (hidden ? "// and private fields\n}" : "}"));
      break;
    }
    case Decl::Enum: case Decl::Union:
      i.kind = d.kind == Decl::Enum ? "enum" : "union";
      for (auto &f : d.fields)
        field(f, "variant");
      i.code = layout(text(d.start, d.end));
      break;
    case Decl::Protocol: {
      i.kind = "protocol";
      std::string s = text(d.start, brace(d)) + " {\n";
      for (auto &m : d.members) {
        if (m->name == kRelease)
          continue;
        s += signature(*m, m->loc.begin) + "\n";
        Item f;
        f.kind = "function";
        f.name = m->name;
        f.anchor = d.name + "." + m->name;
        f.doc = docAt(tokenAt(m->loc.begin));
        if (!f.doc.empty())
          i.members.push_back(f);
      }
      i.code = layout(s + "}");
      break;
    }
    case Decl::Alias: case Decl::Const: case Decl::Static:
      i.kind = d.kind == Decl::Alias ? "type" : d.kind == Decl::Static ? "variable" : "constant";
      i.code = layout(text(d.start, d.end));
      break;
    default:
      return;
    }
    p.items.push_back(std::move(i));
  }

  // Methods belong to their type, and conformances to both sides.
  void impl(Page &p, const Decl &d) {
    if (d.kind == Decl::ComptimeIf) {
      for (auto *all : {&d.members, &d.elseMembers})
        for (auto &m : *all)
          impl(p, *m);
      return;
    }
    if (d.kind != Decl::Impl || !d.type)
      return;
    std::string target = text(d.type->loc.begin, d.type->loc.end);
    Item *type = d.type->kind == TypeExpr::Path ? find(p, d.type->path.back()) : nullptr;
    if (!d.protocol.empty()) {
      if (type)
        type->notes.push_back("Implements [`" + d.protocol + "`]");
      if (Item *i = find(p, d.protocol))
        i->notes.push_back("Implemented by " + (type ? "[`" + type->name + "`]" : "`" + target + "`"));
      return;
    }
    for (auto &f : d.members) {
      if (!f->exported || !type)
        continue;
      Item m;
      m.kind = "method";
      m.name = f->name;
      m.anchor = type->name + "." + f->name;
      m.code = layout(signature(*f, f->start));
      m.doc = docAt(tokenAt(f->start));
      // Methods for some instances only, as in `impl<T> Vec<T>`.
      if (!d.generics.empty() && target != type->name)
        m.notes.push_back("In `" + text(d.start, brace(d)) + "`");
      type->members.push_back(std::move(m));
    }
  }

  const std::string src_;
  ModuleAST ast_;
  std::vector<Token> toks_;
};

// --- writing ---

std::string escape(std::string_view s) {
  std::string out;
  for (char c : s)
    out += c == '<' ? "&lt;" : c == '>' ? "&gt;" : c == '&' ? "&amp;" : c == '"' ? "&quot;" : std::string(1, c);
  return out;
}

class Writer {
public:
  Writer(std::vector<Page> &pages, std::string title, bool html) : pages_(pages), title_(std::move(title)), html_(html) {
    for (auto &p : pages)
      for (auto &i : p.items) {
        names_[p.module + "." + i.name] = {&p, i.anchor};
        names_.insert({i.name, {&p, i.anchor}});
        for (auto &m : i.members)
          names_.insert({i.name + "::" + m.name, {&p, m.anchor}});
      }
    for (auto &p : pages)
      names_.insert({p.module, {&p, ""}});
  }

  std::vector<std::string> missing; // references to nothing

  static std::string fileOf(const Page &p, bool html) { return p.file + (html ? ".html" : ".md"); }
  // The same as a URL. File names can contain anything.
  static std::string urlOf(const Page &p, bool html) {
    std::string out;
    for (unsigned char c : fileOf(p, html)) {
      char hex[4];
      snprintf(hex, sizeof hex, "%%%02X", c);
      out += isalnum(c) || strchr("._-", c) ? std::string(1, (char)c) : hex;
    }
    return out;
  }

  std::string index() {
    page_ = nullptr; // names are looked up in `scope_`, but links start from here
    std::string out = html_ ? "<h1>" + escape(title_) + "</h1>\n" : "# " + title_ + "\n\n";
    if (html_)
      out += "<table>\n";
    for (auto &p : pages_) {
      scope_ = &p;
      std::string line = summary(p.doc);
      if (html_)
        out += "<tr><td><a href=\"" + urlOf(p, true) + "\"><code>" + escape(p.module) + "</code></a></td><td>" + inlines(line) + "</td></tr>\n";
      else
        out += "- [`" + p.module + "`](" + urlOf(p, false) + ")" + (line.empty() ? "" : ": " + inlines(line)) + "\n";
    }
    return html_ ? frame(title_, out + "</table>\n") : out;
  }

  std::string page(const Page &p) {
    page_ = scope_ = &p;
    std::string out;
    if (html_)
      out = "<h1><span class=\"kind\">module</span> " + escape(p.module) + "</h1>\n" + block(p.doc, 2);
    else
      out = "# " + p.module + "\n\n" + block(p.doc, 2);
    for (auto &i : p.items) {
      out += heading(2, i) + code(i.code) + notes(i) + block(i.doc, 3);
      for (auto &m : i.members) {
        out += heading(3, m);
        if (!m.code.empty())
          out += code(m.code);
        out += notes(m) + block(m.doc, 4);
      }
    }
    while (!html_ && out.ends_with("\n\n"))
      out.pop_back();
    return html_ ? frame(p.module, out) : out;
  }

private:
  std::string heading(int level, const Item &i) const {
    std::string n = std::to_string(level);
    if (html_)
      return "<h" + n + " id=\"" + i.anchor + "\"><span class=\"kind\">" + i.kind + "</span> <a href=\"#" + i.anchor + "\">" + i.name + "</a></h" + n + ">\n";
    return std::string(level, '#') + " <a id=\"" + i.anchor + "\"></a>" + i.kind + " `" + i.name + "`\n\n";
  }

  std::string notes(const Item &i) {
    if (i.notes.empty())
      return "";
    std::string line;
    for (auto &n : i.notes)
      line += (line.empty() ? "" : " ") + inlines(n) + ".";
    return html_ ? "<p class=\"notes\">" + line + "</p>\n" : line + "\n\n";
  }

  std::string code(const std::string &c) const {
    return html_ ? "<pre><code>" + highlight(c) + "</code></pre>\n" : "```c\n" + c + "\n```\n\n";
  }

  std::string link(const std::string &name) const {
    auto it = names_.find(name);
    // What the module itself declares comes first.
    if (scope_ && name.find('.') == std::string::npos) {
      auto own = names_.find(scope_->module + "." + name.substr(0, name.find("::")));
      if (own != names_.end()) {
        size_t sep = name.find("::");
        if (sep == std::string::npos)
          it = own;
        else if (it != names_.end() && it->second.first != scope_)
          for (auto &i : scope_->items)
            for (auto &m : i.members)
              if (i.name + "::" + m.name == name)
                return url(*scope_, m.anchor);
      }
    }
    if (it == names_.end())
      return "";
    auto &[p, anchor] = it->second;
    return url(*p, anchor);
  }
  std::string url(const Page &p, const std::string &anchor) const {
    if (&p == page_)
      return "#" + anchor;
    return urlOf(p, html_) + (anchor.empty() ? "" : "#" + anchor);
  }

  // CC30 code as HTML, with links to what it mentions.
  std::string highlight(const std::string &c) const {
    Diag quiet;
    std::string out;
    size_t at = 0;
    auto gap = [&](size_t end) {
      std::string g = c.substr(at, end - at);
      out += g.find('/') == std::string::npos ? g : "<i>" + escape(g) + "</i>";
      at = end;
    };
    auto toks = lex(quiet, quiet.addFile("", c), true);
    if (quiet.errors())
      return escape(c);
    for (size_t i = 0; i < toks.size(); i++) {
      auto &t = toks[i];
      if (t.kind == Tok::End)
        break;
      gap(t.loc.begin);
      std::string s = escape(std::string_view(c).substr(at, t.loc.end - at));
      at = t.loc.end;
      bool attr = i && toks[i - 1].is("@");
      std::string to = t.kind == Tok::Ident && !attr && !(i && toks[i - 1].is(".")) && isupper((unsigned char)t.text[0]) ? link(t.text) : "";
      if (t.kind == Tok::Keyword || t.is("@") || attr)
        out += "<b>" + s + "</b>";
      else if (t.kind == Tok::Str || t.kind == Tok::Char)
        out += "<q>" + s + "</q>";
      else if (!to.empty())
        out += "<a href=\"" + to + "\">" + s + "</a>";
      else
        out += s;
    }
    gap(c.size());
    return out;
  }

  // --- Markdown ---

  static std::string summary(const std::string &doc) { // its first paragraph
    std::string s = doc.substr(0, doc.find("\n\n"));
    std::replace(s.begin(), s.end(), '\n', ' ');
    return s;
  }

  // Text within a paragraph. In Markdown output only references change.
  std::string inlines(const std::string &s) {
    std::string out;
    auto plain = [&](const std::string &x) { out += html_ ? escape(x) : x; };
    for (size_t i = 0; i < s.size();) {
      if (s[i] == '\\' && i + 1 < s.size() && ispunct((unsigned char)s[i + 1])) {
        plain(s.substr(html_ ? i + 1 : i, html_ ? 1 : 2));
        i += 2;
        continue;
      }
      if (s.compare(i, 2, "[`") == 0) { // [`name`], unless it is [`name`](url)
        size_t e = s.find("`]", i);
        if (e != std::string::npos && (e + 2 >= s.size() || s[e + 2] != '(')) {
          std::string name = s.substr(i + 2, e - i - 2), to = link(name);
          if (to.empty() && name.ends_with("()"))
            to = link(name.substr(0, name.size() - 2));
          if (to.empty())
            missing.push_back(scope_->module + ": '" + name + "'");
          std::string shown = html_ ? "<code>" + escape(name) + "</code>" : "`" + name + "`";
          out += to.empty() ? shown : html_ ? "<a href=\"" + to + "\">" + shown + "</a>" : "[" + shown + "](" + to + ")";
          i = e + 2;
          continue;
        }
      }
      if (s[i] == '`') {
        size_t n = s.find_first_not_of('`', i) - i;
        size_t e = n < s.size() ? s.find(std::string(n, '`'), i + n) : std::string::npos;
        if (e != std::string::npos) {
          std::string c = s.substr(i + n, e - i - n);
          out += html_ ? "<code>" + escape(c) + "</code>" : s.substr(i, e + n - i);
          i = e + n;
          continue;
        }
      }
      if (html_ && s[i] == '[') {
        size_t m = s.find("](", i), e = m == std::string::npos ? m : s.find(')', m);
        if (e != std::string::npos && s.find('[', i + 1) > m) {
          std::string url = s.substr(m + 2, e - m - 2);
          size_t colon = url.find(':');
          bool safe = colon == std::string::npos || url.find('/') < colon || url.rfind("http", 0) == 0 || url.rfind("mailto:", 0) == 0;
          if (safe) {
            std::string label = inlines(s.substr(i + 1, m - i - 1));
            out += "<a href=\"" + escape(url) + "\">" + label + "</a>";
            i = e + 1;
            continue;
          }
        }
      }
      if (html_ && (s[i] == '*' || s[i] == '_')) {
        bool word = i && isalnum((unsigned char)s[i - 1]);
        size_t n = i + 1 < s.size() && s[i + 1] == s[i] ? 2 : 1;
        size_t e = s.find(std::string(n, s[i]), i + n);
        if (!word && e != std::string::npos && e > i + n && !isspace((unsigned char)s[i + n]) && !isspace((unsigned char)s[e - 1]) &&
            (e + n >= s.size() || !isalnum((unsigned char)s[e + n]))) {
          const char *tag = n == 2 ? "strong" : "em";
          out += std::string("<") + tag + ">" + inlines(s.substr(i + n, e - i - n)) + "</" + tag + ">";
          i = e + n;
          continue;
        }
      }
      plain(s.substr(i++, 1));
    }
    return out;
  }

  // A whole comment. Its headings become smaller than `level`.
  std::string block(const std::string &doc, int level) {
    if (doc.empty())
      return "";
    std::vector<std::string> lines;
    for (size_t p = 0; p <= doc.size();) {
      size_t e = std::min(doc.size(), doc.find('\n', p));
      lines.push_back(doc.substr(p, e - p));
      p = e + 1;
    }
    auto trim = [](const std::string &s) {
      size_t b = s.find_first_not_of(" \t\r");
      return b == std::string::npos ? "" : s.substr(b, s.find_last_not_of(" \t\r") + 1 - b);
    };
    auto hashes = [](const std::string &s) { // of a heading, or 0
      size_t n = s.find_first_not_of('#');
      return n != std::string::npos && n && n <= 6 && s[n] == ' ' ? (int)n : 0;
    };
    auto bullet = [](const std::string &s) { // length of "- " or "12. "
      if (s.size() > 1 && strchr("-*+", s[0]) && s[1] == ' ')
        return (size_t)2;
      size_t n = s.find_first_not_of("0123456789");
      return n && n != std::string::npos && s.compare(n, 2, ". ") == 0 ? n + 2 : 0;
    };
    std::string out, para, list;
    auto flush = [&] {
      if (!para.empty())
        out += (list.empty() ? "<p>" : "<li>") + inlines(para) + (list.empty() ? "</p>\n" : "</li>\n");
      para.clear();
    };
    auto endList = [&] {
      flush();
      if (!list.empty())
        out += "</" + list + ">\n";
      list.clear();
    };
    for (size_t i = 0; i < lines.size(); i++) {
      std::string s = trim(lines[i]);
      if (s.rfind("```", 0) == 0) {
        size_t indent = lines[i].find('`');
        std::string lang = trim(s.substr(3)), c;
        for (i++; i < lines.size() && trim(lines[i]).rfind("```", 0); i++) {
          size_t skip = std::min(lines[i].find_first_not_of(' '), indent);
          c += lines[i].substr(std::min(skip, lines[i].size())) + "\n";
        }
        if (html_) {
          endList();
          bool ours = lang.empty() || lang == "c" || lang == "c30";
          out += "<pre><code>" + (ours ? highlight(c) : escape(c)) + "</code></pre>\n";
        } else {
          out += "```" + lang + "\n" + c + "```\n";
        }
      } else if (!html_) {
        int n = hashes(s);
        out += n ? std::string(std::min(6, n + level - 1), '#') + " " + inlines(trim(s.substr(n))) : inlines(lines[i]);
        out += '\n';
      } else if (int n = hashes(s)) {
        endList();
        std::string tag = "h" + std::to_string(std::min(6, n + level - 1));
        out += "<" + tag + ">" + inlines(trim(s.substr(n))) + "</" + tag + ">\n";
      } else if (s.empty()) {
        size_t next = i + 1;
        while (next < lines.size() && trim(lines[next]).empty())
          next++;
        if (next < lines.size() && bullet(trim(lines[next])))
          flush();
        else
          endList();
      } else if (size_t b = bullet(s)) {
        std::string tag = isdigit((unsigned char)s[0]) ? "ol" : "ul";
        flush();
        if (list != tag) {
          endList();
          out += "<" + tag + ">\n";
          list = tag;
        }
        para = s.substr(b);
      } else {
        para += (para.empty() ? "" : "\n") + s;
      }
    }
    endList();
    return html_ ? out : out + "\n";
  }

  std::string frame(const std::string &title, const std::string &body) const {
    std::string nav = "<a class=\"home\" href=\"index.html\">" + escape(title_) + "</a>\n";
    for (auto &p : pages_) {
      nav += "<a href=\"" + urlOf(p, true) + "\"" + (&p == page_ ? " aria-current=\"page\"" : "") + ">" + escape(p.module) + "</a>\n";
      if (&p == page_)
        for (auto &i : p.items)
          nav += "<a class=\"item\" href=\"#" + i.anchor + "\">" + i.name + "</a>\n";
    }
    return "<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n<meta charset=\"utf-8\">\n"
           "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n<title>" + escape(title) + "</title>\n<style>\n" + kStyle +
           "</style>\n</head>\n<body>\n<nav>\n" + nav + "</nav>\n<main>\n" + body + "</main>\n</body>\n</html>\n";
  }

  static constexpr const char *kStyle = R"(:root { color-scheme: light dark; --bg: #fff; --fg: #1d2126; --soft: #5d6671; --box: #f4f5f7; --line: #dfe2e6; --link: #0b57b5; --key: #7a2c8f; --text: #1f6f3d; }
@media (prefers-color-scheme: dark) { :root { --bg: #15181c; --fg: #e3e6ea; --soft: #9aa4af; --box: #1f2429; --line: #31383f; --link: #7db4f5; --key: #d29be4; --text: #8fd0a4; } }
* { box-sizing: border-box; }
body { margin: 0; display: flex; background: var(--bg); color: var(--fg); font: 16px/1.55 system-ui, sans-serif; }
nav { flex: 0 0 15rem; height: 100vh; position: sticky; top: 0; overflow-y: auto; padding: 1.5rem 1rem; border-right: 1px solid var(--line); }
nav a { display: block; padding: .15rem .5rem; color: var(--fg); overflow-wrap: anywhere; }
nav .home { font-weight: 600; margin-bottom: .75rem; }
nav .item { padding-left: 1.5rem; font-size: .875rem; color: var(--soft); }
nav [aria-current] { background: var(--box); border-radius: 4px; }
main { flex: 1; min-width: 0; max-width: 54rem; padding: 1.5rem 2.5rem 6rem; }
a { color: var(--link); text-decoration: none; }
a:hover { text-decoration: underline; }
h1 { font-size: 1.75rem; }
h2 { font-size: 1.3rem; margin: 2.75rem 0 .75rem; padding-top: 1rem; border-top: 1px solid var(--line); }
h3 { font-size: 1.05rem; margin: 1.75rem 0 .5rem; }
h4, h5, h6 { font-size: 1rem; margin: 1.25rem 0 .5rem; }
h2 a, h3 a { color: inherit; }
.kind { color: var(--soft); font-weight: 400; }
.notes { color: var(--soft); font-size: .9rem; }
code, pre { font: .875rem/1.5 ui-monospace, Menlo, Consolas, monospace; }
code { background: var(--box); border-radius: 4px; padding: .1em .3em; }
pre { background: var(--box); border-radius: 6px; padding: .8rem 1rem; overflow-x: auto; }
pre code { padding: 0; }
pre b { color: var(--key); font-weight: 400; }
pre q { color: var(--text); quotes: none; }
pre i { color: var(--soft); }
td { padding: .35rem 1.5rem .35rem 0; vertical-align: top; }
@media (max-width: 45rem) { body { display: block; } nav { height: auto; max-height: 40vh; position: static; border-right: 0; border-bottom: 1px solid var(--line); } main { padding: 1rem; } }
)";

  std::vector<Page> &pages_;
  const std::string title_;
  const bool html_;
  const Page *page_ = nullptr, *scope_ = nullptr;
  std::map<std::string, std::pair<const Page *, std::string>> names_;
};

} // namespace

int docCommand(const std::vector<std::string> &args) {
  bool html = true, open = false;
  std::string dir = "target/doc", title = "Modules";
  std::vector<std::string> files;
  for (size_t i = 0; i < args.size(); i++) {
    const std::string &a = args[i];
    std::error_code ec;
    if (a == "--open") {
      open = true;
    } else if (a == "--format=markdown" || a == "--format=html") {
      html = a == "--format=html";
    } else if (a == "-o" && i + 1 < args.size()) {
      dir = args[++i];
    } else if (a[0] == '-') {
      fprintf(stderr, "error: unknown option '%s'; 'c30c doc' has --format=html, --format=markdown, --open and -o <dir>\n", a.c_str());
      return 2;
    } else if (fs::is_directory(a, ec)) {
      for (auto &f : sourcesIn(a))
        files.push_back(f);
    } else {
      files.push_back(a);
    }
  }
  if (files.empty()) {
    Project p;
    if (!openProject(p, {Resolve::Ignore, false, {}}))
      return 1;
    title = p.manifest.name;
    files = sourcesIn("src");
  }

  Diag diag;
  std::vector<Page> pages;
  for (auto &f : files) {
    std::ifstream in(f, std::ios::binary);
    if (!in) {
      fprintf(stderr, "error: cannot read %s\n", f.c_str());
      return 1;
    }
    std::string text(std::istreambuf_iterator<char>(in), {});
    Page p = Reader(diag, diag.addFile(f, text)).run();
    if (p.module.empty())
      p.module = fs::path(f).stem().string();
    if (!p.items.empty() || !p.doc.empty())
      pages.push_back(std::move(p));
  }
  if (diag.errors()) {
    diag.flush();
    return 1;
  }
  std::sort(pages.begin(), pages.end(), [](const Page &a, const Page &b) { return a.module < b.module; });
  std::set<std::string> used = {html ? "index" : "readme"}; // some file systems ignore case
  for (auto &p : pages) {
    auto lower = [](std::string s) {
      for (char &c : s)
        c = (char)tolower((unsigned char)c);
      return s;
    };
    p.file = p.module;
    for (int n = 2; !used.insert(lower(p.file)).second; n++)
      p.file = p.module + "-" + std::to_string(n);
  }

  Writer w(pages, title, html);
  std::error_code ec;
  fs::create_directories(dir, ec);
  auto write = [&](const std::string &name, const std::string &text) {
    std::ofstream out(fs::path(dir) / name, std::ios::binary);
    out << text;
    if (out.flush())
      return true;
    fprintf(stderr, "error: cannot write %s/%s\n", dir.c_str(), name.c_str());
    return false;
  };
  std::string index = html ? "index.html" : "README.md";
  for (auto &p : pages)
    if (!write(Writer::fileOf(p, html), w.page(p)))
      return 1;
  if (!write(index, w.index()))
    return 1;
  std::sort(w.missing.begin(), w.missing.end());
  w.missing.erase(std::unique(w.missing.begin(), w.missing.end()), w.missing.end());
  for (auto &m : w.missing)
    fprintf(stderr, "warning: %s is not an exported declaration\n", m.c_str());
  std::string at = (fs::path(dir) / index).string();
  printf("%s\n", at.c_str());
  if (open) {
#ifdef __APPLE__
    const char *opener = "open";
#else
    const char *opener = "xdg-open";
#endif
    fflush(stdout);
    if (spawn({opener, at})) {
      fprintf(stderr, "error: '%s' could not open it\n", opener);
      return 1;
    }
  }
  return 0;
}

} // namespace c30
