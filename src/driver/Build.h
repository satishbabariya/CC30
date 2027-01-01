// Projects: 'c30c build' and friends (RFC-0021 §5, §8).
#pragma once
#include "driver/Manifest.h"
#include "sema/Program.h"
#include <functional>

namespace c30 {

struct Project {
  Manifest manifest;
  std::vector<std::string> sourceDirs; // its own, then those of its dependencies
  std::vector<std::string> main;       // src/main.c30, or every module of a library
  bool isLibrary = false;
};

// Looks for a project in the current directory and those around it, and makes
// its directory the current one. Prints an error if there is none or it is broken.
bool openProject(Project &p);
// Every .c30 file in `dir`, sorted.
std::vector<std::string> sourcesIn(const std::string &dir);

// A process that runs at the same time as others.
struct Job {
  std::vector<std::string> command;
  std::string log;     // receives its output
  int status = -1;     // exit status; 128 + the signal; -1 if it ran out of time
  long milliseconds = 0;
};
// Runs all of them, at most `limit` at a time. Calls done(i) in order.
void runJobs(std::vector<Job> &jobs, unsigned limit, unsigned timeoutSeconds, const std::function<void(size_t)> &done);
// Runs one and waits for it.
int spawn(const std::vector<std::string> &args);

// Compiles each module of a loaded program that changed, or whose imports did,
// to an object file in `cache`. `flags` are passed on to the compiler.
bool buildModules(Program &p, const std::string &cache, const std::vector<std::string> &flags, unsigned limit,
                  std::vector<std::string> &objects);

// What a Makefile for a project consists of.
struct MakeRules {
  std::string output, cache;            // the program or library; where object files go
  std::vector<std::string> cc;          // the C compiler
  std::vector<std::string> modules;     // what compiles modules, without "c30c"
  std::vector<std::string> cFlags;      // what compiles C files
  std::vector<std::string> cFiles;
  std::vector<std::string> linkBefore, linkAfter; // around the object files; both empty: 'ar' makes a library
  std::vector<std::string> wholeFiles;  // if not empty, all modules are compiled at once from these
};
// Prints it. False, with an error, if make cannot express it.
bool printMakefile(Program &p, const MakeRules &r);

} // namespace c30
