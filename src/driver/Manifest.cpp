#include "driver/Manifest.h"
#include <array>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <set>
#include <sstream>

namespace c30 {
namespace {

// The part of TOML that manifests need: tables, strings, integers, booleans,
// arrays and inline tables.
struct Item {
  enum Kind { Str, Int, Bool, Array, Table } kind = Str;
  std::string text; // Str: the value; Int, Bool: as written
  std::vector<Item> items;
  std::vector<std::pair<std::string, Item>> entries;
  unsigned line = 0;
};

struct TomlError {
  unsigned line;
  std::string message;
};

class Toml {
public:
  explicit Toml(const std::string &s) : s_(s) {}

  Item run() {
    Item root;
    root.kind = Item::Table;
    std::string table;
    std::set<std::string> tables;
    for (skip(true); p_ < s_.size(); skip(true)) {
      if (accept('[')) {
        table = key();
        expect(']');
        if (!tables.insert(table).second)
          fail("[" + table + "] appears twice");
        Item t;
        t.kind = Item::Table;
        t.line = line_;
        root.entries.push_back({table, t});
      } else {
        if (root.entries.empty())
          fail("expected a table such as [project] first");
        entry(root.entries.back().second);
      }
      skip(false);
      if (p_ < s_.size() && s_[p_] != '\n')
        fail("expected the end of the line");
    }
    return root;
  }

private:
  [[noreturn]] void fail(const std::string &m) { throw TomlError{line_, m}; }
  void skip(bool lines) {
    for (; p_ < s_.size(); p_++) {
      if (s_[p_] == '#')
        while (p_ + 1 < s_.size() && s_[p_ + 1] != '\n')
          p_++;
      else if (s_[p_] == '\n' && lines)
        line_++;
      else if (s_[p_] != ' ' && s_[p_] != '\t' && s_[p_] != '\r')
        return;
    }
  }
  bool accept(char c) {
    skip(false);
    if (p_ >= s_.size() || s_[p_] != c)
      return false;
    p_++;
    return true;
  }
  void expect(char c) {
    if (!accept(c))
      fail(std::string("expected '") + c + "'");
  }
  std::string key() {
    skip(false);
    if (p_ < s_.size() && s_[p_] == '"')
      return string();
    size_t b = p_;
    while (p_ < s_.size() && (isalnum((unsigned char)s_[p_]) || s_[p_] == '_' || s_[p_] == '-'))
      p_++;
    if (b == p_)
      fail("expected a name");
    return s_.substr(b, p_ - b);
  }
  std::string string() {
    char q = s_[p_++];
    std::string out;
    for (;; p_++) {
      if (p_ >= s_.size() || s_[p_] == '\n')
        fail("this string does not end");
      if (s_[p_] == q)
        break;
      if (s_[p_] == '\\' && q == '"') {
        p_++;
        char c = p_ < s_.size() ? s_[p_] : 0;
        if (c != '\\' && c != '"' && c != 'n' && c != 't')
          fail("unknown escape sequence in a string");
        out += c == 'n' ? '\n' : c == 't' ? '\t' : c;
      } else {
        out += s_[p_];
      }
    }
    p_++;
    return out;
  }
  void entry(Item &table) {
    unsigned line = line_;
    std::string k = key();
    for (auto &e : table.entries)
      if (e.first == k)
        fail("'" + k + "' is set twice");
    expect('=');
    Item v = value();
    v.line = line;
    table.entries.push_back({k, std::move(v)});
  }
  Item value() {
    Item v;
    v.line = line_;
    skip(false);
    char c = p_ < s_.size() ? s_[p_] : 0;
    if (c == '"' || c == '\'') {
      v.text = string();
    } else if (accept('[')) {
      v.kind = Item::Array;
      for (skip(true); !accept(']'); skip(true)) {
        v.items.push_back(value());
        skip(true);
        if (!accept(',')) {
          expect(']');
          break;
        }
      }
    } else if (accept('{')) {
      v.kind = Item::Table;
      if (!accept('}')) {
        do
          entry(v);
        while (accept(','));
        expect('}');
      }
    } else {
      size_t b = p_;
      while (p_ < s_.size() && (isalnum((unsigned char)s_[p_]) || s_[p_] == '-' || s_[p_] == '+' || s_[p_] == '_' || s_[p_] == '.'))
        p_++;
      for (char x : s_.substr(b, p_ - b))
        if (x != '_')
          v.text += x;
      v.kind = v.text == "true" || v.text == "false" ? Item::Bool : Item::Int;
      char *end = nullptr;
      strtoll(v.text.c_str(), &end, 0);
      if (v.kind == Item::Int && (v.text.empty() || *end))
        fail("expected a string, a number, true, false, [ or {");
    }
    return v;
  }

  const std::string &s_;
  size_t p_ = 0;
  unsigned line_ = 1;
};

bool parseVersion(const std::string &s, std::array<unsigned, 3> &v) {
  const char *p = s.c_str();
  for (int i = 0; i < 3; i++) {
    if (!isdigit((unsigned char)*p))
      return false;
    char *end;
    v[i] = strtoul(p, &end, 10);
    p = end;
    if (i < 2 && *p++ != '.')
      return false;
  }
  return *p == 0;
}

// Splits ">=1.0.0, <2.0.0" and calls f(operator, version) for each part.
bool constraints(const std::string &s, const std::function<bool(const std::string &, const std::array<unsigned, 3> &)> &f) {
  std::stringstream in(s);
  std::string part;
  bool any = false;
  while (std::getline(in, part, ',')) {
    size_t b = part.find_first_not_of(" ");
    size_t n = b == std::string::npos ? b : part.find_first_not_of("<>=^", b);
    if (n == std::string::npos)
      return false;
    size_t v = part.find_first_not_of(" ", n), e = part.find_last_not_of(" ");
    std::array<unsigned, 3> ver;
    std::string op = part.substr(b, n - b);
    if (v == std::string::npos || !parseVersion(part.substr(v, e - v + 1), ver))
      return false;
    if (op != "" && op != "^" && op != "=" && op != "<" && op != "<=" && op != ">" && op != ">=")
      return false;
    if (!f(op, ver))
      return false;
    any = true;
  }
  return any;
}

const Item &need(const Item &v, const std::string &key, Item::Kind k) {
  static const char *const names[] = {"a string", "a number", "true or false", "a list", "a table"};
  if (v.kind != k)
    throw TomlError{v.line, "'" + key + "' has to be " + names[k]};
  return v;
}

bool isFileName(const std::string &s) {
  return !s.empty() && s[0] != '.' && s.find('/') == std::string::npos && s.find('\n') == std::string::npos;
}

// Could git take it for something other than the name of a tag or branch?
bool isRef(const std::string &s) {
  if (s.empty() || s[0] == '-' || s.find("..") != std::string::npos || s.find("@{") != std::string::npos)
    return false;
  for (char c : s)
    if ((unsigned char)c <= ' ' || c == 127 || std::string("~^:?*[\\\"").find(c) != std::string::npos)
      return false;
  return true;
}
bool isRepository(const std::string &s) {
  for (char c : s)
    if ((unsigned char)c < ' ' || c == 127)
      return false;
  return !s.empty() && s[0] != '-';
}

} // namespace

bool isCommit(const std::string &s) {
  return (s.size() == 40 || s.size() == 64) && s.find_first_not_of("0123456789abcdef") == std::string::npos;
}

std::string readLock(const std::string &file, Lock &lock) {
  std::ifstream in(file, std::ios::binary);
  if (!in)
    return "";
  std::stringstream ss;
  ss << in.rdbuf();
  std::string text = ss.str();
  try {
    Item root = Toml(text).run();
    for (auto &[name, t] : root.entries) {
      Locked l;
      for (auto &[k, v] : t.entries) {
        std::string s = need(v, k, Item::Str).text;
        if (k == "git")
          l.git = s;
        else if (k == "commit")
          l.commit = s;
        else if (k == "tag" || k == "branch" || k == "rev")
          l.refKind = k, l.ref = s;
        else
          throw TomlError{v.line, "unknown key '" + k + "'"};
      }
      if (!isCommit(l.commit))
        throw TomlError{t.line, "[" + name + "] needs a 'commit', the complete hash"};
      lock[name] = l;
    }
  } catch (TomlError &e) {
    return file + ":" + std::to_string(e.line) + ": " + e.message;
  }
  return "";
}

std::string lockText(const Lock &lock) {
  auto quoted = [](const std::string &s) {
    std::string out = "\"";
    for (char c : s)
      out += c == '"' || c == '\\' ? std::string("\\") + c : c == '\t' ? "\\t" : std::string(1, c);
    return out + "\"";
  };
  std::string out = "# Made by c30c: the commits that the dependencies in project.c30.toml stand for.\n"
                    "# Keep it under version control. 'c30c update' looks for newer ones.\n";
  for (auto &[name, l] : lock) {
    bool plain = name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == std::string::npos;
    out += "\n[" + (plain ? name : quoted(name)) + "]\ngit = " + quoted(l.git) + "\n";
    if (!l.refKind.empty())
      out += l.refKind + " = " + quoted(l.ref) + "\n";
    out += "commit = " + quoted(l.commit) + "\n";
  }
  return out;
}

bool satisfies(const std::string &version, const std::string &constraint) {
  std::array<unsigned, 3> have;
  return parseVersion(version, have) && constraints(constraint, [&](const std::string &op, const std::array<unsigned, 3> &v) {
           return op == "=" ? have == v : op == "<" ? have < v : op == "<=" ? have <= v : op == ">" ? have > v
                  : op == ">=" ? have >= v : have >= v && have[0] == v[0];
         });
}

std::string readManifest(const std::string &file, Manifest &m) {
  std::ifstream in(file, std::ios::binary);
  std::stringstream ss;
  if (!(ss << in.rdbuf()))
    return "cannot read '" + file + "'";
  std::string text = ss.str();
  try {
    Item root = Toml(text).run();
    auto list = [&](const Item &v, const std::string &key) {
      std::vector<std::string> out;
      for (auto &i : need(v, key, Item::Array).items)
        out.push_back(need(i, key, Item::Str).text);
      return out;
    };
    for (auto &[table, t] : root.entries)
      for (auto &[k, v] : t.entries) {
        auto str = [&, &k = k, &v = v] { return need(v, k, Item::Str).text; };
        std::array<unsigned, 3> parsed;
        if (table == "project" && k == "name") {
          m.name = str();
          if (!isFileName(m.name))
            throw TomlError{v.line, "this name cannot be used for a file"};
        } else if (table == "project" && k == "version") {
          m.version = str();
          if (!parseVersion(m.version, parsed))
            throw TomlError{v.line, "a version has three numbers, such as \"1.0.0\""};
        } else if (table == "project" && k == "edition") {
          if (str() != "2030")
            throw TomlError{v.line, "the only edition is \"2030\""};
        } else if (table == "project" && (k == "authors" || k == "description" || k == "license")) {
        } else if (table == "dependencies") {
          Manifest::Dependency d;
          d.name = k;
          d.line = v.line;
          if (!isFileName(k))
            throw TomlError{v.line, "this name cannot be used for a dependency"};
          if (v.kind == Item::Str)
            d.version = v.text;
          else
            for (auto &[dk, dv] : need(v, k, Item::Table).entries)
              if (dk == "version")
                d.version = need(dv, dk, Item::Str).text;
              else if (dk == "path")
                d.path = need(dv, dk, Item::Str).text;
              else if (dk == "git")
                d.git = need(dv, dk, Item::Str).text;
              else if (dk == "tag" || dk == "branch" || dk == "rev") {
                if (!d.refKind.empty())
                  throw TomlError{dv.line, "only one of 'tag', 'branch' and 'rev' can be given"};
                d.refKind = dk;
                d.ref = need(dv, dk, Item::Str).text;
                if (!isRef(d.ref))
                  throw TomlError{dv.line, "'" + d.ref + "' cannot be the name of a " + (dk == "rev" ? "commit" : dk)};
                if (dk == "rev" && !isCommit(d.ref))
                  throw TomlError{dv.line, "'rev' has to be the complete hash of a commit"};
              }
              else
                throw TomlError{dv.line, "unknown key '" + dk + "' for a dependency"};
          if (!d.version.empty() && !constraints(d.version, [](auto &, auto &) { return true; }))
            throw TomlError{v.line, "'" + d.version + "' is not a version such as \"1.0.0\" or \">=1.0.0, <2.0.0\""};
          if (d.path.empty() && d.git.empty())
            throw TomlError{v.line, "'" + k + "' needs a 'path' or 'git', because there is no package registry"};
          if (d.git.empty() && !d.refKind.empty())
            throw TomlError{v.line, "'" + d.refKind + "' needs 'git', the repository it is in"};
          if (!d.git.empty() && !isRepository(d.git))
            throw TomlError{v.line, "'" + d.git + "' cannot be the address of a repository"};
          m.dependencies.push_back(d);
        } else if (table == "build" && k == "optimization") {
          m.optimization = str();
          if (m.optimization != "debug" && m.optimization != "release" && m.optimization != "size")
            throw TomlError{v.line, "'optimization' is \"debug\", \"release\" or \"size\""};
        } else if (table == "build" && k == "target") {
          m.target = str();
        } else if (table == "build" && k == "c-sources") {
          m.cSources = list(v, k);
        } else if (table == "build" && k == "include-dirs") {
          m.includeDirs = list(v, k);
        } else if (table == "build" && k == "link-libs") {
          m.linkLibs = list(v, k);
        } else if (table == "build" && k == "link-paths") {
          m.linkPaths = list(v, k);
        } else if (table == "build" && k == "features") {
          m.features = list(v, k);
        } else if (table == "comptime") {
          if (v.kind == Item::Array || v.kind == Item::Table)
            throw TomlError{v.line, "a constant is a string, a number, true or false"};
          m.defines[k] = v.text;
        } else if (table == "test" && k == "filter") {
          m.filter = str();
        } else if (table == "test" && k == "timeout") {
          m.timeout = strtoul(need(v, k, Item::Int).text.c_str(), nullptr, 0);
        } else {
          throw TomlError{v.line, "unknown key '" + k + "' in [" + table + "]"};
        }
      }
    if (m.name.empty())
      throw TomlError{1, "[project] needs a 'name'"};
  } catch (TomlError &e) {
    return file + ":" + std::to_string(e.line) + ": " + e.message;
  }
  return "";
}

} // namespace c30
