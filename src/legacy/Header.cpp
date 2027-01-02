// A header is given to clang, whose JSON syntax tree is translated into the
// source text of a CC30 module. Anything CC30 cannot express is left out and
// remembered, so that using it can be explained.
#include "legacy/Header.h"
#include "syntax/Lexer.h"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <llvm/Support/JSON.h>
#include <optional>
#include <set>
#include <spawn.h>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

namespace c30 {
namespace {

namespace fs = std::filesystem;
namespace json = llvm::json;

// What clang calls the lines that evaluate macros.
const char kProbe[] = "c30-macros";

// C names that always mean the same CC30 type.
static const std::map<std::string, std::string> kSizes = {
    {"int64_t", "i64"}, {"uint64_t", "u64"}, {"__int64_t", "i64"}, {"__uint64_t", "u64"},
    // The same on every target, whatever C makes them from.
    {"size_t", "usize"}, {"ssize_t", "isize"}, {"ptrdiff_t", "isize"}, {"intptr_t", "isize"}, {"uintptr_t", "usize"}};

struct TempDir {
  std::string path;
  TempDir() {
    std::string t = (fs::temp_directory_path() / "c30h-XXXXXX").string();
    if (mkdtemp(t.data()))
      path = t;
  }
  ~TempDir() {
    std::error_code ec;
    if (!path.empty())
      fs::remove_all(path, ec);
  }
};

std::string slurp(const std::string &p) {
  std::ifstream f(p, std::ios::binary);
  std::stringstream s;
  s << f.rdbuf();
  return s.str();
}

// Runs a command with its output in files. -1 if it cannot be started.
int run(const std::vector<std::string> &args, const std::string &out, const std::string &err) {
  std::vector<char *> argv;
  for (auto &a : args)
    argv.push_back(const_cast<char *>(a.c_str()));
  argv.push_back(nullptr);
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addopen(&fa, 1, out.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  posix_spawn_file_actions_addopen(&fa, 2, err.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  pid_t pid;
  int e = posix_spawnp(&pid, argv[0], &fa, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&fa);
  if (e)
    return -1;
  int st;
  while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
  }
  return WIFEXITED(st) ? WEXITSTATUS(st) : 128;
}

std::string str(const json::Object &o, llvm::StringRef k) {
  auto s = o.getString(k);
  return s ? s->str() : "";
}
bool flag(const json::Object &o, llvm::StringRef k) { return o.getBoolean(k).value_or(false); }
template <class F> void each(const json::Object &o, F f) {
  if (auto *in = o.getArray("inner"))
    for (auto &x : *in)
      if (auto *c = x.getAsObject())
        f(*c);
}

// A C type, reduced to what CC30 can say about it.
struct CType {
  enum Kind { Bad, Void, Scalar, Record, Ptr, Array, Fn } k = Bad;
  std::string text; // Scalar: its name here; Bad: what it is
  int record = -1;
  std::vector<CType> sub; // Ptr, Array: element; Fn: result, then parameters
  uint64_t count = 0;
  bool variadic = false;
};
CType bad(std::string why) {
  CType t;
  t.text = std::move(why);
  return t;
}
CType wrap(CType::Kind k, CType of, uint64_t n = 0) {
  CType t;
  t.k = k;
  t.sub.push_back(std::move(of));
  t.count = n;
  return t;
}

class Translator {
public:
  Translator(Header &h, bool apple) : H(h), apple_(apple) {}

  void unit(const json::Object &tu) {
    each(tu, [&](const json::Object &d) { first(d); });
    for (auto *e : enums_)
      enums(*e);
    for (auto &[name, f] : fns_)
      function(name, *f);
    for (auto &[name, v] : vars_)
      variable(name, *v);
    for (size_t i = 0; i < records_.size(); i++)
      record(i);
    for (auto &[name, t] : typedefs_)
      alias(name, t);
  }

  void string(const std::string &name, const std::string &text) { constant(name, "string", text); }
  void real(const std::string &name, const std::string &text) { constant(name, "f64", text); }
  // A macro that is another name for a function or variable, such as `stdout` on macOS.
  void renamed(const std::string &name, const std::string &of) {
    if (declared_.count(safe(name)))
      return;
    if (auto v = vars_.find(of); v != vars_.end())
      variable(name, *v->second);
    else if (auto f = fns_.find(of); f != fns_.end())
      function(name, *f->second);
  }
  void skip(const std::string &name, const std::string &why) {
    if (!declared_.count(name))
      H.skipped.insert({name, why});
  }

private:
  struct Rec {
    std::string name;
    const json::Object *def = nullptr; // null while incomplete
    bool isUnion = false, aligned = false;
  };

  // Names that mean something else in CC30 get a trailing underscore.
  static std::string safe(const std::string &n) {
    static const std::set<std::string> kTypes = {"i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64", "usize", "isize", "f32", "f64", "string"};
    return isKeyword(n) || kTypes.count(n) ? n + "_" : n;
  }

  // --- pass 1: names of types ---

  int rec(const json::Object &d) {
    std::string id = str(d, "id"), name = str(d, "name");
    int i;
    if (auto it = ids_.find(id); it != ids_.end()) {
      i = it->second;
    } else if (auto tag = tags_.find(name); !name.empty() && tag != tags_.end()) {
      i = tag->second;
    } else {
      i = records_.size();
      records_.push_back({name, nullptr, str(d, "tagUsed") == "union"});
      if (!name.empty())
        tags_[name] = i;
    }
    ids_[id] = i;
    if (flag(d, "completeDefinition"))
      records_[i].def = &d;
    return i;
  }
  void first(const json::Object &d) {
    std::string kind = str(d, "kind"), name = str(d, "name");
    if (kind == "RecordDecl") {
      rec(d);
      nested(d);
    } else if (kind == "EnumDecl") {
      enumType(d);
    } else if (kind == "TypedefDecl") {
      std::string of;
      if (auto *t = d.getObject("type"))
        of = str(*t, "qualType");
      if (of != "struct " + name && of != "union " + name)
        ordinary_.insert(name);
      bool aligned = false, owned = false; // no type can say `aligned`
      each(d, [&](const json::Object &a) {
        aligned |= str(a, "kind") == "AlignedAttr";
        owned |= a.getObject("ownedTagDecl") != nullptr;
      });
      if (aligned && !owned)
        of = "over-aligned " + of;
      typedefs_[name] = of;
      each(d, [&](const json::Object &t) { // typedef struct { ... } name;
        auto *o = t.getObject("ownedTagDecl");
        if (!o)
          return;
        if (auto e = enumIds_.find(str(*o, "id")); e != enumIds_.end())
          enumTypes_.insert({name, e->second});
        auto it = ids_.find(str(*o, "id"));
        if (it != ids_.end())
          records_[it->second].aligned |= aligned;
        if (it != ids_.end() && records_[it->second].name.empty()) {
          records_[it->second].name = name;
          tags_.insert({name, it->second});
        }
      });
    } else if (kind == "FunctionDecl") {
      fns_[name] = &d; // the last one knows the symbol's final name
      ordinary_.insert(name);
    } else if (kind == "VarDecl") {
      vars_[name] = &d;
      ordinary_.insert(name);
    }
  }
  // Structs declared inside others. C puts them all in one scope.
  void nested(const json::Object &d) {
    each(d, [&](const json::Object &c) {
      if (str(c, "kind") == "RecordDecl") {
        rec(c);
        nested(c);
      } else if (str(c, "kind") == "EnumDecl") {
        enumType(c);
      }
    });
  }
  // Every enum is an i32 here, and its values are constants: C code may store
  // any number in one, which a CC30 enum would not survive.
  void enumType(const json::Object &d) {
    enums_.push_back(&d);
    bool plain = !d.getObject("fixedUnderlyingType");
    each(d, [&](const json::Object &c) {
      plain &= str(c, "kind") != "PackedAttr" && str(c, "kind") != "AlignedAttr";
      if (str(c, "kind") != "EnumConstantDecl")
        return;
      ordinary_.insert(str(c, "name"));
      if (auto *t = c.getObject("type")) // wider when a value needs it
        plain &= str(*t, "qualType") == "int" || str(*t, "qualType") == "unsigned int";
    });
    enumIds_[str(d, "id")] = plain;
    if (std::string n = str(d, "name"); !n.empty())
      enumTypes_[n] = plain;
  }

  // --- types ---

  // Parses what clang prints for a type, such as `int (*)(const char *, ...)`.
  struct Spelling {
    const std::string &s;
    size_t p = 0;
    void space() {
      while (p < s.size() && s[p] == ' ')
        p++;
    }
    bool take(const char *t) {
      space();
      size_t n = strlen(t);
      if (s.compare(p, n, t))
        return false;
      p += n;
      return true;
    }
    std::string word() {
      space();
      size_t b = p;
      while (p < s.size() && (isalnum((unsigned char)s[p]) || s[p] == '_' || s[p] == '$'))
        p++;
      return s.substr(b, p - b);
    }
  };
  static bool qualifier(const std::string &w) {
    return w == "const" || w == "volatile" || w == "restrict" || w == "__restrict" || w == "_Nonnull" || w == "_Nullable" ||
           w == "_Null_unspecified";
  }

  CType type(const std::string &s, int unnamed = -1, int depth = 0) {
    Spelling c{s};
    CType t = declared(c, unnamed, depth);
    c.space();
    return c.p == s.size() || t.k == CType::Bad ? t : bad("the type '" + s + "'");
  }

  CType declared(Spelling &c, int unnamed, int depth) {
    if (depth > 64)
      return bad("a deeply nested type");
    std::string base;
    CType t;
    bool found = false;
    for (;;) {
      size_t at = c.p;
      std::string w = c.word();
      if (w.empty())
        break;
      if (qualifier(w))
        continue;
      if (w == "_Atomic") // also _Atomic(T)
        return bad("an _Atomic type");
      if (w == "struct" || w == "union" || w == "enum") {
        std::string tag = c.word();
        // `union Outer::(anonymous at file:3:5)`
        while (c.take("::"))
          c.word();
        c.space();
        if (c.p < c.s.size() && c.s[c.p] == '(' && (c.s.compare(c.p, 8, "(unnamed") == 0 || c.s.compare(c.p, 10, "(anonymous") == 0)) {
          c.p = c.s.find(')', c.p);
          if (c.p == std::string::npos)
            return bad("an unnamed type");
          c.p++;
          tag.clear();
        }
        found = true;
        if (w == "enum") {
          t = scalar("int");
          if (auto e = enumTypes_.find(tag); e != enumTypes_.end() && !e->second)
            t = bad("an enum that is not as large as an int");
          continue;
        }
        t.k = CType::Record;
        if (auto it = tags_.find(tag); !tag.empty() && it != tags_.end())
          t.record = it->second;
        else if (tag.empty() && unnamed >= 0)
          t.record = unnamed;
        else
          t = wrap(CType::Void, {}); // only ever seen behind a pointer
        continue;
      }
      static const std::set<std::string> kWords = {"char", "short", "int", "long", "signed", "unsigned", "float", "double", "_Bool", "bool", "void"};
      if (kWords.count(w)) {
        base += (base.empty() ? "" : " ") + w;
        continue;
      }
      if (found || !base.empty()) {
        c.p = at;
        break;
      }
      found = true;
      if (auto it = kSizes.find(w); it != kSizes.end()) {
        t.k = CType::Scalar;
        t.text = it->second;
      } else if (auto td = typedefs_.find(w); td != typedefs_.end()) {
        auto tag = tags_.find(w);
        if (td->second == "struct " + w || td->second == "union " + w) {
          if (tag == tags_.end()) {
            t = bad("the type '" + w + "'");
          } else {
            t.k = CType::Record;
            t.record = tag->second;
          }
        } else {
          t = type(td->second, -1, depth + 1);
        }
      } else {
        t = bad("the type '" + w + "'");
      }
    }
    if (!base.empty()) {
      t = scalar(base);
    } else if (!found) {
      return bad("the type '" + c.s + "'");
    }
    return suffix(c, std::move(t), depth);
  }

  static CType scalar(const std::string &words) {
    // `char` is u8 whatever its sign in C, because that is what strings are made
    // of. `long` is as wide as a pointer, and size_t is an unsigned long.
    static const std::map<std::string, std::string> kScalars = {
        {"char", "u8"}, {"signed char", "i8"}, {"unsigned char", "u8"},
        {"short", "i16"}, {"unsigned short", "u16"}, {"int", "i32"}, {"unsigned int", "u32"}, {"unsigned", "u32"},
        {"long", "isize"}, {"unsigned long", "usize"}, {"long long", "i64"}, {"unsigned long long", "u64"},
        {"float", "f32"}, {"double", "f64"}, {"_Bool", "bool"}, {"bool", "bool"}};
    CType t;
    if (words == "void") {
      t.k = CType::Void;
      return t;
    }
    auto it = kScalars.find(words);
    if (it == kScalars.end())
      return bad("the type '" + words + "'");
    t.k = CType::Scalar;
    t.text = it->second;
    return t;
  }

  // What follows the base type: pointers, then `(*)`, `[n]` and parameters.
  CType suffix(Spelling &c, CType t, int depth) {
    if (depth > 64)
      return bad("a deeply nested type");
    for (;;) {
      if (c.take("*")) {
        t = t.k == CType::Bad ? wrap(CType::Ptr, wrap(CType::Void, {})) : wrap(CType::Ptr, std::move(t));
        continue;
      }
      size_t at = c.p;
      if (qualifier(c.word()))
        continue;
      c.p = at;
      break;
    }
    c.space();
    size_t inner = std::string::npos;
    if (c.p < c.s.size() && c.s[c.p] == '(') { // `(*...)` binds tighter than what follows it
      size_t q = c.p + 1;
      while (q < c.s.size() && c.s[q] == ' ')
        q++;
      if (q < c.s.size() && (c.s[q] == '*' || c.s[q] == '^')) {
        inner = c.p + 1;
        int open = 0;
        for (q = c.p; q < c.s.size(); q++) {
          open += c.s[q] == '(' ? 1 : c.s[q] == ')' ? -1 : 0;
          if (!open)
            break;
        }
        c.p = std::min(q + 1, c.s.size());
      }
    }
    std::vector<uint64_t> dims;
    while (c.take("[")) {
      std::string n = c.word();
      if (!c.take("]"))
        return bad("the type '" + c.s + "'");
      dims.push_back(n.empty() ? 0 : strtoull(n.c_str(), nullptr, 10));
    }
    for (size_t i = dims.size(); i--;)
      t = t.k == CType::Bad ? t : wrap(CType::Array, std::move(t), dims[i]);
    if (c.take("(")) {
      CType f = wrap(CType::Fn, std::move(t));
      if (!c.take(")")) {
        do {
          if (c.take("...")) {
            f.variadic = true;
            break;
          }
          CType p = declared(c, -1, depth + 1);
          if (p.k != CType::Void)
            f.sub.push_back(std::move(p));
        } while (c.take(","));
        if (!c.take(")"))
          return bad("the type '" + c.s + "'");
      }
      while (c.take("__attribute__")) { // such as noreturn
        int open = 0;
        for (; c.p < c.s.size(); c.p++) {
          open += c.s[c.p] == '(' ? 1 : c.s[c.p] == ')' ? -1 : 0;
          if (open == 0 && c.s[c.p] == ')') {
            c.p++;
            break;
          }
        }
      }
      t = std::move(f);
    }
    if (inner != std::string::npos) {
      size_t end = c.p;
      c.p = inner;
      t = suffix(c, std::move(t), depth + 1);
      if (!c.take(")"))
        return bad("the type '" + c.s + "'");
      c.p = end;
    }
    return t;
  }

  // --- output ---

  enum class Use { Param, Return, Field, Pointee, Function };
  // The CC30 spelling of t, or nothing and the reason in `why`.
  std::optional<std::string> spell(const CType &t, Use u, std::string &why) {
    switch (t.k) {
    case CType::Bad:
      why = t.text + " does not exist in CC30";
      return {};
    case CType::Void:
      if (u == Use::Return)
        return "void";
      why = "it has an incomplete type";
      return {};
    case CType::Scalar:
      return t.text;
    case CType::Record:
      if (opaque(t.record)) {
        why = "it contains a struct that CC30 cannot describe";
        return {};
      }
      return recordName(t.record);
    case CType::Array: {
      if (u == Use::Param)
        return spell(wrap(CType::Ptr, t.sub[0]), u, why);
      // C writes the outermost dimension first, CC30 last.
      std::string dims;
      const CType *e = &t;
      for (; e->k == CType::Array; e = &e->sub[0]) {
        if (!e->count) {
          why = "it ends in an array of unknown length";
          return {};
        }
        dims = "[" + std::to_string(e->count) + "]" + dims;
      }
      auto s = spell(*e, Use::Field, why);
      return s ? std::optional(*s + dims) : std::nullopt;
    }
    case CType::Ptr: {
      const CType &e = t.sub[0];
      if (e.k == CType::Fn) {
        // Only for parameters: a function pointer stored in memory may be null,
        // which `fn` types do not allow.
        std::string ignore;
        auto f = u == Use::Param && !e.variadic ? spell(e, Use::Function, ignore) : std::nullopt;
        return f ? f : "void*";
      }
      if (e.k == CType::Record)
        return recordName(e.record) + "*";
      std::string ignore;
      auto s = e.k == CType::Array || e.k == CType::Scalar || e.k == CType::Ptr ? spell(e, Use::Pointee, ignore) : std::nullopt;
      return s ? *s + "*" : "void*";
    }
    case CType::Fn: {
      if (u != Use::Function)
        return spell(wrap(CType::Ptr, t), u, why);
      std::string s = "fn(";
      for (size_t i = 1; i < t.sub.size(); i++) {
        auto p = spell(t.sub[i], Use::Param, why);
        if (!p)
          return {};
        s += (i > 1 ? ", " : "") + *p;
      }
      auto r = spell(t.sub[0], Use::Return, why);
      if (!r)
        return {};
      return s + ")" + (*r == "void" ? "" : " -> " + *r);
    }
    }
    return {};
  }

  std::string recordName(int i) {
    Rec &r = records_[i];
    if (r.name.empty())
      r.name = "unnamed" + std::to_string(i);
    // Functions and structs have separate names in C, as in `stat`.
    return ordinary_.count(r.name) ? (r.isUnion ? "union_" : "struct_") + r.name : safe(r.name);
  }

  std::map<int, std::string> layouts_; // body of each struct; empty if opaque
  std::set<int> active_;
  const std::string &body(int i) {
    auto it = layouts_.find(i);
    if (it != layouts_.end())
      return it->second;
    static const std::string none;
    if (!active_.insert(i).second)
      return none;
    std::string s;
    bool ok = records_[i].def && !records_[i].aligned;
    int unnamed = -1, anon = 0;
    if (ok)
      each(*records_[i].def, [&](const json::Object &f) {
        std::string kind = str(f, "kind");
        if (kind == "RecordDecl")
          unnamed = ids_.at(str(f, "id"));
        if (kind == "PackedAttr" || kind == "AlignedAttr" || kind == "MaxFieldAlignmentAttr" || flag(f, "isBitfield"))
          ok = false;
        if (kind != "FieldDecl")
          return;
        each(f, [&](const json::Object &a) { ok &= str(a, "kind") != "AlignedAttr" && str(a, "kind") != "PackedAttr"; });
        auto *t = f.getObject("type");
        std::string why, name = str(f, "name");
        if (name.empty())
          name = "anon" + std::to_string(anon++);
        if (unnamed >= 0 && records_[unnamed].name.empty()) // the same in every header that includes it
          records_[unnamed].name = records_[i].name + "_" + name;
        auto spelled = t ? spell(type(str(*t, "qualType"), unnamed), Use::Field, why) : std::nullopt;
        ok &= spelled.has_value();
        if (ok)
          s += "    " + *spelled + " " + safe(name) + ";\n";
      });
    active_.erase(i);
    return layouts_[i] = ok ? s : "";
  }
  bool opaque(int i) { return body(i).empty(); }

  void record(int i) {
    if (records_[i].name.empty() && !layouts_.count(i))
      return; // nothing mentions it
    std::string name = recordName(i), b = body(i);
    if (declared_.insert(name).second)
      H.source += std::string("export ") + (records_[i].isUnion ? "union " : "struct ") + name + (b.empty() ? ";\n" : " {\n" + b + "}\n");
  }

  void alias(const std::string &name, const std::string &to) {
    if (declared_.count(safe(name)))
      return;
    CType t = type(kSizes.count(name) ? name : to);
    if (t.k == CType::Record) {
      if (recordName(t.record) != safe(name) && declared_.insert(safe(name)).second)
        H.source += "export type " + safe(name) + " = " + recordName(t.record) + ";\n";
      return;
    }
    std::string why;
    if (auto s = spell(t, t.k == CType::Array ? Use::Field : Use::Param, why)) {
      if (t.k != CType::Fn && *s != safe(name) && declared_.insert(safe(name)).second) {
        H.source += "export type " + safe(name) + " = " + *s + ";\n";
        return;
      }
      why = "C's name for " + std::string(t.k == CType::Scalar ? "" : "@raw ") + *s;
    }
    skip(name, why);
  }

  void function(const std::string &name, const json::Object &d) {
    std::string why, storage = str(d, "storageClass");
    auto *ty = d.getObject("type");
    if (storage == "static" || (flag(d, "inline") && storage != "extern"))
      return skip(name, "it is an inline function, which has no symbol to link to");
    CType t = ty ? type(str(*ty, "qualType")) : CType{};
    std::string params;
    bool ok = t.k == CType::Fn;
    if (!ok)
      why = "its type is not understood";
    std::vector<std::string> names;
    each(d, [&](const json::Object &p) {
      if (str(p, "kind") == "ParmVarDecl")
        names.push_back(str(p, "name"));
    });
    std::set<std::string> used;
    for (size_t i = 1; ok && i < t.sub.size(); i++) {
      auto p = spell(t.sub[i], Use::Param, why);
      ok = p.has_value();
      std::string n = i <= names.size() ? safe(names[i - 1]) : "";
      if (n.empty() || !used.insert(n).second)
        n = "p" + std::to_string(i);
      if (ok)
        params += (i > 1 ? ", " : "") + *p + " " + n;
    }
    auto r = ok ? spell(t.sub[0], Use::Return, why) : std::nullopt;
    if (!r)
      return skip(name, why);
    if (t.variadic)
      params += params.empty() ? "..." : ", ...";
    std::string link = symbol(d, name);
    declared_.insert(safe(name));
    H.source += (link == safe(name) ? "" : "@link_name(\"" + link + "\") ") + "export extern fn " + safe(name) + "(" + params + ")" +
                (*r == "void" ? "" : " -> " + *r) + ";\n";
  }
  // What the linker calls it, as LLVM wants to hear it.
  std::string symbol(const json::Object &d, const std::string &name) const {
    std::string s = str(d, "mangledName");
    if (s.empty())
      return name;
    if (!apple_)
      return s;
    // Apple's linker has '_' before every name of C, which LLVM adds itself,
    // unless there is a '\1'. Names given with __asm__ can be without.
    return s[0] == '_' ? s.substr(1) : '\1' + s;
  }

  void variable(const std::string &name, const json::Object &d) {
    std::string why;
    if (str(d, "storageClass") != "extern")
      return skip(name, "it is defined in the header itself");
    if (!str(d, "tls").empty())
      return skip(name, "it is thread-local");
    auto *ty = d.getObject("type");
    CType c = ty ? type(str(*ty, "qualType")) : CType{};
    auto t = spell(c, Use::Field, why);
    if (!t)
      return skip(name, why);
    std::string link = symbol(d, name);
    declared_.insert(safe(name));
    H.source += (link == safe(name) ? "" : "@link_name(\"" + link + "\") ") + "export extern static " + *t + " " + safe(name) + ";\n";
  }

  void constant(const std::string &name, const std::string &type, const std::string &value) {
    if (declared_.insert(safe(name)).second)
      H.source += "export const " + type + " " + safe(name) + " = " + value + ";\n";
  }
  void integer(const std::string &name, const std::string &v) {
    bool neg = v[0] == '-';
    errno = 0;
    uint64_t n = strtoull(v.c_str() + neg, nullptr, 10);
    if (errno || (neg && n > 1ull << 63))
      return skip(name, "its value is too large");
    constant(name, neg ? (n <= 1ull << 31 ? "i32" : "i64") : n <= INT32_MAX ? "i32" : n <= UINT32_MAX ? "u32" : n <= INT64_MAX ? "i64" : "u64", v);
  }
  void enums(const json::Object &d) {
    __int128 next = 0;
    bool known = true;
    each(d, [&](const json::Object &c) {
      if (str(c, "kind") != "EnumConstantDecl")
        return;
      std::string name = str(c, "name");
      if (name.rfind("c30m_", 0) == 0) { // see readHeader()
        name.erase(0, 5);
        known = false;
      }
      each(c, [&](const json::Object &v) {
        std::string s = str(v, "value");
        if (str(v, "kind") == "ImplicitCastExpr")
          each(v, [&](const json::Object &in) { s = str(in, "value"); });
        known = !s.empty();
        if (known)
          next = s[0] == '-' ? (__int128)strtoll(s.c_str(), nullptr, 10) : (__int128)strtoull(s.c_str(), nullptr, 10);
      });
      if (known)
        integer(name, next < 0 ? "-" + std::to_string((uint64_t)-next) : std::to_string((uint64_t)next));
      next++;
    });
  }

  Header &H;
  bool apple_; // is it for one of their systems?
  std::vector<Rec> records_;
  std::map<std::string, int> ids_, tags_;
  std::map<std::string, std::string> typedefs_;
  std::map<std::string, const json::Object *> fns_, vars_;
  std::vector<const json::Object *> enums_;
  std::map<std::string, bool> enumIds_, enumTypes_; // is it an ordinary int?
  std::set<std::string> ordinary_;                  // C names that are not struct, union or enum tags
  std::set<std::string> declared_;
};

// A C string or floating-point literal that means the same in CC30.
bool isString(const std::string &v) {
  if (v.size() < 2 || v[0] != '"' || v.back() != '"')
    return false;
  for (size_t i = 1; i + 1 < v.size(); i++) {
    if (v[i] == '"' || (unsigned char)v[i] < ' ')
      return false;
    if (v[i] == '\\' && (i + 2 >= v.size() || !strchr("nrt\\\"", v[++i])))
      return false;
  }
  return true;
}
bool isReal(const std::string &v) {
  size_t i = v[0] == '-', digits = 0;
  bool dot = false;
  for (; i < v.size(); i++)
    if (isdigit((unsigned char)v[i]))
      digits++;
    else if (v[i] == '.' && !dot && digits && i + 1 < v.size())
      dot = true;
    else
      return false;
  return dot && digits;
}

// What clang complained about, other than macros that are not constants.
std::string firstError(const std::string &log, const std::string &tmp) {
  std::istringstream in(log);
  for (std::string line; std::getline(in, line);) {
    size_t e = line.find("error: ");
    if (e == std::string::npos || line.rfind(kProbe, 0) == 0)
      continue;
    return line.rfind(tmp, 0) == 0 ? line.substr(e + 7) : line;
  }
  return "";
}

// The files in a rule for make, as clang writes it.
std::vector<std::string> dependencies(const std::string &rule) {
  std::vector<std::string> files(1);
  for (size_t i = rule.find(": ") + 1; i && i < rule.size(); i++) {
    char c = rule[i], next = i + 1 < rule.size() ? rule[i + 1] : 0;
    if ((c == '\\' && (next == ' ' || next == '#')) || (c == '$' && next == '$')) {
      files.back() += next;
      i++;
    } else if (c == '\\' && next == '\n') {
      i++;
    } else if (c != ' ' && c != '\n') {
      files.back() += c;
    } else if (!files.back().empty()) {
      files.emplace_back();
    }
  }
  if (files.back().empty())
    files.pop_back();
  return files;
}

} // namespace

Header readHeader(const std::string &name, const std::vector<std::string> &dirs, const std::vector<std::string> &flags) {
  Header h;
  TempDir tmp;
  if (tmp.path.empty()) {
    h.error = "cannot create a temporary directory";
    return h;
  }
  std::string c = tmp.path + "/import.c", out = tmp.path + "/out", err = tmp.path + "/err";
  const char *env = getenv("CLANG");
  std::vector<std::string> names = {"clang-18", "clang"}, clang;
  if (env && *env)
    names = {env};
  auto attempt = [&](const std::vector<std::string> &extra) {
    for (auto &n : names) {
      std::vector<std::string> cmd = {n, "-std=gnu17", "-w", "-fno-builtin", // types as they are written
                                      "-fno-color-diagnostics", "-ferror-limit=0"};
      for (auto &d : dirs)
        cmd.push_back("-I" + d);
      cmd.insert(cmd.end(), flags.begin(), flags.end());
      cmd.insert(cmd.end(), extra.begin(), extra.end());
      cmd.push_back(c);
      if (int st = run(cmd, out, err); st >= 0 && st != 127) {
        names = {n};
        return st;
      }
    }
    return -1;
  };
  auto macros = [&](bool withHeader) {
    std::ofstream(c) << (withHeader ? "#include \"" + name + "\"\n" : "");
    std::map<std::string, std::string> m;
    int st = attempt({"-E", "-dM"});
    if (st < 0)
      h.error = "importing C headers needs clang, which cannot be found";
    else if (st && (h.error = firstError(slurp(err), tmp.path)).empty())
      h.error = "clang cannot read it";
    std::istringstream in(slurp(out));
    for (std::string line; std::getline(in, line);) {
      if (line.rfind("#define ", 0))
        continue;
      size_t e = line.find_first_of(" (", 8);
      if (e == std::string::npos)
        continue;
      m[line.substr(8, e - 8)] = line[e] == '(' ? "(" : line.substr(e + 1);
    }
    return m;
  };
  auto all = macros(true);
  if (!h.error.empty())
    return h;
  auto builtin = macros(false);

  Translator t(h, builtin.count("__APPLE__"));
  std::ofstream src(c);
  src << "#include \"" << name << "\"\n#line 1 \"" << kProbe << "\"\n";
  std::vector<std::pair<std::string, std::string>> strings, reals;
  std::set<std::string> probes;
  for (auto &[m, v] : all) {
    if (m[0] == '_' || v.empty() || v == "(" || v == m || isKeyword(m) || builtin.count(m))
      continue;
    if (isString(v))
      strings.push_back({m, v});
    else if (isReal(v))
      reals.push_back({m, v});
    else {
      src << "enum { c30m_" << m << " = (" << m << ") };\n";
      probes.insert(m);
    }
  }
  src.close();
  attempt({"-fsyntax-only", "-Xclang", "-ast-dump=json", "-MMD", "-MF", tmp.path + "/files"});
  for (auto &f : dependencies(slurp(tmp.path + "/files")))
    if (f != c)
      h.files.push_back(f);
  // Macros that are not numbers fail to compile here. Nothing else may.
  if (h.error = firstError(slurp(err), tmp.path); !h.error.empty())
    return h;
  auto tree = json::parse(slurp(out));
  if (!tree || !tree->getAsObject()) {
    llvm::consumeError(tree.takeError());
    h.error = "clang produced no usable syntax tree";
    return h;
  }
  t.unit(*tree->getAsObject());
  for (auto &[m, v] : strings)
    t.string(m, v);
  for (auto &[m, v] : reals)
    t.real(m, v);
  for (auto &m : probes) {
    std::string of = all[m]; // may be the name of another macro
    std::set<std::string> seen = {m};
    for (auto it = all.find(of); it != all.end() && seen.insert(of).second; it = all.find(of))
      of = it->second;
    t.renamed(m, of);
  }
  for (auto &m : probes)
    t.skip(m, "this macro is not a constant number or string");
  for (auto &[m, v] : all)
    if (v == "(" && m[0] != '_')
      t.skip(m, "macros with parameters have no equivalent in CC30");
  return h;
}

} // namespace c30
