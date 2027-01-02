#!/usr/bin/env python3
"""Language tests: run_tests.py <path to c30c> [name filter...]

tests/run   programs that must compile and behave as described. A directory is
            a multi-module program whose entry is main.c30. Directives:
              //! out: <line>     expected stdout, one directive per line; $TEST is
                                  the path of the program
              //! arm: <line>     what comes instead of the line before on 32-bit ARM
              //! mac: <line>     the same on macOS
              //! exit: <code>    expected exit status (default 0; `trap` = abort)
              //! err: <text>     must appear on stderr
              //! flags: <args>   extra compiler arguments; $DIR is the directory of
                                  the program
              //! mode: test      use `c30c test` instead of `c30c run`
            Every program runs at -O0 and at -O2, and once more on emulated ARM
            and RISC-V processors (aarch64/..., riscv64/..., arm/...). That is
            skipped if qemu-<arch> or the C compiler for it is missing, except
            under CI.
tests/calls.py makes random programs of CC30 and C functions that call each other
            (calls/...), for each of these processors. tests/callbacks.py adds
            unions, enums, pointers and calls through pointers (callbacks/...).
tests/debug programs for a debugger. gdb stops at each call of `stop` and runs:
              //! gdb: <command>  the next command
              //! out: <text>     must appear in the output of the last command
            Skipped if there is no gdb, except under CI.
tests/fail  programs that must be rejected. `//~ E0401` on a line expects that
            error there, `//~^ E0401` on the line above. Several may share a
            line. Anything reported but not expected fails the test.
tests/project projects. `steps` is what a terminal shows: each line `$ command`
            is run by sh in a copy of the directory, and what follows is its
            output. Times are written as (time). Skipped like the tests above if
            it mentions another processor.
tests/fmt   `name.c30` is a program as somebody typed it, `name.out` what
            `c30c fmt` makes of it. fmt/other formats all other programs, also
            with their spaces changed at random: nothing may be left to do when
            the result is formatted again.
"""
import difflib, glob, os, random, re, shutil, signal, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

import callbacks, calls

# What may not be missing when GitHub runs the tests.
ALL = os.environ.get("CI") and sys.platform == "linux"
os.environ["ASAN_OPTIONS"] = os.environ.get("ASAN_OPTIONS", "") + ":abort_on_error=0"  # the default on macOS is 1
HERE = os.path.dirname(os.path.abspath(__file__))


def directives(path, arch=""):
    d = {"out": [], "err": [], "exit": "0", "flags": [], "mode": "run"}
    for m in re.finditer(r"^//! ?(\w+): ?(.*)$", open(path).read(), re.M):
        k, v = m.groups()
        if k in ("out", "err"):
            d[k].append(v)
        elif k == "arm":
            if arch == "arm":
                d["out"][-1] = v
        elif k == "mac":
            if sys.platform == "darwin":
                d["out"][-1] = v
        elif k == "flags":
            d[k] += v.replace("$DIR", os.path.dirname(path)).split()
        elif k in d:
            d[k] = v
        else:
            raise SystemExit(f"{path}: unknown directive '{k}'")
    return d


def run(cmd, timeout=60):
    """subprocess.run, except that a timeout also kills the compiled program."""
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, start_new_session=True)
    try:
        out, err = p.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        os.killpg(p.pid, signal.SIGKILL)
        p.communicate()
        raise
    return subprocess.CompletedProcess(cmd, p.returncode, out, err)


def run_test(c30c, path, levels=("-O0", "-O2"), options=(), arch=""):
    main = os.path.join(path, "main.c30") if os.path.isdir(path) else path
    d = directives(main, arch)
    for opt in levels:
        p = run([c30c, d["mode"], main, opt, *options, *d["flags"]])
        want = "".join(l + "\n" for l in d["out"]).replace("$TEST", main)
        code = 134 if d["exit"] == "trap" else int(d["exit"])
        got = re.sub(r"\(\d+(\.\d+)?m?s\)", "(time)", p.stdout) if d["mode"] == "test" else p.stdout
        if p.returncode != code:
            return f"{opt}: exit status {p.returncode}, expected {code}\n{p.stdout}{p.stderr}"
        if got != want:
            return f"{opt}: wrong output\n--- expected\n{want}--- got\n{got}{p.stderr}"
        for e in d["err"]:
            if e not in p.stderr:
                return f"{opt}: '{e}' missing from stderr:\n{p.stderr}"
    return None


OTHER = ("aarch64", "riscv64", "arm")


def tools(arch):
    return f"{arch}-linux-gnu" + ("eabihf" if arch == "arm" else "")


def can_run(arch):
    return ALL or (shutil.which(f"qemu-{arch}") and shutil.which(f"{tools(arch)}-gcc"))


def target(arch):
    return [f"--target={arch}-linux", f"--runner=qemu-{arch} -L /usr/{tools(arch)}"] if arch else []


def other_test(c30c, path, arch):
    # Tests that fail on purpose also show what qemu says about them.
    if not can_run(arch) or path.endswith("test_mode.c30") or "sanitize" in path:
        return None
    return run_test(c30c, path, ("-O2",), target(arch), arch)


def calls_test(c30c, seed, arch, programs=calls):
    if arch and not can_run(arch):
        return None
    with tempfile.TemporaryDirectory() as tmp:
        want = programs.generate(seed, tmp)
        for opt in ("-O0", "-O2"):
            p = run([c30c, "run", f"{tmp}/main.c30", f"{tmp}/calls.c", opt, *target(arch)])
            diff = list(difflib.unified_diff(want, p.stdout.replace("-0.0", "0.0").splitlines(), "expected", "got", lineterm="", n=0))
            if diff or p.returncode:
                return f"{opt}: exit {p.returncode}\n{p.stderr}" + "\n".join(diff[:20])
    return None


def debug_test(c30c, path):
    if not shutil.which("gdb") and not ALL:
        return None
    steps = []
    for k, v in re.findall(r"^//! (gdb|out): (.*)$", open(path).read(), re.M):
        if k == "gdb":
            steps.append((v, []))
        else:
            steps[-1][1].append(v)
    with tempfile.TemporaryDirectory() as tmp:
        exe = os.path.join(tmp, "prog")
        for opt in ("-O2", "-O0"): # gdb looks at the last one
            p = run([c30c, "-g", opt, path, "-o", exe])
            if p.returncode:
                return f"{opt}: exit status {p.returncode}\n{p.stderr}"
        cmd = ["gdb", "-nx", "-q", "-batch", "-ex", "set pagination off", "-ex", "set width 0", "-ex", "break stop", "-ex", "run"]
        for n, (c, _) in enumerate(steps):
            cmd += ["-ex", f"echo @{n}\\n", "-ex", c]
        p = run(cmd + [exe])
    parts = re.split(r"^@\d+\n", p.stdout, flags=re.M)[1:]
    for (c, want), got in zip(steps, parts):
        for w in want:
            if w not in got:
                return f"gdb: '{c}' does not print '{w}' but\n{got}"
    return None if len(parts) == len(steps) else f"gdb stopped early\n{p.stdout}{p.stderr}"


def fail_test(c30c, path):
    main = os.path.join(path, "main.c30") if os.path.isdir(path) else path
    want = []
    for n, line in enumerate(open(main), 1):
        for up, codes in re.findall(r"//~(\^*) ([^/]*)", line):
            want += [(n - len(up), c) for c in codes.split()]
    d = directives(main)
    p = run([c30c, "check", main, *d["flags"]])
    got = []
    for severity, c, file, l in re.findall(r"^(error|warning)\[([\w-]+)\]: .*\n +--> ([^\n]*?):(\d+):\d+$", p.stderr, re.M):
        # Codes starting with W or DEPR are warnings; anything out of place cannot match.
        ok = file == main and (severity == "warning") == c.startswith(("W", "DEPR"))
        got.append((int(l), c if ok else f"{severity} {c} in {file}"))
    failing = any(not c.startswith(("W", "DEPR")) for _, c in want)
    if p.returncode != int(failing):
        return f"exit status {p.returncode}, expected {int(failing)}\n{p.stderr}"
    if sorted(want) != sorted(got) or not want:
        missing = sorted(set(want) - set(got))
        extra = sorted(set(got) - set(want))
        return f"missing: {missing}  unexpected: {extra}\n{p.stderr}"
    for e in d["err"]:
        if e not in p.stderr:
            return f"'{e}' missing from stderr:\n{p.stderr}"
    return None


def project_test(c30c, path):
    text = open(os.path.join(path, "steps")).read()
    if any(f"{arch}-linux" in text and not can_run(arch) for arch in OTHER):
        return None
    with tempfile.TemporaryDirectory() as tmp:
        here = os.path.join(tmp, "p")
        shutil.copytree(path, here)
        steps = open(os.path.join(path, "steps")).read()
        got = ""
        os.symlink(c30c, os.path.join(tmp, "c30c"))
        for cmd in re.findall(r"^\$ (.*)$", steps, re.M):
            p = run(["sh", "-c", f"cd {here}; PATH={tmp}:$PATH; export PATH; ({cmd}) 2>&1"])
            got += f"$ {cmd}\n" + re.sub(r"\(\d+(\.\d+)?m?s\)", "(time)", p.stdout)
            # Some shells report how a program ended, such as the one of macOS.
            got = re.sub(r"^sh: line \d+: +\d+ Abort trap.*\n", "", got, flags=re.M)
            if got and not got.endswith("\n"):
                got += "\n"
    if got != steps:
        diff = difflib.unified_diff(steps.splitlines(), got.splitlines(), "expected", "got", lineterm="")
        return "\n".join(diff)
    return None


def fmt_test(c30c, path):
    want = open(path[:-4] + ".out").read()
    for src in (path, path[:-4] + ".out"):
        with open(src) as f:
            p = subprocess.run([c30c, "fmt", "-"], stdin=f, capture_output=True, text=True, timeout=60)
        if p.stdout != want or p.returncode:
            diff = difflib.unified_diff(want.splitlines(), p.stdout.splitlines(), "expected", "got", lineterm="")
            return f"{os.path.basename(src)}: exit {p.returncode}\n{p.stderr}" + "\n".join(diff)
    return None


def fmt_other_test(c30c, _):
    piece = re.compile(r"""//[^\n]*|/\*.*?\*/|r"[^"]*"|"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'|\s+|\w+|.""", re.S)
    choose = random.Random(30)
    lib = os.path.join(HERE, "..", "lib")
    with tempfile.TemporaryDirectory() as tmp:
        for n, f in enumerate(sorted(glob.glob(f"{HERE}/run/**/*.c30", recursive=True)) + glob.glob(f"{lib}/*.c30")):
            text, comment = "", False
            for t in piece.findall(open(f).read()):
                if t.isspace() and choose.random() < 0.2:
                    t = "\n" if comment else choose.choice([" ", "\n", "\n\n", "\t", " /* c */ ", " // c\n"])
                comment = t.startswith("//")
                text += t
            open(f"{tmp}/{n}.c30", "w").write(text)
            shutil.copy(f, f"{tmp}/{n}_.c30")
        p = run([c30c, "fmt", tmp])
        if p.returncode:
            return f"exit {p.returncode}\n{p.stderr}"
        p = run([c30c, "fmt", "--check", tmp, lib])
        if p.returncode:
            return "not finished after formatting once:\n" + p.stdout
    return None


def main():
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    c30c, filters = os.path.abspath(sys.argv[1]), sys.argv[2:]
    jobs = []
    for kind, fn in (("run", run_test), ("debug", debug_test), ("fail", fail_test), ("project", project_test), ("fmt", fmt_test)):
        for name in sorted(os.listdir(os.path.join(HERE, kind))):
            if name.endswith(".out"):
                continue
            label = f"{kind}/{name}"
            if not filters or any(f in label for f in filters):
                jobs.append((label, fn, os.path.join(HERE, kind, name)))
    for arch in OTHER:
        for name in sorted(os.listdir(os.path.join(HERE, "run"))):
            if not filters or any(f in f"{arch}/{name}" for f in filters):
                jobs.append((f"{arch}/{name}", lambda c, p, a=arch: other_test(c, p, a), os.path.join(HERE, "run", name)))
    for arch in ("", *OTHER):
        for seed in range(1, 5):
            label = f"calls/{arch or 'host'}-{seed}"
            if not filters or any(f in label for f in filters):
                jobs.append((label, lambda c, s, a=arch: calls_test(c, s, a), seed))
        for seed in range(1, 4):
            label = f"callbacks/{arch or 'host'}-{seed}"
            if not filters or any(f in label for f in filters):
                jobs.append((label, lambda c, s, a=arch: calls_test(c, s, a, callbacks), seed))

    if not filters or any(f in "fmt/other" for f in filters):
        jobs.append(("fmt/other", fmt_other_test, None))

    def go(job):
        try:
            return job[0], job[1](c30c, job[2])
        except subprocess.TimeoutExpired:
            return job[0], "timed out"

    failed = 0
    with ThreadPoolExecutor(os.cpu_count()) as pool:
        for label, problem in pool.map(go, jobs):
            if problem:
                failed += 1
                print(f"FAIL {label}\n  " + problem.rstrip().replace("\n", "\n  "))
    print(f"{len(jobs) - failed} passed, {failed} failed")
    sys.exit(1 if failed or not jobs else 0)


if __name__ == "__main__":
    main()
