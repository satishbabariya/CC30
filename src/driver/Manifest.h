// Project manifests, project.c30.toml (RFC-0021 §5).
#pragma once
#include <map>
#include <string>
#include <vector>

namespace c30 {

struct Manifest {
  struct Dependency {
    std::string name, version, path; // path: as written, relative to the manifest, or inside the repository
    std::string git;                 // where the repository is, if it is not a local directory
    std::string refKind, ref;        // "tag", "branch" or "rev" and which; empty: the repository's default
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
// What project.c30.lock says about a dependency from a repository.
struct Locked {
  std::string git, refKind, ref, commit;
};
using Lock = std::map<std::string, Locked>; // by name
// Both return an error or "". A lock file that does not exist is empty.
std::string readLock(const std::string &file, Lock &lock);
std::string lockText(const Lock &lock);
bool isCommit(const std::string &s); // a complete hash

// Does `version` satisfy e.g. ">=1.0.0, <2.0.0"? A plain "1.2.0" accepts every
// later version with the same major number.
bool satisfies(const std::string &version, const std::string &constraint);

} // namespace c30
