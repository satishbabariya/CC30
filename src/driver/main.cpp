// c30c: command line driver (RFC-0021 §4).
#include "codegen/CodeGen.h"
#include "driver/Build.h"
#include "legacy/Header.h"
#include "sema/Program.h"
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>
#include <fnmatch.h>
#include <unistd.h>

using namespace c30;
namespace fs = std::filesystem;

static const char kUsage[] = R"(usage: c30c <files> [options]         compile and link
       c30c run <files> [options]     compile, link and run
       c30c check <files> [options]   report errors without generating code
       c30c test <files> [options]    run @test functions
       c30c header <name.h> [options] show what 'import legacy' makes of a C header

       c30c build [options]           build the project in this directory
       c30c run|check|test [options]  the same as above, for a project
       c30c clean                     remove what 'build' made

A project has a file project.c30.toml and its modules in src. Programs start in
src/main.c30; without that file the project is a library.

A .c file among <files> is compiled by the C compiler ($CC or cc) and linked in.

options:
  --version
  -o <file>                 output file
  -c                        stop after producing an object file
  --emit=obj|asm|llvm-ir|mir|c30i
                            (c30i: the interface of the module in the first file)
  --interfaces=<dir>        compile only the given files, and take what they
                            import from the .c30i files in this directory
  --interface-out=<file>    also write the interface of the first file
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
  --jobs=<n>                (test, build) how many processes run at a time
  --timeout=<seconds>       (test) stop a test that takes longer (default 60)
  --verbose                 (test) show the output of every test
  --comptime-recursion-limit=<n>  --comptime-iteration-limit=<n>
)";

// Runs each test in its own process, so that a trap fails only that test.
static int runTests(Program &p, const std::string &exe, const std::string &filter, unsigned jobs, unsigned timeout, bool verbose,
                    const fs::path &dir) {
  std::vector<FnInst *> sel;
  std::vector<Job> runs;
  for (size_t i = 0; i < p.tests().size(); i++) {
    FnInst *f = p.tests()[i];
    if (!filter.empty() && fnmatch(filter.c_str(), f->name.c_str(), 0) && fnmatch(filter.c_str(), f->decl->name.c_str(), 0))
      continue;
    sel.push_back(f);
    runs.push_back({{exe, std::to_string(i)}, (dir / (std::to_string(i) + ".log")).string()});
  }
  printf("Running %zu test%s...\n\n", sel.size(), sel.size() == 1 ? "" : "s");
  fflush(stdout);
  int failed = 0;
  auto start = std::chrono::steady_clock::now();
  runJobs(runs, jobs, timeout, [&](size_t i) {
    const std::string &name = sel[i]->name;
    const Job &r = runs[i];
    std::string dots(name.size() < 40 ? 40 - name.size() : 3, '.');
    printf("  %s %s %s (%ldms)\n", name.c_str(), dots.c_str(), r.status ? "FAIL" : "OK", r.milliseconds);
    failed += r.status != 0;
    if (r.status || verbose) {
      std::ifstream log(r.log);
      for (std::string line; std::getline(log, line);)
        printf("    %s\n", line.c_str());
    }
    if (r.status < 0)
      printf("    stopped after %u seconds\n", timeout);
    fflush(stdout);
  });
  double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  printf("\nResults: %zu passed, %d failed (%.1fs)\n", sel.size() - failed, failed, s);
  return failed ? 1 : 0;
}

int main(int argc, char **argv) {
  std::vector<std::string> files, cFiles, inputs, link;
  std::string interfaceOut, out, root, stdlib, filter, mode = "compile", emit = "obj";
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
    if (a == "run" || a == "check" || a == "test" || a == "header" || a == "build" || a == "clean") {
      mode = a;
      i++;
    } else if (a == "fmt" || a == "doc") {
      fprintf(stderr, "error: 'c30c %s' is not implemented yet (RFC-0021)\n", a.c_str());
      return 2;
    }
  }
  unsigned jobs = std::max(1u, std::thread::hardware_concurrency()), timeout = 60;
  bool verbose = false, optGiven = false;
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
    else if (starts("-O") && a.size() == 3 && strchr("0123s", a[2])) cg.opt = a[2], optGiven = true;
    else if (a == "-g" || a == "-g0") cg.debug = a == "-g";
    else if (a == "--release") release = true;
    else if (starts("-D")) {
      std::string d = a.size() > 2 ? a.substr(2) : next();
      size_t eq = d.find('=');
      opt.defines[d.substr(0, eq)] = eq == std::string::npos ? "true" : d.substr(eq + 1);
    } else if (starts("--feature=")) opt.features.insert(val());
    else if (starts("--interfaces=")) opt.interfaces = val();
    else if (starts("--interface-out=")) interfaceOut = val(), opt.makeInterfaces = true;
    else if (starts("--root=")) root = val();
    else if (starts("--stdlib=")) stdlib = val();
    else if (starts("-I")) opt.includeDirs.push_back(a.size() > 2 ? a.substr(2) : next());
    else if (a == "--freestanding") opt.freestanding = true;
    else if (starts("--link-lib=")) link.push_back("-l" + val());
    else if (starts("--link-path=")) link.push_back("-L" + val());
    else if (a == "-Werror") werror = true;
    else if (a == "-Wall") {
    } else if (a == "--filter") filter = next();
    else if (starts("--filter=")) filter = val();
    else if (starts("--jobs=")) jobs = std::max(1ul, strtoul(val().c_str(), nullptr, 10));
    else if (starts("--timeout=")) timeout = strtoul(val().c_str(), nullptr, 10);
    else if (a == "--verbose") verbose = true;
    else if (starts("--comptime-recursion-limit=")) opt.recursionLimit = strtoul(val().c_str(), nullptr, 10);
    else if (starts("--comptime-iteration-limit=")) opt.iterationLimit = strtoull(val().c_str(), nullptr, 10);
    else if (a[0] == '-') return usage("unknown option '" + a + "'");
    else if (fs::path(a).extension() == ".o" || fs::path(a).extension() == ".c30o" || fs::path(a).extension() == ".a" || fs::path(a).extension() == ".so")
      inputs.push_back(a); // archives resolve in the order given
    else if (fs::path(a).extension() == ".c") cFiles.push_back(a);
    else files.push_back(a);
  }
  Project project;
  std::string target;     // where the project's program or library goes
  bool separate = false;  // compile each module of the project on its own
  if (mode == "build" || mode == "clean" || (files.empty() && (mode == "run" || mode == "check" || mode == "test"))) {
    if (!files.empty() || !cFiles.empty())
      return usage("'c30c " + mode + "' takes no files; they belong to the project");
    if (objOnly || emit != "obj" || !root.empty() || !opt.interfaces.empty() || !interfaceOut.empty())
      return usage("-c, --emit, --root and --interfaces are only for single files");
    if (!openProject(project))
      return 1;
    const Manifest &m = project.manifest;
    if (mode == "clean") {
      std::error_code ec;
      fs::remove_all(".c30cache", ec);
      fs::remove_all("target", ec);
      return 0;
    }
#if defined(__aarch64__)
    const std::string host = "aarch64-linux";
#else
    const std::string host = "x86_64-linux";
#endif
    if (!m.target.empty() && m.target != host) {
      fprintf(stderr, "error: cannot build for '%s': cross compilation is not implemented yet (RFC-0021)\n", m.target.c_str());
      return 1;
    }
    release |= m.optimization != "debug";
    if (!optGiven && m.optimization == "size")
      cg.opt = 's';
    files = project.main;
    root = project.sourceDirs[0];
    opt.sourceDirs = {project.sourceDirs.begin() + 1, project.sourceDirs.end()};
    for (auto &[k, v] : m.defines)
      opt.defines.insert({k, v}); // -D comes first
    opt.features.insert(m.features.begin(), m.features.end());
    opt.includeDirs.insert(opt.includeDirs.end(), m.includeDirs.begin(), m.includeDirs.end());
    cFiles = m.cSources;
    for (auto &l : m.linkPaths)
      link.push_back("-L" + l);
    for (auto &l : m.linkLibs)
      link.push_back("-l" + l);
    if (filter.empty())
      filter = m.filter;
    if (timeout == 60)
      timeout = m.timeout;
    if (mode == "check" || mode == "test") {
      files = sourcesIn("src");
      if (mode == "test")
        for (auto &f : sourcesIn("tests"))
          files.push_back(f);
    } else {
      std::string dir = std::string("target/") + (release ? "release" : "debug");
      std::error_code ec;
      fs::create_directories(dir, ec);
      target = dir + "/" + (project.isLibrary ? "lib" + m.name + ".a" : m.name);
      // An optimized build is one piece, so that functions of other modules
      // can be inlined.
      separate = !release && cg.opt == '0';
      if (project.isLibrary && mode == "run") {
        fprintf(stderr, "error: a library cannot be run; programs have a file src/main.c30\n");
        return 1;
      }
    }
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
  if (emit != "obj" && emit != "asm" && emit != "llvm-ir" && emit != "mir" && emit != "c30i")
    return usage("unknown --emit kind '" + emit + "'");
  opt.makeInterfaces |= emit == "c30i" || separate;
  if (release && cg.opt == '0')
    cg.opt = '2';
  auto userDefines = opt.defines;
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
  if (ok && !project.main.empty())
    for (auto *m : prog.order())
      if (m->name.empty() && m->path != "src/main.c30") {
        diag.error({m->ast.file, 0, 0}, "E0603", "this file needs a module declaration").help("only src/main.c30 works without one");
        ok = false;
      }
  std::vector<std::string> objects;
  if (ok && separate) {
    diag.flush();
    std::vector<std::string> flags = {"-O0"};
    if (cg.debug)
      flags.push_back("-g");
    if (werror)
      flags.push_back("-Werror");
    if (opt.freestanding)
      flags.push_back("--freestanding");
    for (auto &[k, v] : userDefines)
      flags.push_back("-D" + k + "=" + v);
    for (auto &f : opt.features)
      flags.push_back("--feature=" + f);
    for (auto &d : opt.includeDirs)
      flags.push_back("-I" + d);
    if (!buildModules(prog, ".c30cache/debug", flags, jobs, objects))
      return 1;
    if (!project.isLibrary && !opt.freestanding && !prog.roots()[0]->symbols.count("main")) {
      fprintf(stderr, "error: no 'main' function in '%s'\n", files[0].c_str());
      return 1;
    }
  } else if (ok) {
    prog.check();
    // The checks below assume well-typed code.
    for (auto &f : prog.instances())
      prog.analyze(*f);
  }
  bool needMain = (mode == "run") || (mode == "compile" && emit == "obj" && !objOnly) || (mode == "build" && !project.isLibrary);
  if (ok && !separate && !diag.errors() && needMain && !opt.freestanding && !prog.mainFn()) {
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
  if (opt.makeInterfaces && !separate) { // of the first file
    if (emit == "c30i")
      interfaceOut = !out.empty() ? out : fs::path(files[0]).stem().string() + ".c30i";
    std::ofstream os(interfaceOut == "-" ? "/dev/stdout" : interfaceOut, std::ios::binary);
    if (!(os << prog.roots()[0]->interface << std::flush)) {
      fprintf(stderr, "error: cannot write '%s'\n", interfaceOut.c_str());
      return 1;
    }
    if (emit == "c30i")
      return 0;
  }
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
  std::string exe = !target.empty() ? target : mode == "compile" ? (out.empty() ? stem : out) : (dir / "prog").string();
  if (mode == "build" && !out.empty())
    exe = out;
  int rc = 0;
  if (!separate) {
    objects = {(dir / "out.o").string()};
    rc = !generate(prog, cg, objects[0]);
  }
  const char *env = getenv("CC");
  std::string cc = env && *env ? env : "cc";
  if (!rc && project.isLibrary && mode == "build") { // C sources become part of it
    for (size_t k = 0; !rc && k < cFiles.size(); k++) {
      std::vector<std::string> cmd = {cc, "-c", "-fPIC", std::string("-O") + cg.opt, "-o", (dir / (std::to_string(k) + ".o")).string(), cFiles[k]};
      for (auto &d : opt.includeDirs)
        cmd.push_back("-I" + d);
      if (cg.debug)
        cmd.push_back("-g");
      objects.push_back(cmd[6 - 1]);
      rc = spawn(cmd);
    }
    std::error_code ec;
    fs::remove(exe, ec); // 'ar' would keep what is no longer part of it
    std::vector<std::string> cmd = {"ar", "rcs", exe};
    cmd.insert(cmd.end(), objects.begin(), objects.end());
    if (!rc)
      rc = spawn(cmd);
  } else if (!rc) {
    std::vector<std::string> cmd = {cc, "-o", exe};
    cmd.insert(cmd.end(), objects.begin(), objects.end());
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
      rc = spawn({target.empty() ? exe : "./" + exe});
    else if (mode == "test")
      rc = runTests(prog, exe, filter, jobs, timeout, verbose, dir);
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
  return rc;
}
