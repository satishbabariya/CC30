// c30c: command line driver (RFC-0021 §4).
#include "codegen/CodeGen.h"
#include "driver/Build.h"
#include "driver/Tools.h"
#include "legacy/Header.h"
#include "sema/Program.h"
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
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
       c30c update [<names>]          look for newer commits of dependencies from git
       c30c fmt [--check] [<files>]   put the files, or those of the project, in
                                      the standard layout; --check only lists those
                                      that are not. '-' formats standard input
       c30c doc [<files>]             write documentation from '///' comments to
                                      target/doc; --format=markdown, --open, -o <dir>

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
                            (default: directory of the first file); again for more
  -I <dir>                  where C headers are looked up
  --stdlib=<dir>            additional module directory
  --target=<arch>-<os>      compile for another machine: x86_64, aarch64, riscv64 or
                            arm, '-', and linux, freebsd or none. $CC or a cross compiler links it
  --sysroot=<dir>           where that machine's C headers and libraries are
  --runner=<command>        (run, test) start programs with it, such as qemu-aarch64
  --sanitize=address|thread check memory or threads in unsafe and C code
                            (undefined: in C code only)
  --locked                  (projects) fail if project.c30.lock has to change
  --shared                  (build) make a shared library
  --emit-makefile           (build) print a Makefile that builds the project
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
static int runTests(Program &p, const std::vector<std::string> &exe, const std::string &filter, unsigned jobs, unsigned timeout, bool verbose,
                    const fs::path &dir) {
  std::vector<FnInst *> sel;
  std::vector<Job> runs;
  for (size_t i = 0; i < p.tests().size(); i++) {
    FnInst *f = p.tests()[i];
    if (!filter.empty() && fnmatch(filter.c_str(), f->name.c_str(), 0) && fnmatch(filter.c_str(), f->decl->name.c_str(), 0))
      continue;
    sel.push_back(f);
    std::vector<std::string> command = exe;
    command.push_back(std::to_string(i));
    runs.push_back({command, (dir / (std::to_string(i) + ".log")).string()});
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

#if defined(__aarch64__)
static const char kHostArch[] = "aarch64";
#elif defined(__riscv) && __riscv_xlen == 64
static const char kHostArch[] = "riscv64";
#else
static const char kHostArch[] = "x86_64";
#endif
#if defined(__APPLE__)
static const char kHostOS[] = "macos", kShared[] = ".dylib";
#else
static const char kHostOS[] = "linux", kShared[] = ".so";
#endif

// What --target=<arch>-<os>[-<abi>] stands for.
struct Target {
  std::string arch = kHostArch, os = kHostOS, abi, triple; // triple: as LLVM and clang write it; empty for this machine
  // The name of a cross compiler, such as aarch64-linux-gnu-gcc.
  std::string gcc() const { return arch + "-linux-" + abi + (arch == "arm" ? "eabihf" : "") + "-gcc"; }
};

// macOS 11 is the first version for both processors. Linking may ask for a later one.
static std::string macTriple(const std::string &arch) { return (arch == "aarch64" ? "arm64" : arch) + "-apple-macosx11.0.0"; }

static bool parseTarget(const std::string &s, Target &t) {
  size_t a = s.find('-'), b = a == std::string::npos ? a : s.find('-', a + 1);
  if (a == std::string::npos)
    return false;
  t.arch = s.substr(0, a);
  t.os = s.substr(a + 1, b == std::string::npos ? b : b - a - 1);
  t.abi = b == std::string::npos ? "" : s.substr(b + 1);
  bool arm = t.arch == "arm"; // 32 bits, ARMv7
  // Only Macs have what programs for macOS are linked with.
  if (t.os == "macos" && t.os == kHostOS && t.abi.empty() && (t.arch == "x86_64" || t.arch == "aarch64"))
    return t.triple = macTriple(t.arch), true;
  if ((t.arch != "x86_64" && t.arch != "aarch64" && t.arch != "riscv64" && !arm) || (t.os != "linux" && t.os != "freebsd" && t.os != "none"))
    return false;
  if (t.os == "none")
    return t.triple = arm ? "armv7a-unknown-none-eabi" : t.arch + "-unknown-none-elf", t.abi.empty() || (arm && t.abi == "eabi");
  if (t.os == "freebsd")
    return t.triple = (arm ? "armv7" : t.arch) + "-unknown-freebsd14.0" + (arm ? "-gnueabihf" : ""), t.abi.empty();
  if (t.abi.empty() && t.arch == kHostArch && t.os == kHostOS)
    return true; // whatever the C library of this machine is
  if (t.abi.empty())
    t.abi = "gnu";
  t.triple = (arm ? "armv7" : t.arch) + "-unknown-linux-" + t.abi + (arm ? "eabihf" : "");
  return t.abi == "gnu" || t.abi == "musl";
}

static bool inPath(const std::string &program) {
  std::stringstream dirs(getenv("PATH") ? getenv("PATH") : "");
  for (std::string d; std::getline(dirs, d, ':');)
    if (!access((d + "/" + program).c_str(), X_OK))
      return true;
  return false;
}

int main(int argc, char **argv) {
  std::vector<std::string> files, cFiles, inputs, link;
  std::string interfaceOut, out, root, stdlib, filter, mode = "compile", emit = "obj";
  CodeGenOptions cg;
  Options opt;
  bool objOnly = false, werror = false, release = false;
  auto usage = [&](const std::string &m) {
    fprintf(stderr, "error: %s\n('c30c --help' lists the options)\n", m.c_str());
    return 2;
  };
  int i = 1;
  if (argc > 1) {
    std::string a = argv[1];
    if (a == "run" || a == "check" || a == "test" || a == "header" || a == "build" || a == "clean" || a == "update") {
      mode = a;
      i++;
    } else if (a == "fmt") {
      return formatCommand({argv + 2, argv + argc});
    } else if (a == "doc") {
      return docCommand({argv + 2, argv + argc});
    }
  }
  Resolve resolve;
  unsigned jobs = std::max(1u, std::thread::hardware_concurrency()), timeout = 60;
  bool verbose = false, optGiven = false, shared = false, makefile = false;
  std::vector<std::string> roots; // --root may be given again for more directories
  std::string targetName, sysroot, sanitize;
  std::vector<std::string> runner;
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
    else if (starts("--root=")) roots.push_back(val());
    else if (starts("--stdlib=")) stdlib = val();
    else if (starts("-I")) opt.includeDirs.push_back(a.size() > 2 ? a.substr(2) : next());
    else if (a == "--freestanding") opt.freestanding = true;
    else if (starts("--link-lib=")) link.push_back("-l" + val());
    else if (starts("--link-path=")) link.push_back("-L" + val());
    else if (a == "-Werror") werror = true;
    else if (a == "-Wall") {
    } else if (a == "--filter") filter = next();
    else if (starts("--filter=")) filter = val();
    else if (starts("--target=")) targetName = val();
    else if (starts("--sysroot=")) sysroot = val();
    else if (starts("--sanitize=")) sanitize = val();
    else if (a == "--shared") shared = true;
    else if (a == "--emit-makefile") makefile = true;
    else if (a == "--locked") resolve.locked = true;
    else if (starts("--runner=")) {
      std::stringstream words(val());
      for (std::string w; words >> w;)
        runner.push_back(w);
    }
    else if (starts("--jobs=")) jobs = std::max(1ul, strtoul(val().c_str(), nullptr, 10));
    else if (starts("--timeout=")) timeout = strtoul(val().c_str(), nullptr, 10);
    else if (a == "--verbose") verbose = true;
    else if (starts("--comptime-recursion-limit=")) opt.recursionLimit = strtoul(val().c_str(), nullptr, 10);
    else if (starts("--comptime-iteration-limit=")) opt.iterationLimit = strtoull(val().c_str(), nullptr, 10);
    else if (a[0] == '-') return usage("unknown option '" + a + "'");
    else if (fs::path(a).extension() == ".o" || fs::path(a).extension() == ".c30o" || fs::path(a).extension() == ".a" || fs::path(a).extension() == ".so" || fs::path(a).extension() == ".dylib")
      inputs.push_back(a); // archives resolve in the order given
    else if (fs::path(a).extension() == ".c") cFiles.push_back(a);
    else files.push_back(a);
  }
  if (makefile && mode != "build")
    return usage("--emit-makefile is for 'c30c build'");
  if (!roots.empty()) {
    root = roots[0];
    opt.sourceDirs = {roots.begin() + 1, roots.end()};
  }
  Project project;
  if (mode == "update") {
    resolve.mode = Resolve::Update;
    resolve.names = {files.begin(), files.end()};
    return openProject(project, resolve) ? 0 : 1;
  }
  std::string target;     // where the project's program or library goes
  bool separate = false;  // compile each module of the project on its own
  if (mode == "build" || mode == "clean" || (files.empty() && (mode == "run" || mode == "check" || mode == "test"))) {
    if (!files.empty() || !cFiles.empty())
      return usage("'c30c " + mode + "' takes no files; they belong to the project");
    if (objOnly || emit != "obj" || !root.empty() || !opt.interfaces.empty() || !interfaceOut.empty())
      return usage("-c, --emit, --root and --interfaces are only for single files");
    if (mode == "clean")
      resolve.mode = Resolve::Ignore;
    if (!openProject(project, resolve))
      return 1;
    const Manifest &m = project.manifest;
    if (mode == "clean") {
      std::error_code ec;
      for (fs::directory_iterator it(".c30cache", ec), end; !ec && it != end; it.increment(ec))
        if (it->path().filename() != "git") { // downloaded, not built
          std::error_code ignored;
          fs::remove_all(it->path(), ignored);
        }
      fs::remove(".c30cache", ec); // if it is empty
      fs::remove_all("target", ec);
      return 0;
    }
    if (targetName.empty())
      targetName = m.target;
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
      std::string dir = (targetName.empty() ? "target/" : "target/" + targetName + "/") + (release ? "release" : "debug");
      std::error_code ec;
      if (!makefile)
        fs::create_directories(dir, ec);
      target = dir + "/" + (project.isLibrary ? "lib" + m.name + (!shared ? ".a" : targetName.empty() ? kShared : targetName.find("-macos") != std::string::npos ? ".dylib" : ".so") : m.name);
      if (shared && !project.isLibrary)
        return usage("--shared is for libraries, and a project with src/main.c30 is a program");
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
  Target to;
  if (!targetName.empty() && !parseTarget(targetName, to))
    return usage("cannot compile for '" + targetName + "'; targets are x86_64, aarch64, riscv64 or arm, '-', linux, freebsd or none, and for linux maybe '-gnu' or '-musl'");
  bool foreign = to.arch != kHostArch || to.os != kHostOS; // cannot run here without help
  cg.triple = to.os == "macos" ? macTriple(to.arch) : to.triple;
  std::vector<std::string> ccFlags;
  if (!sysroot.empty())
    ccFlags.push_back("--sysroot=" + sysroot);
  opt.clangFlags = ccFlags;
  if (!to.triple.empty())
    opt.clangFlags.push_back("--target=" + to.triple);
  const char *env = getenv("CC");
  std::vector<std::string> cc = {env && *env ? env : "cc"};
  if (!to.triple.empty() && !(env && *env)) {
    if (to.os == "macos")
      cc = {"cc", "--target=" + to.triple};
    else if (to.os == "linux" && inPath(to.gcc()))
      cc = {to.gcc()};
    else
      cc = {inPath("clang-18") ? "clang-18" : "clang", "--target=" + to.triple, "-fuse-ld=lld"};
  }
  opt.pointerSize = to.arch == "arm" ? 4 : 8;
  if (to.arch == "arm" && to.os == "none")
    for (auto *v : {&ccFlags, &opt.clangFlags})
      v->insert(v->end(), {"-march=armv7-a", "-mfloat-abi=soft"});
  if (to.arch == "riscv64" && to.os == "none") // with floating-point registers, as on Linux
    for (auto *v : {&ccFlags, &opt.clangFlags})
      v->insert(v->end(), {"-march=rv64gc", "-mabi=lp64d"});
  const std::vector<std::string> ccOnly = cc;
  cc.insert(cc.end(), ccFlags.begin(), ccFlags.end());
  if (sanitize == "address" || sanitize == "thread") {
    cg.sanitize = sanitize == "address" ? CodeGenOptions::Address : CodeGenOptions::Thread;
  } else if (!sanitize.empty() && sanitize != "undefined") {
    return usage("--sanitize is address, thread or undefined");
  } else if (!sanitize.empty() && cFiles.empty()) {
    return usage("--sanitize=undefined is for C files; CC30 always checks what it would find");
  }
  if (!sanitize.empty())
    cc.push_back("-fsanitize=" + sanitize);
  if (foreign && (mode == "run" || mode == "test") && runner.empty())
    return usage("programs for '" + targetName + "' cannot run here; name a program that can with --runner=<command>");
  if (to.os == "none")
    opt.freestanding = true;
  if (mode == "header") {
    std::vector<std::string> dirs = {"."};
    dirs.insert(dirs.end(), opt.includeDirs.begin(), opt.includeDirs.end());
    for (auto &f : files) {
      Header h = readHeader(f, dirs, opt.clangFlags);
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
  opt.defines.insert({"ARCH", to.arch});
  opt.defines.insert({"TARGET_OS", to.os});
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
  std::vector<std::string> flags; // for compiling a module of the project in another process
  if (separate || makefile) {
    flags = {std::string("-O") + cg.opt};
    if (release)
      flags.push_back("--release");
    if (cg.debug)
      flags.push_back("-g");
    if (werror)
      flags.push_back("-Werror");
    if (opt.freestanding)
      flags.push_back("--freestanding");
    if (!targetName.empty())
      flags.push_back("--target=" + targetName);
    if (!sysroot.empty())
      flags.push_back("--sysroot=" + sysroot);
    if (cg.sanitize != CodeGenOptions::None)
      flags.push_back("--sanitize=" + sanitize);
    if (!stdlib.empty())
      flags.push_back("--stdlib=" + stdlib);
    if (opt.recursionLimit != Options().recursionLimit)
      flags.push_back("--comptime-recursion-limit=" + std::to_string(opt.recursionLimit));
    if (opt.iterationLimit != Options().iterationLimit)
      flags.push_back("--comptime-iteration-limit=" + std::to_string(opt.iterationLimit));
    for (auto &[k, v] : userDefines)
      flags.push_back("-D" + k + "=" + v);
    for (auto &f : opt.features)
      flags.push_back("--feature=" + f);
    for (auto &d : opt.includeDirs)
      flags.push_back("-I" + d);
  }
  std::string cache = targetName.empty() ? ".c30cache/" : ".c30cache/" + targetName + "/";
  // What follows the object files when linking.
  std::vector<std::string> linkEnd = inputs;
  linkEnd.insert(linkEnd.end(), link.begin(), link.end());
  if (opt.freestanding)
    linkEnd.insert(linkEnd.end(), {"-nostdlib", "-static"});
  else
    linkEnd.push_back("-pthread");
  auto noMain = [&] {
    if (project.isLibrary || opt.freestanding || prog.roots()[0]->symbols.count("main"))
      return false;
    fprintf(stderr, "error: no 'main' function in '%s'\n", files[0].c_str());
    return true;
  };
  if (ok && makefile) {
    diag.flush();
    if (noMain())
      return 1;
    MakeRules r;
    r.output = out.empty() ? target : out;
    r.cache = cache + "make/" + (release ? "release" : "debug") + (separate || release ? "" : std::string("-O") + cg.opt);
    r.cc = ccOnly;
    r.modules = flags;
    r.cFiles = cFiles;
    r.cFlags = {cc.begin() + ccOnly.size(), cc.end()};
    if (!project.isLibrary || shared) {
      r.linkBefore = r.cFlags;
      if (shared)
        r.linkBefore.push_back("-shared");
      r.linkAfter = linkEnd;
    }
    r.cFlags.push_back(std::string("-O") + cg.opt);
    if (project.isLibrary)
      r.cFlags.push_back("-fPIC");
    if (cg.debug)
      r.cFlags.push_back("-g");
    for (auto &d : opt.includeDirs)
      r.cFlags.push_back("-I" + d);
    if (!separate) {
      r.wholeFiles = files;
      r.modules.push_back("--root=" + root);
      for (auto &d : opt.sourceDirs)
        r.modules.push_back("--root=" + d);
    }
    return printMakefile(prog, r) ? 0 : 1;
  }
  std::vector<std::string> objects;
  if (ok && separate) {
    diag.flush();
    if (!buildModules(prog, cache + "debug", flags, jobs, objects))
      return 1;
    if (noMain())
      return 1;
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
  if (!rc && project.isLibrary && mode == "build" && !shared) { // C sources become part of it
    for (size_t k = 0; !rc && k < cFiles.size(); k++) {
      std::vector<std::string> cmd = cc;
      objects.push_back((dir / (std::to_string(k) + ".o")).string());
      cmd.insert(cmd.end(), {"-c", "-fPIC", std::string("-O") + cg.opt, "-o", objects.back(), cFiles[k]});
      for (auto &d : opt.includeDirs)
        cmd.push_back("-I" + d);
      if (cg.debug)
        cmd.push_back("-g");
      rc = spawn(cmd);
    }
    std::error_code ec;
    fs::remove(exe, ec); // 'ar' would keep what is no longer part of it
    std::vector<std::string> cmd = {"ar", "rcs", exe};
    cmd.insert(cmd.end(), objects.begin(), objects.end());
    if (!rc)
      rc = spawn(cmd);
  } else if (!rc) {
    std::vector<std::string> cmd = cc;
    cmd.insert(cmd.end(), {"-o", exe});
    if (shared)
      cmd.insert(cmd.end(), {"-shared", "-fPIC"});
    cmd.insert(cmd.end(), objects.begin(), objects.end());
    if (!cFiles.empty())
      cmd.push_back(std::string("-O") + cg.opt);
    if (cg.debug)
      cmd.push_back("-g");
    for (auto &d : opt.includeDirs)
      cmd.push_back("-I" + d);
    cmd.insert(cmd.end(), cFiles.begin(), cFiles.end());
    cmd.insert(cmd.end(), linkEnd.begin(), linkEnd.end());
    rc = spawn(cmd);
    if (rc == 127 && cc[0] == "cc" && !inPath("cc"))
      fprintf(stderr, "note: c30c links programs with a C compiler; %s\n",
              to.os == "macos" ? "'xcode-select --install' installs Apple's" : "install gcc or clang with your system's package manager, or name one in $CC");
    else if (rc)
      fprintf(stderr, "error: linking failed\n");
    if (!rc && cg.debug && to.os == "macos") // or it stays in the object files
      rc = spawn({"dsymutil", exe});
    runner.push_back(target.empty() ? exe : "./" + exe);
    if (!rc && mode == "run")
      rc = spawn(runner);
    else if (!rc && mode == "test")
      rc = runTests(prog, runner, filter, jobs, timeout, verbose, dir);
  }
  std::error_code ec;
  fs::remove_all(dir, ec);
  return rc;
}
