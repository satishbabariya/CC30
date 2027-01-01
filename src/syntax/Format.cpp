// The formatter works on tokens and comments. The parser says what each token
// is for, such as whether a '<' opens type arguments; see Mark.
//
// Spaces and indentation follow from that alone. Line breaks are mostly those of
// the author: statements get lines of their own, lists whose first item is on a
// new line get their closing bracket on a new line too, and lines that are too
// long are broken at the outermost list.
#include "syntax/Format.h"
#include <algorithm>
#include <cstring>

namespace c30 {
namespace {

constexpr int kIndent = 4, kWidth = 100;

// Code points, which is close enough to columns.
int width(std::string_view s) {
  return (int)std::count_if(s.begin(), s.end(), [](char c) { return (c & 0xC0) != 0x80; });
}

class Formatter {
public:
  Formatter(const std::string &src, std::vector<Token> toks, TokenLayout layout) : src_(src) {
    size_t at = 0;
    std::vector<size_t> index; // of each token in t_
    for (size_t i = 0; i < toks.size(); i++) {
      bool end = toks[i].kind == Tok::End;
      comments(at, end ? src.size() : toks[i].loc.begin);
      index.push_back(t_.size());
      if (end)
        break;
      Piece p;
      p.text = src.substr(toks[i].loc.begin, toks[i].loc.end - toks[i].loc.begin);
      p.punct = toks[i].kind == Tok::Punct;
      p.marks = layout.marks[i];
      p.lines = lines_;
      at = toks[i].loc.end;
      lines_ = 0;
      t_.push_back(std::move(p));
    }
    for (auto [e, i] : layout.elses)
      t_[index[e]].partner = (int)index[i];
    match();
  }

  std::string run() {
    for (size_t i = 0; i < t_.size(); i++)
      t_[i].nl = breaks(i);
    while (place() || evenOut())
      ;
    return print();
  }

private:
  struct Piece {
    std::string text;
    bool punct = false, comment = false, line = false; // line: a '//' comment
    unsigned marks = 0;
    int lines = 0;     // newlines before it in the source
    int column = 0;    // comments: in the source
    int partner = -1;  // the matching bracket; for 'else' its 'if'
    int parent = -1;   // the bracket around it
    bool broken = false; // brackets: what is inside has its own lines
    bool split = false;  // ... and each item too
    int nl = 0;        // newlines before it
    int start = 0;     // its column
    int indent = 0;    // brackets: of their closing one; otherwise of the current item
    int item = 0;      // brackets: indentation of the current item in them
  };

  void comments(size_t at, size_t end) {
    auto skip = [&] {
      for (; at < end && strchr(" \t\r\n", src_[at]); at++)
        lines_ += src_[at] == '\n';
    };
    for (skip(); at < end; skip()) {
      size_t b = at;
      Piece p;
      p.comment = true;
      p.line = src_[at + 1] == '/';
      if (p.line) {
        at = std::min(end, src_.find('\n', at));
      } else {
        int depth = 0;
        do {
          int d = src_[at] == '/' && src_[at + 1] == '*' ? 1 : src_[at] == '*' && src_[at + 1] == '/' ? -1 : 0;
          depth += d;
          at += d ? 2 : 1;
        } while (depth && at < end);
      }
      p.text = src_.substr(b, at - b);
      for (size_t n = p.text.find_last_not_of(" \t\r") + 1; n < p.text.size();)
        p.text.pop_back();
      size_t start = src_.rfind('\n', b) + 1; // npos + 1 is 0
      p.column = width(std::string_view(src_).substr(start, b - start));
      p.lines = lines_;
      lines_ = 0;
      t_.push_back(std::move(p));
    }
  }

  static bool opens(const Piece &p) { return p.punct && (p.text == "(" || p.text == "[" || p.text == "{"); }
  static bool closes(const Piece &p) { return p.punct && (p.text == ")" || p.text == "]" || p.text == "}"); }
  bool is(int i, const char *s) const { return i >= 0 && i < (int)t_.size() && t_[i].punct && t_[i].text == s; }
  bool separates(int i) const { return is(i, ",") && !(t_[i].marks & Inner); } // items of a list
  // The nearest token before or after i that is not a comment, or -1.
  int before(int i) const {
    while (--i >= 0 && t_[i].comment)
      ;
    return i;
  }
  int after(int i) const {
    while (++i < (int)t_.size() && t_[i].comment)
      ;
    return i < (int)t_.size() ? i : -1;
  }

  void match() {
    std::vector<int> open;
    for (int i = 0; i < (int)t_.size(); i++) {
      if (closes(t_[i])) {
        t_[i].partner = open.back();
        t_[open.back()].partner = i;
        open.pop_back();
      }
      t_[i].parent = open.empty() ? -1 : open.back();
      if (opens(t_[i]))
        open.push_back(i);
    }
    for (int i = 0; i < (int)t_.size(); i++)
      if (opens(t_[i]))
        t_[i].broken = wantsLines(i);
  }

  // Did the author spread what is in the brackets at `o` over several lines?
  bool wantsLines(int o) const {
    int c = t_[o].partner;
    bool empty = c == o + 1, brace = t_[o].text == "{";
    if (empty)
      return false;
    for (int i = o + 1, first = after(o); i <= c; i++)
      if (t_[i].lines && (i <= first || (brace && (t_[o].marks & Body || i == c || (t_[i].parent == o && !closes(t_[i]))))))
        return true;
    return false;
  }

  // How many newlines go before piece i, as far as the source decides.
  int breaks(int i) const {
    const Piece &p = t_[i];
    if (!i)
      return 0;
    const Piece &q = t_[i - 1];
    int want = std::min(p.lines, 2);
    bool first = p.parent == i - 1 && p.parent >= 0;
    if (p.comment) {
      // One that belongs to the item after it goes to a new line with that.
      bool split = p.parent >= 0 && t_[p.parent].split && i + 1 < (int)t_.size() && !p.line && !t_[i + 1].lines && !closes(t_[i + 1]);
      if (split && (first || separates(i - 1) || t_[i + 1].marks & Item))
        want = std::max(want, 1);
      return first ? std::min(want, 1) : want;
    }
    int least = q.line ? 1 : 0;
    if (closes(p))
      return t_[p.partner].broken ? 1 : least;
    bool inside = p.parent < 0 || t_[p.parent].broken;
    if (p.marks & Item)
      return !inside ? least : first ? 1 : q.comment && i > 1 && q.nl && !want ? 0 : std::max(want, 1);
    if (first)
      return inside ? 1 : least;
    if (q.comment && q.nl && !want)
      return least;
    if (q.comment && want)
      return inside ? want : 1;
    if (p.marks & SoftItem || p.marks & Nested)
      return std::max(least, std::min(want, 1));
    if (p.marks & Else)
      return is(i - 1, "}") ? 0 : std::max(least, std::min(want, 1));
    if (separates(before(i)) && inside)
      return t_[p.parent >= 0 ? p.parent : i].split ? std::max(want, 1) : want;
    bool stuck = p.marks & Body || (p.marks & TightBefore && !(p.marks & Member)) || is(i, ",") || is(i, ";") || is(i, ":") ||
                 (q.marks & TightAfter) || is(i - 1, "@") || (p.marks & List && p.text == "{");
    return stuck ? least : std::max(least, std::min(want, 1));
  }

  bool space(int i) const {
    const Piece &p = t_[i], &q = t_[i - 1];
    if (is(i - 1, "{") && is(i, "}"))
      return false;
    if (is(i - 1, "(") || is(i - 1, "[") || is(i, ")") || is(i, "]"))
      return false;
    if (p.comment || q.comment)
      return !is(i, ",") && !is(i, ";");
    if (is(i, ",") || is(i, ";") || (is(i, ":") && !(p.marks & SpaceBefore)))
      return false;
    bool tight = p.marks & TightBefore || q.marks & TightAfter || is(i - 1, "@");
    for (const char *s : {"::", ".", ".."})
      tight |= (is(i, s) && !(p.marks & SpaceBefore)) || is(i - 1, s);
    if (!tight)
      return true;
    // Two operators that would read as another one: `- -x`, `& &x`, `| |`.
    return p.punct && q.punct && q.text.back() == p.text[0] && strchr("-+&|", p.text[0]);
  }

  // A comma before the closing bracket: needed if that has its own line.
  bool dropped(int i) const {
    if (!is(i, ","))
      return false;
    int n = after(i);
    return n >= 0 && closes(t_[n]) && t_[t_[n].partner].marks & List && !t_[t_[n].partner].broken;
  }
  bool addsComma(int i) const {
    if (t_[i].comment)
      return false;
    int n = after(i), o = n >= 0 && closes(t_[n]) ? t_[n].partner : -1;
    if (o < 0 || o == i || !(t_[o].marks & List) || !t_[o].broken || is(i, ",") || is(i, ";") || is(i, "..."))
      return false;
    return !(is(i, "}") && t_[t_[i].partner].marks & ArmBlock);
  }

  int lineIndent(int i) {
    const Piece &p = t_[i];
    int content = 0, base = 0;
    bool broken = p.parent < 0;
    int &item = p.parent < 0 ? top_ : t_[p.parent].item; // of the current item in these brackets
    if (p.parent >= 0) {
      base = t_[p.parent].indent;
      broken = t_[p.parent].broken;
      content = base + kIndent;
    }
    if (closes(p))
      return t_[p.partner].indent;
    int next = p.comment ? after(i) : i;
    if (p.comment && (next < 0 || closes(t_[next])))
      return broken ? content : base + kIndent;
    const Piece &n = t_[next];
    if (n.marks & Else)
      return item = t_[n.partner].indent;
    int b = before(i);
    bool start = n.marks & (Item | SoftItem) || (broken && p.parent >= 0 && !(t_[p.parent].marks & Body) && (b == p.parent || separates(b)));
    if (start)
      return item = content;
    if (n.marks & Nested)
      return p.comment ? item + kIndent : item += kIndent;
    return broken ? item + kIndent : base + kIndent;
  }

  // Computes the columns. If a line is too long, breaks it and returns true.
  bool place() {
    int line = 0, column = 0, start = 0;
    bool again = false;
    top_ = 0;
    for (int i = 0; i < (int)t_.size(); i++) {
      Piece &p = t_[i];
      if (p.nl || !i) {
        if (i && column > kWidth)
          again |= shorten(start, i);
        start = i;
        line = column = lineIndent(i);
      } else {
        if (p.marks & Else)
          (p.parent < 0 ? top_ : t_[p.parent].item) = t_[p.partner].indent;
        column += space(i);
      }
      p.start = column;
      int item = p.parent < 0 ? top_ : t_[p.parent].item;
      // Brackets indent relative to where they are; 'if' remembers its statement.
      p.indent = opens(p) && !(p.marks & OfItem) ? line : item;
      p.item = p.indent;
      size_t last = p.text.rfind('\n');
      if (dropped(i) || p.line)
        continue;
      column = last == std::string::npos ? column + width(p.text) : width(std::string_view(p.text).substr(last + 1));
      column += addsComma(i);
    }
    if (column > kWidth)
      again |= shorten(start, (int)t_.size());
    return again;
  }

  int level(int i, int from) const { // brackets around i that the line opens; conditions do not count
    int n = 0;
    for (int o = t_[i].parent; o >= from; o = t_[o].parent)
      n += (t_[o].marks & (List | Body)) != 0;
    return n;
  }

  // Is this a call whose only argument ends in a list, as in text(format(a, b))?
  bool wraps(int o) const {
    int last = t_[o].partner - 1;
    if (t_[o].text != "(" || !closes(t_[last]) || !(t_[t_[last].partner].marks & List) || t_[t_[last].partner].marks & Body || last - t_[last].partner < 4)
      return false;
    for (int i = o + 1; i < last; i++)
      if (t_[i].parent == o && separates(i))
        return false;
    return true;
  }

  // Is this '&&' or '||' one after which the line can be broken?
  bool isLogic(int i, const char *op) const {
    return is(i, op) && !(t_[i].marks & SpaceBefore) && !t_[i + 1].nl;
  }

  // Breaks the line of pieces b to e at the best place, if there is one.
  bool shorten(int b, int e) {
    for (int i = b + 1; i < e; i++)
      if (t_[i].marks & Nested && !t_[i].nl && (t_[i].parent < 0 || t_[t_[i].parent].broken)) {
        t_[i].nl = 1;
        for (int k = i + 1; k < e; k++)
          if (t_[k].marks & Else && t_[k].parent == t_[i].parent) {
            t_[k].nl = !is(k - 1, "}");
            if (t_[k + 1].marks & Nested)
              t_[k + 1].nl = 1;
          }
        return true;
      }
    int best = -1, bestLevel = 1 << 20, bestSize = 0;
    for (int i = b; i < e; i++) {
      Piece &p = t_[i];
      bool group = opens(p) && p.marks & (List | Body) && !p.broken;
      bool logic = isLogic(i, "&&") || isLogic(i, "||");
      if (!group && !logic)
        continue;
      int size = 1000;
      if (group) {
        size = 0;
        for (int k = i + 1; k < p.partner; k++)
          size += width(t_[k].text) + 1;
        if (size < 12 && !(p.marks & Body))
          continue;
        if (!size)
          continue;
        if (wraps(i))
          continue;
        if (p.marks & Body && p.marks & OfItem)
          size += 1000; // the body of a function before its parameters
      }
      int l = level(i, b);
      if (l < bestLevel || (l == bestLevel && size > bestSize))
        best = i, bestLevel = l, bestSize = size;
    }
    if (best < 0)
      return false;
    if (!opens(t_[best])) {
      // All operators of the loosest kind at this level.
      bool any = false;
      for (const char *op : {"||", "&&"}) {
        for (int i = b; i < e; i++)
          if (isLogic(i, op) && t_[i].parent == t_[best].parent) {
            t_[i + 1].nl = 1;
            any = true;
          }
        if (any)
          return true;
      }
      return false;
    }
    spread(best);
    return true;
  }
  void spread(int o) {
    t_[o].broken = t_[o].split = true;
    for (int i = o + 1; i <= t_[o].partner; i++)
      if (t_[i].parent == o || i == t_[o].partner)
        t_[i].nl = breaks(i);
  }

  // If one block of an 'if' has lines of its own, so have the others.
  bool evenOut() {
    bool again = false;
    for (int i = 1; i < (int)t_.size(); i++) {
      if (!(t_[i].marks & Else) || !is(i - 1, "}"))
        continue;
      int a = t_[i - 1].partner, b = i + 1;
      while (!(t_[b].marks & (Body | Nested)) || t_[b].parent != t_[i].parent)
        b++;
      if (!(t_[b].marks & Body) || t_[a].broken == t_[b].broken)
        continue;
      int o = t_[a].broken ? b : a;
      if (t_[o].partner == o + 1)
        continue;
      spread(o);
      again = true;
    }
    return again;
  }

  std::string print() {
    struct Line {
      std::string code, comment;
      int column = 0; // of the comment in the source
      int width = 0;
    };
    std::vector<Line> lines(1);
    for (int i = 0; i < (int)t_.size(); i++) {
      const Piece &p = t_[i];
      if (p.nl)
        lines.resize(lines.size() + p.nl);
      Line &l = lines.back();
      bool first = p.nl || !i;
      if (p.line && !first) {
        l.comment = p.text;
        l.column = p.column;
        continue;
      }
      if (dropped(i))
        continue;
      if (first)
        l.code = std::string(p.start, ' ');
      else if (space(i))
        l.code += ' ';
      l.code += p.comment ? comment(p, p.start) : p.text;
      if (addsComma(i))
        l.code += ',';
    }
    for (auto &l : lines)
      l.width = width(std::string_view(l.code).substr(l.code.rfind('\n') + 1));
    // Comments that were in one column stay so.
    for (size_t i = 0; i < lines.size();) {
      size_t e = i;
      int most = 0;
      for (; e < lines.size() && !lines[e].comment.empty() && lines[e].column == lines[i].column; e++)
        most = std::max(most, lines[e].width);
      for (size_t k = i; k < e; k++)
        lines[k].code += std::string(most - lines[k].width + 1, ' ') + lines[k].comment;
      i = std::max(e, i + 1);
    }
    std::string out;
    for (auto &l : lines)
      out += l.code + "\n";
    return t_.empty() ? "" : out;
  }

  // The further lines of a block comment move along with its first one.
  static std::string comment(const Piece &p, int column) {
    std::string out;
    for (size_t i = 0; i < p.text.size();) {
      size_t e = std::min(p.text.size(), p.text.find('\n', i));
      std::string line = p.text.substr(i, e - i);
      line.erase(line.find_last_not_of(" \t\r") + 1);
      if (i && !line.empty()) {
        size_t text = line.find_first_not_of(" \t");
        line = line.substr(text);
        int had = (int)text;
        line = std::string(std::max(0, had + column - p.column), ' ') + line;
      }
      out += line;
      if (e < p.text.size())
        out += '\n';
      i = e + 1;
    }
    return out;
  }

  const std::string &src_;
  std::vector<Piece> t_;
  int lines_ = 0, top_ = 0;
};

// What formatting must not change: the tokens, apart from commas before closing
// brackets, and the comments, apart from their spaces.
std::string essence(const std::string &s) {
  Diag quiet;
  std::string code, comments;
  size_t at = 0;
  for (auto &t : lex(quiet, quiet.addFile("", s), true)) {
    bool end = t.kind == Tok::End;
    for (size_t to = end ? s.size() : t.loc.begin; at < to; at++)
      if (!strchr(" \t\r\n", s[at]))
        comments += s[at];
    if (end)
      break;
    at = t.loc.end;
    if (t.kind == Tok::Punct && (t.text == ")" || t.text == "]" || t.text == "}") && code.ends_with("\n,\n"))
      code.resize(code.size() - 2);
    bool several = t.kind == Tok::Punct && t.text == ">>";
    code += several ? ">\n>\n" : s.substr(t.loc.begin, at - t.loc.begin) + "\n";
  }
  return code + comments;
}

} // namespace

bool format(Diag &diag, uint32_t file, std::string &out) {
  unsigned before = diag.errors();
  TokenLayout layout;
  parseModule(diag, file, true, false, &layout);
  auto toks = lex(diag, file);
  if (diag.errors() != before)
    return false;
  const std::string &src = diag.file(file).text;
  out = Formatter(src, std::move(toks), std::move(layout)).run();
  if (essence(out) != essence(src)) {
    diag.error({file, 0, 0}, "E0001", "internal error: formatting would have changed this program; it was left alone");
    return false;
  }
  return true;
}

} // namespace c30
