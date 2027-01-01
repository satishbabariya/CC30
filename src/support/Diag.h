// Source files, locations and diagnostics.
#pragma once
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace c30 {

struct Loc {
  uint32_t file = 0, begin = 0, end = 0;
  // Smallest range covering both locations (they must share a file).
  Loc to(Loc o) const { return {file, begin, o.end > end ? o.end : end}; }
};

struct SourceFile {
  std::string path, text;
  std::vector<uint32_t> lineStarts;
  // For module interfaces: the file they were made from, and the line in it
  // that each line shows (0: none).
  std::string origin;
  std::vector<unsigned> shown;
};

struct Note {
  std::string kind; // "note" or "help"
  std::string text;
  Loc loc;
  bool hasLoc = false;
};

// Handle returned by Diag::error/warn so that callers can chain notes.
struct DiagRecord {
  bool isError = true;
  std::string code, message, label;
  Loc loc;
  std::vector<Note> notes;
  DiagRecord &note(Loc l, std::string t) {
    notes.push_back({"note", std::move(t), l, true});
    return *this;
  }
  DiagRecord &note(std::string t) {
    notes.push_back({"note", std::move(t), {}, false});
    return *this;
  }
  // Reports the problem at `l` instead, with a note at the old place.
  void moveTo(Loc l, std::string why) {
    note(loc, std::move(why));
    label.clear();
    loc = l;
  }
  DiagRecord &help(std::string t) {
    notes.push_back({"help", std::move(t), {}, false});
    return *this;
  }
};

class Diag {
public:
  bool warningsAsErrors = false;

  uint32_t addFile(std::string path, std::string text);
  const SourceFile &file(uint32_t id) const { return *files_[id]; }
  void lineCol(Loc l, unsigned &line, unsigned &col) const;
  // The same for the file that the user wrote. Returns its path.
  const std::string &origin(Loc l, unsigned &line, unsigned &col) const;
  // Reads the "//@" comments of a .c30i file.
  const std::string &readOrigins(uint32_t file);
  // "path:line:col", used in diagnostics and trap messages.
  std::string str(Loc l) const;

  DiagRecord &error(Loc l, std::string code, std::string msg);
  DiagRecord &last() { return *pending_.back(); }
  DiagRecord &warn(Loc l, std::string code, std::string msg);
  // Prints everything reported since the last flush, dropping duplicates
  // (each instance of a generic function repeats the errors in its body).
  void flush();
  unsigned errors() const { return errors_; }
  unsigned printedErrors() const { return printed_; }

private:
  void snippet(std::string &out, Loc l, const std::string &label, char mark) const;
  std::vector<std::unique_ptr<SourceFile>> files_;
  std::vector<std::unique_ptr<DiagRecord>> pending_;
  std::set<std::string> seen_;
  unsigned errors_ = 0, printed_ = 0;
};

} // namespace c30
