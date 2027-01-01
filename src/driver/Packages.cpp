// Dependencies from git repositories (RFC-0021 §5.2).
#include "driver/Build.h"
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unistd.h>

namespace fs = std::filesystem;

namespace c30 {

static const char kLock[] = "project.c30.lock", kStore[] = ".c30cache/git";

static bool fail(const std::string &m) {
  fprintf(stderr, "error: %s\n", m.c_str());
  return false;
}

static std::string slurp(const std::string &p) {
  std::ifstream in(p, std::ios::binary);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

static bool sameSource(const Locked &a, const Locked &b) { return a.git == b.git && a.refKind == b.refKind && a.ref == b.ref; }

bool Packages::open() {
  std::string err = readLock(kLock, old_);
  return err.empty() || fail(err);
}

bool Packages::get(const Manifest::Dependency &d, const std::string &where, std::string &directory) {
  Locked want{d.git, d.refKind, d.ref, ""};
  if (auto it = new_.find(d.name); it != new_.end() && sameSource(it->second, want)) {
    want.commit = it->second.commit; // needed twice
  } else if (auto l = old_.find(d.name); l != old_.end() && sameSource(l->second, want) &&
                                         (how_.mode != Resolve::Update || (!how_.names.empty() && !how_.names.count(d.name)))) {
    want.commit = l->second.commit;
  } else if (how_.locked) {
    return fail(where + "'" + d.name + "' is not in " + kLock + " as it is here, and --locked does not let it change");
  }
  if (d.refKind == "rev") {
    if (!want.commit.empty() && want.commit != d.ref)
      return fail(where + kLock + " has another commit for '" + d.name + "' than 'rev'");
    want.commit = d.ref;
  }
  directory = std::string(kStore) + "/" + d.name + "-" + want.commit;
  std::error_code ec;
  if ((want.commit.empty() || !fs::is_directory(directory, ec)) && !download(d, where, want.commit, directory))
    return false;
  new_.insert({d.name, want}); // if there is one already, two projects have this name, which is an error later
  return true;
}

bool Packages::download(const Manifest::Dependency &d, const std::string &where, std::string &commit, std::string &directory) {
  std::error_code ec;
  fs::create_directories(kStore, ec);
  std::string tmp = std::string(kStore) + "/.new-XXXXXX";
  if (!mkdtemp(tmp.data()))
    return fail(std::string("cannot write to '") + kStore + "'");
  struct Cleanup {
    std::string dir;
    ~Cleanup() {
      std::error_code ec;
      fs::remove_all(dir, ec);
    }
  } cleanup{tmp};
  // Set when git runs c30c, for example in a hook. They name another repository.
  for (auto *v : {"GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_OBJECT_DIRECTORY", "GIT_COMMON_DIR", "GIT_PREFIX"})
    unsetenv(v);
  std::string repo = tmp + "/repo", log = tmp + "/log";
  auto git = [&](std::vector<std::string> args) {
    std::vector<Job> job(1);
    job[0].command = {"git", "-C", repo, "-c", "core.autocrlf=false", "-c", "advice.detachedHead=false"};
    job[0].command.insert(job[0].command.end(), args.begin(), args.end());
    job[0].log = log;
    runJobs(job, 1, 0, [](size_t) {});
    return job[0].status == 0;
  };
  auto gitError = [&](const std::string &m) {
    fputs(slurp(log).c_str(), stderr);
    return fail(where + m);
  };
  fprintf(stderr, "fetching %s from %s\n", d.name.c_str(), d.git.c_str());
  fs::create_directory(repo, ec);
  if (!git({"init", "-q", "--template="}))
    return gitError("dependencies from repositories need git");
  // A local repository is relative to the project, not to the copy.
  std::string from = d.git.find(':') == std::string::npos ? fs::absolute(d.git, ec).string() : d.git;
  auto fetch = [&](std::vector<std::string> what) {
    what.insert(what.begin(), {"fetch", "-q", "--no-tags", "--no-recurse-submodules"});
    return git(what);
  };
  if (commit.empty()) {
    std::string ref = d.refKind == "tag" ? "refs/tags/" + d.ref : d.refKind == "branch" ? "refs/heads/" + d.ref : "HEAD";
    if (!fetch({"--depth=1", "--", from, ref}))
      return gitError("cannot get " + (d.ref.empty() ? "" : d.refKind + " '" + d.ref + "' of ") + "'" + d.name + "' from " + d.git);
  } else if (!fetch({"--depth=1", "--", from, commit})) {
    // Not every server gives out single commits.
    if (!fetch({"--", from, "+refs/heads/*:refs/remotes/from/*", "+refs/tags/*:refs/tags/*"}))
      return gitError("cannot get '" + d.name + "' from " + d.git);
    if (!git({"cat-file", "-e", commit + "^{commit}"}))
      return fail(where + d.git + " has no commit " + commit +
                  (d.refKind == "rev" ? "" : std::string("; 'c30c update ") + d.name + "' takes a newer one"));
  }
  if (!git({"checkout", "-q", "--detach", commit.empty() ? "FETCH_HEAD" : commit}) || !git({"rev-parse", "--verify", "HEAD^{commit}"}))
    return gitError("cannot check out '" + d.name + "'");
  std::string got = slurp(log);
  got = got.substr(0, got.find('\n'));
  if (!isCommit(got) || (!commit.empty() && got != commit))
    return fail(where + "git checked out '" + got + "' for '" + d.name + "'");
  commit = got;
  directory = std::string(kStore) + "/" + d.name + "-" + commit;
  fs::remove_all(repo + "/.git", ec);
  fs::rename(repo, directory, ec); // so that it is there completely or not at all
  std::error_code ignored;
  return !ec || fs::is_directory(directory, ignored) || fail("cannot write '" + directory + "': " + ec.message());
}

bool Packages::close() {
  for (auto &n : how_.names)
    if (!new_.count(n))
      return fail("there is no dependency '" + n + "' from a git repository");
  if (how_.mode == Resolve::Update)
    for (auto &[name, l] : new_) {
      auto it = old_.find(name);
      std::string before = it == old_.end() ? "" : it->second.commit;
      if (before != l.commit)
        printf("%s: %s%s\n", name.c_str(), before.empty() ? "" : (before.substr(0, 12) + " -> ").c_str(), l.commit.substr(0, 12).c_str());
    }
  if (how_.mode == Resolve::Update) { // copies that are no longer used
    std::set<std::string> used;
    for (auto &[name, l] : new_)
      used.insert(name + "-" + l.commit);
    std::error_code ec;
    for (fs::directory_iterator it(kStore, ec), end; !ec && it != end; it.increment(ec)) {
      std::error_code ignored;
      if (!used.count(it->path().filename().string()))
        fs::remove_all(it->path(), ignored);
    }
  }
  std::string text = new_.empty() ? "" : lockText(new_);
  bool same = old_.size() == new_.size();
  for (auto &[name, l] : new_) {
    auto it = old_.find(name);
    same &= it != old_.end() && sameSource(it->second, l) && it->second.commit == l.commit;
  }
  if (same)
    return true;
  if (how_.locked)
    return fail(std::string(kLock) + " has to change, and --locked does not allow it");
  std::error_code ec;
  if (text.empty())
    return fs::remove(kLock, ec) || fail(std::string("cannot remove '") + kLock + "'");
  std::string tmp = std::string(kStore) + "/.lock" + std::to_string(getpid());
  std::ofstream os(tmp, std::ios::binary);
  os << text;
  os.close();
  if (os)
    fs::rename(tmp, kLock, ec);
  return (os && !ec) || fail(std::string("cannot write '") + kLock + "'");
}

} // namespace c30
