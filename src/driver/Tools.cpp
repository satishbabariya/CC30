#include "driver/Tools.h"
#include "driver/Build.h"
#include "syntax/Format.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>

namespace fs = std::filesystem;

namespace c30 {

int formatCommand(const std::vector<std::string> &args) {
  bool check = false;
  std::vector<std::string> files;
  auto add = [&](const std::string &dir) {
    for (auto &f : sourcesIn(dir))
      files.push_back(f);
  };
  bool given = false;
  for (auto &a : args) {
    if (a == "--check") {
      check = true;
    } else if (a[0] == '-' && a != "-") {
      fprintf(stderr, "error: unknown option '%s'; 'c30c fmt' only has --check\n", a.c_str());
      return 2;
    } else {
      given = true;
      std::error_code ec;
      if (fs::is_directory(a, ec))
        add(a);
      else
        files.push_back(a);
    }
  }
  if (!given) {
    Project p;
    if (!openProject(p))
      return 1;
    add("src");
    add("tests");
  }

  Diag diag;
  bool failed = false, different = false;
  for (auto &f : files) {
    std::string text, out;
    if (f == "-") {
      text.assign(std::istreambuf_iterator<char>(std::cin), {});
    } else {
      std::ifstream in(f, std::ios::binary);
      if (!in || fs::is_directory(f)) {
        fprintf(stderr, "error: cannot read %s\n", f.c_str());
        failed = true;
        continue;
      }
      text.assign(std::istreambuf_iterator<char>(in), {});
    }
    if (!format(diag, diag.addFile(f == "-" ? "<stdin>" : f, text), out)) {
      diag.flush();
      failed = true;
    } else if (check) {
      if (out != text)
        puts(f.c_str()), different = true;
    } else if (f == "-") {
      fputs(out.c_str(), stdout);
    } else if (out != text) {
      std::ofstream to(f, std::ios::binary);
      to << out;
      if (!to.flush()) {
        fprintf(stderr, "error: cannot write %s\n", f.c_str());
        failed = true;
      }
    }
  }
  return failed || different;
}

} // namespace c30
