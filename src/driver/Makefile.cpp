// 'c30c build --emit-makefile' (RFC-0021 §13.1).
#include "driver/Build.h"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <set>

namespace fs = std::filesystem;

namespace c30 {
namespace {

// A word of a command: quoted for the shell, then for make.
std::string word(const std::string &s) {
  bool plain = !s.empty();
  std::string out;
  for (char c : s) {
    plain &= isalnum((unsigned char)c) || strchr("_-+=./:,@%", c);
    out += c == '\'' ? "'\\''" : c == '$' ? "$$" : std::string(1, c);
  }
  return plain ? out : "'" + out + "'";
}
std::string words(const std::vector<std::string> &v) {
  std::string out;
  for (auto &s : v)
    out += " " + word(s);
  return out;
}
// A file as a target or prerequisite.
std::string file(const std::string &s) {
  std::string out;
  for (char c : s)
    out += c == ' ' || c == '#' ? std::string("\\") + c : c == '$' ? "$$" : std::string(1, c);
  return out;
}

} // namespace

bool printMakefile(Program &p, const MakeRules &r) {
  bool ok = true;
  auto refuse = [&](const std::string &s) {
    fprintf(stderr, "error: a Makefile cannot contain '%s'\n", s.c_str());
    ok = false;
  };
  auto checkFile = [&](const std::string &s) {
    if (s.find_first_of("\n\r\t:%\\*?[]~;|=&") != std::string::npos)
      refuse(s);
  };
  for (auto *v : {&r.cc, &r.modules, &r.cFlags, &r.linkBefore, &r.linkAfter})
    for (auto &s : *v)
      if (s.find_first_of("\n\r") != std::string::npos)
        refuse(s);
  checkFile(r.output);
  checkFile(r.cache);
  for (auto &f : r.cFiles)
    checkFile(f);

  // What a module is compiled from: its own file and the interfaces and C
  // headers it can see, which are those of its imports and of their imports.
  std::map<Module *, std::set<Module *>> sees;
  std::vector<Module *> modules;
  for (auto *m : p.order()) {
    for (auto *i : m->imports) {
      sees[m].insert(i);
      sees[m].insert(sees[i].begin(), sees[i].end());
    }
    for (auto &f : m->headerFiles)
      checkFile(f);
    if (!m->isPrelude && !m->isLegacy)
      checkFile(m->path), modules.push_back(m);
  }
  if (!ok)
    return false;
  auto stem = [&](Module *m) {
    std::string rel = m->name.empty() ? "main" : m->name;
    std::replace(rel.begin(), rel.end(), '.', '/');
    return r.cache + "/" + rel;
  };

  std::string rules, objects, objectWords;
  auto addObject = [&](const std::string &o) {
    objects += " " + file(o);
    objectWords += " " + word(o);
  };
  auto mkdir = [](const std::string &f) {
    std::string d = fs::path(f).parent_path().string();
    return d.empty() ? "" : "\t@mkdir -p " + word(d) + "\n";
  };
  std::set<std::string> headers; // a rule for each, so that removing one is no error
  if (!r.wholeFiles.empty()) {
    std::string o = r.cache + "/program.o";
    addObject(o);
    rules += "\n" + file(o) + ":";
    for (auto *m : modules)
      rules += " " + file(m->path);
    for (auto *m : p.order())
      for (auto &f : m->headerFiles)
        if (headers.insert(f).second)
          rules += " " + file(f);
    rules += " $(THIS)\n" + mkdir(o) + "\t$(C30C) -c" + words(r.wholeFiles) + words(r.modules) + " -o " + word(o) + "\n";
  } else {
    for (auto *m : modules) {
      std::string s = stem(m), o = s + ".c30o", i = s + ".c30i";
      addObject(o);
      rules += "\n" + file(o) + ": " + file(m->path);
      std::set<std::string> mine;
      for (auto *d : p.order()) {
        if (!sees[m].count(d) || d->isPrelude)
          continue;
        if (!d->isLegacy)
          rules += " " + file(stem(d) + ".c30i");
        for (auto &f : d->headerFiles)
          if (mine.insert(f).second)
            rules += " " + file(f);
      }
      headers.insert(mine.begin(), mine.end());
      rules += " $(THIS)\n" + mkdir(o) + "\t$(C30C) -c " + word(m->path) + " --interfaces=" + word(r.cache) + words(r.modules) +
               " --interface-out=" + word(i + ".new") + " -o " + word(o) + "\n";
      // Modules that import this one are compiled again only if this changed.
      rules += "\t@cmp -s " + word(i + ".new") + " " + word(i) + " || cp " + word(i + ".new") + " " + word(i) + "\n";
      rules += file(i) + ": " + file(o) + "\n\t@:\n";
    }
  }
  std::set<std::string> used;
  std::string included;
  for (auto &c : r.cFiles) {
    std::string name;
    for (char x : c)
      name += isalnum((unsigned char)x) || x == '.' || x == '-' ? x : '_';
    while (!used.insert(name).second)
      name += "_";
    std::string o = r.cache + "/c/" + name + ".o", d = r.cache + "/c/" + name + ".d";
    addObject(o);
    included += " " + file(d);
    rules += "\n" + file(o) + ": " + file(c) + " $(THIS)\n" + mkdir(o) + "\t$(CC)" + words(r.cFlags) + " -MMD -MP -MF " + word(d) + " -c " +
             word(c) + " -o " + word(o) + "\n";
  }

  std::string out = "# Made by 'c30c build --emit-makefile'. Make it again when modules, their imports\n"
                    "# or project.c30.toml change.\n"
                    "THIS := $(lastword $(MAKEFILE_LIST))\n"
                    "C30C ?= c30c\n";
  if (r.cc != std::vector<std::string>{"cc"})
    out += "CC =" + words(r.cc) + "\n";
  out += "\n.PHONY: all clean\n.DELETE_ON_ERROR:\nall: " + file(r.output) + "\n\n";
  out += file(r.output) + ":" + objects + " $(THIS)\n" + mkdir(r.output);
  if (r.linkBefore.empty() && r.linkAfter.empty())
    out += "\t@rm -f " + word(r.output) + "\n\tar rcs " + word(r.output) + objectWords + "\n";
  else
    out += "\t$(CC)" + words(r.linkBefore) + " -o " + word(r.output) + objectWords + words(r.linkAfter) + "\n";
  out += rules;
  if (!headers.empty()) {
    out += "\n";
    for (auto &h : headers)
      out += file(h) + " ";
    out.back() = ':';
    out += "\n";
  }
  out += "\nclean:\n\trm -rf " + word(r.cache) + " " + word(r.output) + "\n";
  if (!included.empty())
    out += "\n-include" + included + "\n";
  fputs(out.c_str(), stdout);
  return !fflush(stdout);
}

} // namespace c30
