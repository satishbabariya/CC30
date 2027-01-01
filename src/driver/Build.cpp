#include "driver/Build.h"
#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/SHA256.h>
#include <spawn.h>
#include <sstream>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

namespace fs = std::filesystem;
extern char **environ;

namespace c30 {

static const char kManifest[] = "project.c30.toml";

static bool fail(const std::string &m) {
  fprintf(stderr, "error: %s\n", m.c_str());
  return false;
}

// --- processes ---

static pid_t start(const std::vector<std::string> &args, int out) {
  std::vector<char *> argv;
  for (auto &a : args)
    argv.push_back(const_cast<char *>(a.c_str()));
  argv.push_back(nullptr);
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawnattr_t attr;
  posix_spawnattr_init(&attr);
  if (out >= 0) {
    posix_spawn_file_actions_adddup2(&fa, out, 1);
    posix_spawn_file_actions_adddup2(&fa, out, 2);
  }
  pid_t pid;
  int e = posix_spawnp(&pid, argv[0], &fa, &attr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&fa);
  posix_spawnattr_destroy(&attr);
  if (e) {
    fail("cannot run '" + args[0] + "': " + strerror(e));
    return -1;
  }
  return pid;
}

static int statusOf(int st) { return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st); }

int spawn(const std::vector<std::string> &args) {
  fflush(stdout);
  pid_t pid = start(args, -1);
  if (pid < 0)
    return 127;
  int st;
  while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
  }
  return statusOf(st);
}

void runJobs(std::vector<Job> &jobs, unsigned limit, unsigned timeoutSeconds, const std::function<void(size_t)> &done) {
  using Clock = std::chrono::steady_clock;
  struct Running {
    size_t job;
    pid_t pid;
    Clock::time_point since;
  };
  std::vector<Running> running;
  std::vector<bool> ended(jobs.size());
  size_t next = 0, reported = 0;
  while (reported < jobs.size()) {
    while (next < jobs.size() && running.size() < std::max(1u, limit)) {
      int fd = open(jobs[next].log.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
      pid_t pid = start(jobs[next].command, fd);
      if (fd >= 0)
        close(fd);
      if (pid < 0)
        jobs[next].status = 127, ended[next] = true;
      else
        running.push_back({next, pid, Clock::now()});
      next++;
    }
    bool idle = true;
    for (size_t i = 0; i < running.size();) {
      auto r = running[i];
      int st;
      auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - r.since).count();
      pid_t got = waitpid(r.pid, &st, WNOHANG);
      bool late = !got && timeoutSeconds && ms > timeoutSeconds * 1000ll;
      if (late) {
        kill(r.pid, SIGKILL);
        waitpid(r.pid, &st, 0);
      } else if (!got) {
        i++;
        continue;
      }
      jobs[r.job].status = late ? -1 : statusOf(st);
      jobs[r.job].milliseconds = ms;
      ended[r.job] = true;
      running.erase(running.begin() + i);
      idle = false;
    }
    for (; reported < jobs.size() && ended[reported]; reported++)
      done(reported);
    if (idle && !running.empty())
      usleep(1000);
  }
}

// --- projects ---

std::vector<std::string> sourcesIn(const std::string &dir) {
  std::vector<std::string> out;
  std::error_code ec;
  for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
    if (it->path().extension() == ".c30")
      out.push_back(it->path().string());
  std::sort(out.begin(), out.end());
  return out;
}

// Adds the dependencies of the project in `dir`, and theirs.
// `repository` is the copy of the repository that `dir` is in, if any.
static bool addDependencies(Project &p, const Manifest &m, const fs::path &dir, const std::string &repository, Packages &packages,
                            std::map<std::string, std::string> &known) {
  for (auto &d : m.dependencies) {
    std::string where = (dir / kManifest).lexically_normal().string() + ":" + std::to_string(d.line) + ": ";
    std::string inside = repository;
    std::error_code ec;
    if (!d.git.empty()) {
      bool remote = d.git.find(':') != std::string::npos || d.git[0] == '/';
      if (!remote && !repository.empty())
        return fail(where + "'" + d.git + "' is relative to a repository, and has to be a complete address");
      Manifest::Dependency from = d;
      if (!remote)
        from.git = (dir / d.git).lexically_normal().string();
      if (!packages.get(from, where, inside))
        return false;
    }
    fs::path at = ((d.git.empty() ? dir : fs::path(inside)) / d.path).lexically_normal();
    if (!inside.empty()) { // its paths mean nothing outside of the repository
      std::string top = fs::canonical(inside, ec).string() + "/", to = fs::weakly_canonical(at, ec).string() + "/";
      if (ec || to.compare(0, top.size(), top))
        return fail(where + "'" + d.path + "' is outside of the repository");
    }
    Manifest dep;
    std::string err = readManifest((at / kManifest).string(), dep);
    if (!err.empty())
      return fail(where + "cannot use '" + d.name + "': " + err);
    if (dep.name != d.name)
      return fail(where + "the project in '" + at.string() + "' is called '" + dep.name + "'");
    if (!d.version.empty() && !satisfies(dep.version, d.version))
      return fail(where + "'" + d.name + "' has version " + (dep.version.empty() ? "(none)" : dep.version) + ", but \"" + d.version + "\" is needed");
    std::string real = fs::canonical(at, ec).string();
    auto [it, fresh] = known.insert({d.name, real});
    if (!fresh && it->second != real)
      return fail(where + "there are two projects called '" + d.name + "': " + it->second + " and " + real);
    if (!fresh)
      continue;
    auto paths = [&](std::vector<std::string> &to, const std::vector<std::string> &from) {
      for (auto &f : from)
        to.push_back((at / f).lexically_normal().string());
    };
    p.sourceDirs.push_back((at / "src").string());
    paths(p.manifest.cSources, dep.cSources);
    paths(p.manifest.includeDirs, dep.includeDirs);
    paths(p.manifest.linkPaths, dep.linkPaths);
    p.manifest.linkLibs.insert(p.manifest.linkLibs.end(), dep.linkLibs.begin(), dep.linkLibs.end());
    p.manifest.features.insert(p.manifest.features.end(), dep.features.begin(), dep.features.end());
    p.manifest.defines.insert(dep.defines.begin(), dep.defines.end()); // the project itself comes first
    if (!addDependencies(p, dep, at, inside, packages, known))
      return false;
  }
  return true;
}

bool openProject(Project &p, const Resolve &how) {
  std::error_code ec;
  fs::path dir = fs::current_path(ec);
  while (!fs::exists(dir / kManifest, ec)) {
    if (dir == dir.parent_path())
      return fail(std::string("there is no ") + kManifest + " in this directory or those around it");
    dir = dir.parent_path();
  }
  if (chdir(dir.c_str()))
    return fail("cannot open '" + dir.string() + "'");
  std::string err = readManifest(kManifest, p.manifest);
  if (!err.empty())
    return fail(err);
  p.sourceDirs = {"src"};
  std::map<std::string, std::string> known = {{p.manifest.name, dir.string()}};
  if (how.mode != Resolve::Ignore) {
    Packages packages(how);
    if (!packages.open() || !addDependencies(p, Manifest(p.manifest), "", "", packages, known) || !packages.close())
      return false;
  }
  p.isLibrary = !fs::exists("src/main.c30", ec);
  p.main = p.isLibrary ? sourcesIn("src") : std::vector<std::string>{"src/main.c30"};
  return !p.main.empty() || fail("there are no .c30 files in 'src'");
}

// --- incremental builds ---

static std::string hashOf(const std::vector<std::string> &parts) {
  llvm::SHA256 h;
  for (auto &s : parts) {
    h.update(std::to_string(s.size()) + ":");
    h.update(s);
  }
  return llvm::toHex(h.final(), true);
}

static std::string slurp(const fs::path &p) {
  std::ifstream in(p, std::ios::binary);
  std::stringstream ss;
  ss << in.rdbuf();
  return in ? ss.str() : "";
}

static bool write(const fs::path &p, const std::string &text) {
  std::error_code ec;
  fs::create_directories(p.parent_path(), ec);
  std::ofstream os(p, std::ios::binary);
  return (os << text << std::flush) ? true : fail("cannot write '" + p.string() + "'");
}

// The file that this process runs.
static std::string ownPath() {
  std::error_code ec;
#ifdef __APPLE__
  char path[4096];
  uint32_t size = sizeof path;
  fs::path self = _NSGetExecutablePath(path, &size) ? fs::path() : fs::canonical(path, ec);
#else
  fs::path self = fs::read_symlink("/proc/self/exe", ec);
#endif
  return ec || self.empty() ? "c30c" : self.string();
}

bool buildModules(Program &p, const std::string &cache, const std::vector<std::string> &flags, unsigned limit,
                  std::vector<std::string> &objects) {
  std::error_code ec;
  fs::create_directories(cache, ec);
  // Two builds at the same time would overwrite each other's files. The lock
  // ends with the process.
  int lock = open((cache + "/build.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (lock < 0)
    return fail("cannot write to '" + cache + "'");
  if (flock(lock, LOCK_EX | LOCK_NB)) {
    fprintf(stderr, "waiting for another build\n");
    flock(lock, LOCK_EX);
  }
  std::string self = ownPath();
  std::vector<std::string> common = {C30_VERSION, std::to_string(fs::file_size(self, ec)),
                                     std::to_string((long long)fs::last_write_time(self, ec).time_since_epoch().count())};
  common.insert(common.end(), flags.begin(), flags.end());
  std::string base = hashOf(common);

  std::map<Module *, std::string> seen; // what depends on a module depends on this
  std::vector<Job> jobs;
  std::vector<std::pair<std::string, std::string>> made; // file without extension, hash
  std::set<std::string> files;
  for (auto *m : p.order()) {
    if (m->isPrelude)
      continue;
    const std::string &text = p.diag.file(m->ast.file).text;
    std::vector<std::string> parts = {base, m->name, m->path, m->isLegacy ? text : m->interface};
    for (auto *i : m->imports)
      parts.push_back(seen[i]);
    seen[m] = hashOf(parts);
    if (m->isLegacy)
      continue;
    std::string rel = m->name.empty() ? "main" : m->name;
    std::replace(rel.begin(), rel.end(), '.', '/');
    std::string stem = cache + "/" + rel;
    files.insert(stem);
    if (slurp(stem + ".c30i") != m->interface && !write(stem + ".c30i", m->interface))
      return false;
    parts.push_back(text);
    std::string hash = hashOf(parts);
    objects.push_back(stem + ".c30o");
    if (slurp(stem + ".hash") == hash && fs::exists(stem + ".c30o", ec)) {
      fputs(slurp(stem + ".log").c_str(), stderr); // its warnings
      continue;
    }
    fs::remove(stem + ".hash", ec);
    Job j;
    j.command = {self, "-c", m->path, "--interfaces=" + cache, "-o", stem + ".c30o"};
    j.command.insert(j.command.end(), flags.begin(), flags.end());
    j.log = stem + ".log";
    jobs.push_back(j);
    made.push_back({stem, hash});
  }
  bool ok = true;
  runJobs(jobs, limit, 0, [&](size_t i) {
    fputs(slurp(jobs[i].log).c_str(), stderr);
    if (jobs[i].status)
      ok = false;
    else
      ok &= write(made[i].first + ".hash", made[i].second);
  });
  return ok;
}

} // namespace c30
