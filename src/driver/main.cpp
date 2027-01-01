// c30c: command line driver (RFC-0021 §4).
#include "codegen/CodeGen.h"
#include "legacy/Header.h"
#include "sema/Program.h"
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <fnmatch.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace c30;
namespace fs = std::filesystem;
extern char **environ;

static const char kUsage[] = R"(usage: c30c <files> [options]         compile and link
       c30c run <files> [options]     compile, link and run
       c30c check <files> [options]   report errors without generating code
       c30c test <files> [options]    run @test functions
       c30c header <name.h> [options] show what 'import legacy' makes of a C header

A .c file among <files> is compiled by the C compiler ($CC or cc) and linked in.

options:
  --version
  -o <file>                 output file
  -c                        stop after producing an object file
  --emit=obj|asm|llvm-ir|mir
  -O0 -O1 -O2 -O3 -Os       optimization level (default -O0)
  -g                        add debug information (-g0: leave it out, the default)
  --release                 same as -O2, and sets IS_RELEASE
  -D NAME=VALUE             set a 'comptime' constant
  --feature=<name>          make feature("name") true
  --root=<dir>              where imported modules are looked up
                            (default: directory of the first file)
  -I <dir>                  where C headers are looked up
  --stdlib=<dir>            additional module directory
  --freestanding            no libc: traps use a trap instruction
  --link-lib=<name>  --link-path=<dir>
  -Werror                   treat warnings as errors
  --filter <pattern>        (test) run matching tests only
  --comptime-recursion-limit=<n>  --comptime-iteration-limit=<n>
)";

static int spawn(const std::vector<std::string> &args, int out = -1) {
  std::vector<char *> argv;
  for (auto &a : args)
    argv.push_back(const_cast<char *>(a.c_str()));
  argv.push_back(nullptr);
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  if (out >= 0) {
    posix_spawn_file_actions_adddup2(&fa, out, 1);
    posix_spawn_file_actions_adddup2(&fa, out, 2);
  }
  pid_t pid;
  int e = posix_spawnp(&pid, argv[0], &fa, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&fa);
  if (e) {
    fprintf(stderr, "error: cannot run '%s': %s\n", argv[0], strerror(e));
    return 127;
  }
  int st;
  while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
  }
  return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

// Runs each test in its own process, so that a trap fails only that test.
static int runTests(Program &p, const std::string &exe, const std::string &filter, const fs::path &dir) {
  std::vector<std::pair<int, FnInst *>> sel;
  for (size_t i = 0; i < p.tests().size(); i++)
    if (filter.empty() || fnmatch(filter.c_str(), p.tests()[i]->name.c_str(), 0) == 0 ||
        fnmatch(filter.c_str(), p.tests()[i]->decl->name.c_str(), 0) == 0)
      sel.push_back({(int)i, p.tests()[i]});
  printf("Running %zu test%s...\n\n", sel.size(), sel.size() == 1 ? "" : "s");
  int failed = 0;
  auto now = std::chrono::steady_clock::now;
  auto start = now();
  for (auto &[i, f] : sel) {
    std::string log = (dir / "test.log").string();
    int fd = open(log.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
    auto t0 = now();
    fflush(stdout);
    int st = spawn({exe, std::to_string(i)}, fd);
    long ms = std::chrono::duration_cast<std::chrono::milliseconds>(now() - t0).count();
    std::string dots(f->name.size() < 40 ? 40 - f->name.size() : 3, '.');
    printf("  %s %s %s (%ldms)\n", f->name.c_str(), dots.c_str(), st ? "FAIL" : "OK", ms);
    if (st) {
      failed++;
      lseek(fd, 0, SEEK_SET);
      char buf[4096];
      std::string text;
      for (ssize_t n; (n = read(fd, buf, sizeof buf)) > 0;)
        text.append(buf, n);
      size_t b = 0;
      while (b < text.size()) {
        size_t e = text.find('\n', b);
        printf("    %s\n", text.substr(b, e - b).c_str());
        b = e == std::string::npos ? text.size() : e + 1;
      }
    }
    close(fd);
  }
  double s = std::chrono::duration<double>(now() - start).count();
  printf("\nResults: %zu passed, %d failed (%.1fs)\n", sel.size() - failed, failed, s);
  return failed ? 1 : 0;
}

int main(int argc, char **argv) {
  std::vector<std::string> files, cFiles, inputs, link;
  std::string out, root, stdlib, filter, mode = "compile", emit = "obj";
  CodeGenOptions cg;
  Options opt;
  bool objOnly = false, werror = false, release = false;
  auto usage = [&](const std::string &m) {
    fprintf(stderr, "error: %s\n\n%s", m.c_str(), kUsage);
    return 2;
  };
  int i = 1;
  if (argc > 1) {
    std::string a = argv[1];
    if (a == "run" || a == "check" || a == "test" || a == "header") {
      mode = a;
      i++;
    } else if (a == "build" || a == "fmt" || a == "doc" || a == "clean") {
      fprintf(stderr, "error: 'c30c %s' is not implemented yet (RFC-0021)\n", a.c_str());
      return 2;
    }
  }
  for (; i < argc; i++) {
    std::string a = argv[i];
    auto starts = [&](const char *p) { return a.rfind(p, 0) == 0; };
    auto val = [&] { return a.substr(a.find('=') + 1); };
    auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
    if (a == "-h" || a == "--help") {
      fputs(kUsage, stdout);
      return 0;
    } else if (a == "--version") {
      puts("c30c " C30_VERSION);
      return 0;
    } else if (a == "-o") out = next();
    else if (a == "-c") objOnly = true;
    else if (starts("--emit=")) emit = val();
    else if (starts("-O") && a.size() == 3 && strchr("0123s", a[2])) cg.opt = a[2];
    else if (a == "-g" || a == "-g0") cg.debug = a == "-g";
    else if (a == "--release") release = true;
    else if (starts("-D")) {
      std::string d = a.size() > 2 ? a.substr(2) : next();
      size_t eq = d.find('=');
      opt.defines[d.substr(0, eq)] = eq == std::string::npos ? "true" : d.substr(eq + 1);
    } else if (starts("--feature=")) opt.features.insert(val());
    else if (starts("--root=")) root = val();
    else if (starts("--stdlib=")) stdlib = val();
    else if (starts("-I")) opt.includeDirs.push_back(a.size() > 2 ? a.substr(2) : next());
    else if (a == "--freestanding") opt.freestanding = true;
    else if (starts("--link-lib=")) link.push_back("-l" + val());
    else if (starts("--link-path=")) link.push_back("-L" + val());
    else if (a == "-Werror") werror = true;
    else if (a == "-Wall") {
    } else if (a == "--filter") filter = next();
    else if (starts("--comptime-recursion-limit=")) opt.recursionLimit = strtoul(val().c_str(), nullptr, 10);
    else if (starts("--comptime-iteration-limit=")) opt.iterationLimit = strtoull(val().c_str(), nullptr, 10);
    else if (a[0] == '-') return usage("unknown option '" + a + "'");
    else if (fs::path(a).extension() == ".o" || fs::path(a).extension() == ".c30o" || fs::path(a).extension() == ".a" || fs::path(a).extension() == ".so")
      inputs.push_back(a); // archives resolve in the order given
    else if (fs::path(a).extension() == ".c") cFiles.push_back(a);
    else files.push_back(a);
  }
  if (files.empty())
    return usage("no input files");
  if (mode == "header") {
    std::vector<std::string> dirs = {"."};
    dirs.insert(dirs.end(), opt.includeDirs.begin(), opt.includeDirs.end());
    for (auto &f : files) {
      Header h = readHeader(f, dirs);
      if (!h.error.empty()) {
        fprintf(stderr, "error: cannot import '%s': %s\n", f.c_str(), h.error.c_str());
        return 1;
      }
      fputs(h.source.c_str(), stdout);
      for (auto &[name, why] : h.skipped)
        if (name[0] != '_')
          printf("// %s: %s\n", name.c_str(), why.c_str());
    }
    return 0;
  }
  if (!cFiles.empty() && mode == "compile" && (objOnly || emit != "obj"))
    return usage("C files are only used when linking; compile '" + cFiles[0] + "' with the C compiler");
  if (emit != "obj" && emit != "asm" && emit != "llvm-ir" && emit != "mir")
    return usage("unknown --emit kind '" + emit + "'");
  if (release && cg.opt == '0')
    cg.opt = '2';
  opt.defines.insert({"IS_RELEASE", release ? "true" : "false"});
  opt.defines.insert({"IS_DEBUG", release ? "false" : "true"});
#if defined(__aarch64__)
  opt.defines.insert({"ARCH", "aarch64"});
#endif
#if defined(__APPLE__)
  opt.defines.insert({"TARGET_OS", "macos"});
#endif
  if (opt.freestanding)
    opt.defines["TARGET_OS"] = "none";
  if (root.empty())
    root = fs::path(files[0]).parent_path().string();
  if (root.empty())
    root = ".";

  Diag diag;
  diag.warningsAsErrors = werror;
  Program prog(diag, opt);
  bool ok = prog.load(files, root, stdlib);
  if (ok) {
    prog.check();
    // The checks below assume well-typed code.
    for (auto &f : prog.instances())
      prog.analyze(*f);
  }
  bool needMain = (mode == "run") || (mode == "compile" && emit == "obj" && !objOnly);
  if (ok && !diag.errors() && needMain && !opt.freestanding && !prog.mainFn()) {
    diag.flush();
    fprintf(stderr, "error: no 'main' function (use -c to build an object file)\n");
    return 1;
  }
  diag.flush();
  if (diag.errors()) {
    unsigned n = diag.printedErrors();
    fprintf(stderr, "%u error%s\n", n, n == 1 ? "" : "s");
    return 1;
  }
  if (!ok)
    return 1;
  if (mode == "check")
    return 0;
  if (emit == "mir") {
    for (auto &f : prog.instances())
      if (f->decl->body && !f->mod->isPrelude)
        fputs(dump(prog.tc, *f).c_str(), stdout);
    return 0;
  }
  std::string stem = fs::path(files[0]).stem().string();
  cg.mainFile = files[0];
  cg.testMain = mode == "test";
  cg.wantMain = cg.testMain || prog.mainFn();
  if (mode == "compile" && (emit != "obj" || objOnly)) {
    cg.emit = emit == "asm" ? CodeGenOptions::Asm : emit == "llvm-ir" ? CodeGenOptions::LLVMIR : CodeGenOptions::Obj;
    if (out.empty())
      out = stem + (emit == "asm" ? ".s" : emit == "llvm-ir" ? ".ll" : ".c30o");
    if (out == "-")
      out = "/dev/stdout";
    return generate(prog, cg, out) ? 0 : 1;
  }
  char tmpl[] = "/tmp/c30c-XXXXXX";
  if (!mkdtemp(tmpl)) {
    perror("error: mkdtemp");
    return 1;
  }
  fs::path dir = tmpl;
  std::string obj = (dir / "out.o").string();
  std::string exe = mode == "compile" ? (out.empty() ? stem : out) : (dir / "prog").string();
  int rc = 1;
  if (generate(prog, cg, obj)) {
    const char *cc = getenv("CC");
    std::vector<std::string> cmd = {cc && *cc ? cc : "cc", "-o", exe, obj};
    if (!cFiles.empty())
      cmd.push_back(std::string("-O") + cg.opt);
    if (cg.debug)
      cmd.push_back("-g");
    for (auto &d : opt.includeDirs)
      cmd.push_back("-I" + d);
    cmd.insert(cmd.end(), cFiles.begin(), cFiles.end());
    cmd.insert(cmd.end(), inputs.begin(), inputs.end());
    cmd.insert(cmd.end(), link.begin(), link.end());
    if (opt.freestanding)
      cmd.insert(cmd.end(), {"-nostdlib", "-static"});
    else
      cmd.push_back("-pthread");
    rc = spawn(cmd);
    if (rc)
      fprintf(stderr, "error: linking failed\n");
    else if (mode == "run")
      rc = spawn({exe});
    else if (mode == "test")
      rc = runTests(prog, exe, filter, dir);
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
  return rc;
}
