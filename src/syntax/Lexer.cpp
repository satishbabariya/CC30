#include "syntax/Lexer.h"
#include <cstdlib>
#include <cstring>
#include <unordered_set>

namespace c30 {
namespace {

const std::unordered_set<std::string> kKeywords = {
    // RFC-0002 §5.1 - §5.5. `guard` is only special at the start of a statement,
    // because RFC-0008 also uses it as a name.
    "if", "else", "switch", "match", "for", "while", "do", "break", "continue", "return", "goto",
    "defer", "fn", "struct", "union", "enum", "type", "const", "static", "extern",
    "export", "private", "import", "module", "let", "var", "protocol", "impl", "void", "bool", "unsafe",
    "closure", "thread", "spawn", "join", "atomic", "comptime",
    // §5.6, reserved for legacy mode. `sizeof` is also used by RFC-0016.
    "auto", "register", "volatile", "restrict", "sizeof", "typedef", "inline",
    // Used throughout the RFCs but missing from the §5 lists.
    "true", "false", "null", "defer_on_err"};

const std::unordered_set<std::string> kSuffixes = {"u",   "i",   "l",   "ll",    "i8",    "i16", "i32", "i64",
                                                   "u8",  "u16", "u32", "u64",   "usize", "isize", "f32", "f64"};

// Longest first: maximal munch.
const char *const kPuncts[] = {"<<=", ">>=", "...", "==", "!=", "<=", ">=", "&&", "||", "<<", ">>",
                               "+=",  "-=",  "*=",  "/=", "%=", "&=", "|=", "^=", "++", "--", "->",
                               "=>",  "::",  "..",  "+",  "-",  "*",  "/",  "%",  "<",  ">",  "!",
                               "&",   "|",   "^",   "~",  "=",  "?",  "(",  ")",  "{",  "}",  "[",
                               "]",   ";",   ",",   ".",  ":",  "@",  "#"};

bool isLetter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool isDigit(char c) { return c >= '0' && c <= '9'; }
bool isWord(char c) { return isLetter(c) || isDigit(c) || c == '_'; }
int hexVal(char c) {
  if (isDigit(c)) return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

class Lexer {
public:
  Lexer(Diag &d, uint32_t f, bool legacy) : d_(d), f_(f), s_(d.file(f).text), legacy_(legacy) {}

  std::vector<Token> run() {
    checkUtf8();
    for (;;) {
      skipTrivia();
      if (p_ >= s_.size())
        break;
      next();
    }
    // C libraries declare such names, so files that import headers can use them.
    for (size_t i = 0; i + 2 < out_.size(); i++)
      legacy_ |= out_[i].is("import") && out_[i + 1].isIdent("legacy") && out_[i + 2].kind == Tok::Str;
    for (auto &[l, name] : reserved_)
      if (!legacy_)
        d_.error(l, "E0204", "identifier '" + name + "' is reserved")
            .help("identifiers may not start with '__' or '_' and an uppercase letter");
    Token e;
    e.loc = at(s_.size(), s_.size());
    out_.push_back(e);
    return std::move(out_);
  }

private:
  Loc at(size_t b, size_t e) { return {f_, (uint32_t)b, (uint32_t)e}; }
  char ch(size_t o = 0) { return p_ + o < s_.size() ? s_[p_ + o] : '\0'; }

  void checkUtf8() {
    for (size_t i = 0; i < s_.size();) {
      size_t n = utf8Len(i);
      if (!n) {
        d_.error(at(i, i + 1), "E0201", "source file is not valid UTF-8");
        return;
      }
      i += n;
    }
  }
  // Length of the UTF-8 sequence at i, or 0 when it is malformed.
  size_t utf8Len(size_t i, uint32_t *cpOut = nullptr) {
    unsigned char c = s_[i];
    size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
    if (!n || i + n > s_.size())
      return 0;
    uint32_t cp = n == 1 ? c : c & (0xFF >> (n + 1));
    for (size_t k = 1; k < n; k++) {
      unsigned char t = s_[i + k];
      if ((t & 0xC0) != 0x80)
        return 0;
      cp = cp << 6 | (t & 0x3F);
    }
    static const uint32_t kMin[] = {0, 0, 0x80, 0x800, 0x10000};
    if (cp < kMin[n] || cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000))
      return 0;
    if (cpOut)
      *cpOut = cp;
    return n;
  }

  void skipTrivia() {
    for (;;) {
      char c = ch();
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
        p_++;
      } else if (c == '/' && ch(1) == '/') {
        while (p_ < s_.size() && s_[p_] != '\n')
          p_++;
      } else if (c == '/' && ch(1) == '*') {
        size_t b = p_;
        int depth = 0; // §9.2: nesting is permitted
        do {
          if (p_ >= s_.size()) {
            d_.error(at(b, b + 2), "E0202", "unterminated block comment");
            return;
          }
          if (ch() == '/' && ch(1) == '*')
            depth++, p_ += 2;
          else if (ch() == '*' && ch(1) == '/')
            depth--, p_ += 2;
          else
            p_++;
        } while (depth);
      } else {
        return;
      }
    }
  }

  void next() {
    size_t b = p_;
    char c = ch();
    Token t;
    if (c == 'r' && ch(1) == '"') {
      p_ += 2;
      while (p_ < s_.size() && ch() != '"')
        t.text += s_[p_++];
      if (p_ >= s_.size())
        d_.error(at(b, b + 2), "E0203", "unterminated string literal");
      p_++;
      t.kind = Tok::Str;
    } else if (isLetter(c) || c == '_') {
      while (isWord(ch()))
        p_++;
      t.text = s_.substr(b, p_ - b);
      t.kind = kKeywords.count(t.text) ? Tok::Keyword : Tok::Ident;
      if (t.text.size() > 1 && t.text[0] == '_' && (t.text[1] == '_' || (t.text[1] >= 'A' && t.text[1] <= 'Z')))
        reserved_.push_back({at(b, p_), t.text});
    } else if (isDigit(c)) {
      number(t);
    } else if (c == '"') {
      p_++;
      while (p_ < s_.size() && ch() != '"' && ch() != '\n') {
        uint32_t cp;
        bool byte;
        if (!escaped(cp, byte))
          continue;
        if (byte)
          t.text += (char)cp;
        else
          appendUtf8(t.text, cp);
      }
      if (ch() != '"')
        d_.error(at(b, b + 1), "E0203", "unterminated string literal");
      else
        p_++;
      t.kind = Tok::Str;
    } else if (c == '\'') {
      p_++;
      uint32_t cp = 0;
      bool byte;
      if (ch() == '\'' || ch() == '\n' || !escaped(cp, byte) || ch() != '\'') {
        size_t e = p_; // skip a literal that is merely too long
        while (e < s_.size() && s_[e] != '\n' && s_[e] != '\'')
          e++;
        if (e < s_.size() && s_[e] == '\'')
          p_ = e;
        d_.error(at(b, p_ + 1), "E0205", "malformed character literal");
      }
      if (ch() == '\'')
        p_++;
      t.kind = Tok::Char;
      t.ival = cp;
    } else {
      for (const char *q : kPuncts) {
        size_t n = strlen(q);
        if (s_.compare(p_, n, q) == 0) {
          t.kind = Tok::Punct;
          t.text = q;
          p_ += n;
          break;
        }
      }
      if (t.kind == Tok::End) {
        size_t n = utf8Len(p_);
        p_ += n ? n : 1;
        auto &e = d_.error(at(b, p_), "E0206", "unknown token");
        if (n > 1)
          e.help("identifiers are ASCII only; other characters may appear in strings and comments");
        return;
      }
    }
    t.loc = at(b, p_);
    out_.push_back(std::move(t));
  }

  // Reads one possibly escaped character. `byte` is set for \xNN, which names
  // a raw byte rather than a code point.
  bool escaped(uint32_t &cp, bool &byte) {
    byte = false;
    if (ch() != '\\') {
      size_t n = utf8Len(p_, &cp);
      p_ += n ? n : 1;
      return n != 0;
    }
    size_t b = p_++;
    char c = ch();
    p_++;
    switch (c) {
    case 'n': cp = '\n'; return true;
    case 't': cp = '\t'; return true;
    case 'r': cp = '\r'; return true;
    case '0': cp = 0; return true;
    case '\\': case '\'': case '"': cp = c; return true;
    case 'x': {
      int h = hexVal(ch()), l = h < 0 ? -1 : hexVal(ch(1));
      if (l >= 0) {
        cp = h * 16 + l;
        byte = true;
        p_ += 2;
        return true;
      }
    }
    }
    d_.error(at(b, p_), "E0207", "unknown escape sequence");
    return false;
  }

  static void appendUtf8(std::string &o, uint32_t cp) {
    if (cp < 0x80) {
      o += (char)cp;
    } else if (cp < 0x800) {
      o += (char)(0xC0 | cp >> 6);
      o += (char)(0x80 | (cp & 63));
    } else if (cp < 0x10000) {
      o += (char)(0xE0 | cp >> 12);
      o += (char)(0x80 | (cp >> 6 & 63));
      o += (char)(0x80 | (cp & 63));
    } else {
      o += (char)(0xF0 | cp >> 18);
      o += (char)(0x80 | (cp >> 12 & 63));
      o += (char)(0x80 | (cp >> 6 & 63));
      o += (char)(0x80 | (cp & 63));
    }
  }

  void number(Token &t) {
    size_t b = p_;
    int base = 10;
    if (ch() == '0' && (ch(1) == 'x' || ch(1) == 'b' || ch(1) == 'o')) {
      base = ch(1) == 'x' ? 16 : ch(1) == 'b' ? 2 : 8;
      p_ += 2;
    }
    size_t digits = p_;
    bool overflow = false;
    while (hexVal(ch()) >= 0 && hexVal(ch()) < base) {
      unsigned __int128 v = (unsigned __int128)t.ival * base + hexVal(ch());
      overflow |= v >> 64 != 0;
      t.ival = (uint64_t)v;
      p_++;
    }
    bool bad = p_ == digits;
    t.kind = Tok::Int;
    if (base == 10) {
      bool frac = ch() == '.' && isDigit(ch(1));
      size_t e = p_;
      if (frac) {
        e++;
        while (e < s_.size() && isDigit(s_[e])) e++;
      }
      if (e < s_.size() && (s_[e] == 'e' || s_[e] == 'E')) {
        size_t x = e + 1;
        if (x < s_.size() && (s_[x] == '+' || s_[x] == '-')) x++;
        if (x < s_.size() && isDigit(s_[x])) {
          while (x < s_.size() && isDigit(s_[x])) x++;
          e = x;
          frac = true;
        }
      }
      if (frac) {
        t.kind = Tok::Float;
        t.fval = strtod(s_.substr(b, e - b).c_str(), nullptr);
        p_ = e;
      }
    }
    size_t sb = p_;
    while (isWord(ch()))
      p_++;
    if (p_ > sb) {
      if (s_[sb] == '_')
        sb++;
      t.suffix = s_.substr(sb, p_ - sb);
      if (!kSuffixes.count(t.suffix))
        bad = true;
      if (t.suffix == "u") t.suffix = "u32";
      if (t.suffix == "i") t.suffix = "i32";
      if (t.suffix == "l" || t.suffix == "ll") t.suffix = "i64";
      bool fs = t.suffix[0] == 'f';
      if (t.kind == Tok::Float && !fs)
        bad = true;
      if (t.kind == Tok::Int && fs && base == 10) {
        t.kind = Tok::Float;
        t.fval = strtod(s_.substr(digits, sb - digits).c_str(), nullptr);
      } else if (t.kind == Tok::Int && fs) {
        bad = true;
      }
    }
    if (bad)
      d_.error(at(b, p_), "E0208", "malformed numeric literal");
    else if (overflow && t.kind == Tok::Int)
      d_.error(at(b, p_), "E0209", "integer literal does not fit in 64 bits");
  }

  Diag &d_;
  uint32_t f_;
  const std::string &s_;
  size_t p_ = 0;
  std::vector<Token> out_;
  bool legacy_; // declared in a C header, or next to imports of one
  std::vector<std::pair<Loc, std::string>> reserved_;
};

} // namespace

std::vector<Token> lex(Diag &diag, uint32_t file, bool legacy) { return Lexer(diag, file, legacy).run(); }

bool isKeyword(const std::string &s) { return kKeywords.count(s); }

} // namespace c30
