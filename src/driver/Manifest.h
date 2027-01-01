// Project manifests, project.c30.toml (RFC-0021 §5).
#pragma once
#include <map>
#include <string>
#include <vector>

namespace c30 {

struct Manifest {
  struct Dependency {
    std::string name, version, path; // path: as written, relative to the manifest
    unsigned line = 0;
  };
  std::string name, version, optimization = "debug", target, filter;
  unsigned timeout = 60; // seconds for each test
  std::vector<Dependency> dependencies;
  std::map<std::string, std::string> defines; // [comptime]
  std::vector<std::string> cSources, includeDirs, linkLibs, linkPaths, features;
};

// Reads `file`. Returns an error such as "project.c30.toml:3: ...", or "".
std::string readManifest(const std::string &file, Manifest &m);
// Does `version` satisfy e.g. ">=1.0.0, <2.0.0"? A plain "1.2.0" accepts every
// later version with the same major number.
bool satisfies(const std::string &version, const std::string &constraint);

} // namespace c30
