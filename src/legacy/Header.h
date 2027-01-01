// Importing C headers (RFC-0006, "Header Interoperability").
#pragma once
#include <map>
#include <string>
#include <vector>

namespace c30 {

struct Header {
  std::string source;                         // the same declarations written in CC30
  std::map<std::string, std::string> skipped; // what has no equivalent, and why
  std::vector<std::string> files;             // it and what it includes, without system headers
  std::string error;                          // not empty if the header cannot be used
};

// Reads the C header `name` with clang. `dirs` are searched before the
// system's own directories.
Header readHeader(const std::string &name, const std::vector<std::string> &dirs,
                  const std::vector<std::string> &flags = {}); // for clang

} // namespace c30
