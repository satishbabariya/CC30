#include "support/Diag.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace c30 {

uint32_t Diag::addFile(std::string path, std::string text) {
  auto f = std::make_unique<SourceFile>();
  f->path = std::move(path);
  // RFC-0002 §2.2: accept CRLF and normalize.
  for (size_t i = 0; i < text.size(); i++)
    if (!(text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n'))
      f->text += text[i];
  f->lineStarts.push_back(0);
  for (uint32_t i = 0; i < f->text.size(); i++)
    if (f->text[i] == '\n')
      f->lineStarts.push_back(i + 1);
  files_.push_back(std::move(f));
  return files_.size() - 1;
}

void Diag::lineCol(Loc l, unsigned &line, unsigned &col) const {
  auto &ls = files_[l.file]->lineStarts;
  auto it = std::upper_bound(ls.begin(), ls.end(), l.begin);
  line = it - ls.begin();
  col = l.begin - ls[line - 1] + 1;
}

const std::string &Diag::readOrigins(uint32_t file) {
  auto &f = *files_[file];
  unsigned next = 0;
  for (size_t i = 0; i < f.lineStarts.size(); i++) {
    const char *s = f.text.c_str() + f.lineStarts[i];
    bool mark = !strncmp(s, "//@ ", 4);
    f.shown.push_back(mark || !next ? 0 : next++);
    if (mark && !i)
      f.origin = std::string(s + 4, strcspn(s + 4, "\n"));
    else if (mark)
      next = strtoul(s + 4, nullptr, 10);
  }
  return f.origin;
}

const std::string &Diag::origin(Loc l, unsigned &line, unsigned &col) const {
  auto &f = *files_[l.file];
  lineCol(l, line, col);
  if (f.shown.empty() || !f.shown[line - 1])
    return f.path;
  line = f.shown[line - 1];
  return f.origin;
}

std::string Diag::str(Loc l) const {
  unsigned line, col;
  const std::string &path = origin(l, line, col);
  return path + ":" + std::to_string(line) + ":" + std::to_string(col);
}

DiagRecord &Diag::error(Loc l, std::string code, std::string msg) {
  auto r = std::make_unique<DiagRecord>();
  r->code = std::move(code);
  r->message = std::move(msg);
  r->loc = l;
  errors_++;
  pending_.push_back(std::move(r));
  return *pending_.back();
}

DiagRecord &Diag::warn(Loc l, std::string code, std::string msg) {
  auto &r = error(l, std::move(code), std::move(msg));
  if (!warningsAsErrors) {
    r.isError = false;
    errors_--;
  }
  return r;
}

void Diag::snippet(std::string &out, Loc l, const std::string &label, char mark) const {
  unsigned line, col;
  lineCol(l, line, col);
  auto &f = *files_[l.file];
  uint32_t b = f.lineStarts[line - 1];
  uint32_t e = line < f.lineStarts.size() ? f.lineStarts[line] - 1 : f.text.size();
  std::string num = std::to_string(line);
  std::string pad(num.size() < 3 ? 3 : num.size(), ' ');
  num = std::string(pad.size() - num.size(), ' ') + num;
  uint32_t end = std::min(std::max(l.end, l.begin + 1), std::max(e, l.begin + 1));
  out += num + " | " + f.text.substr(b, e - b) + "\n" + pad + " | ";
  for (uint32_t i = b; i < l.begin; i++)
    out += i < f.text.size() && f.text[i] == '\t' ? '\t' : ' ';
  out += std::string(end - l.begin, mark);
  if (!label.empty())
    out += " " + label;
  out += "\n";
}

void Diag::flush() {
  for (auto &r : pending_) {
    std::string s = std::string(r->isError ? "error" : "warning") + "[" + r->code + "]: " +
                    r->message + "\n  --> " + str(r->loc) + "\n    |\n";
    snippet(s, r->loc, r->label, '^');
    for (auto &n : r->notes) {
      if (n.hasLoc) {
        s += "  --> " + str(n.loc) + "\n";
        snippet(s, n.loc, n.text, '-');
      } else {
        s += "    = " + n.kind + ": " + n.text + "\n";
      }
    }
    if (!seen_.insert(s).second)
      continue; // the same mistake seen from several generic instances
    printed_ += r->isError;
    fprintf(stderr, "%s\n", s.c_str());
  }
  pending_.clear();
}

} // namespace c30
