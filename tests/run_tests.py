#!/usr/bin/env python3
"""Language tests: run_tests.py <path to c30c> [name filter...]

tests/run   programs that must compile and behave as described. A directory is
            a multi-module program whose entry is main.c30. Directives:
              //! out: <line>     expected stdout, one directive per line; $TEST is
                                  the path of the program
              //! exit: <code>    expected exit status (default 0; `trap` = abort)
              //! err: <text>     must appear on stderr
              //! flags: <args>   extra compiler arguments; $DIR is the directory of
                                  the program
              //! mode: test      use `c30c test` instead of `c30c run`
            Every program runs at -O0 and at -O2.
tests/fail  programs that must be rejected. `//~ E0401` on a line expects that
            error there, `//~^ E0401` on the line above. Several may share a
            line. Anything reported but not expected fails the test.
"""
import os, re, signal, subprocess, sys
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))


def directives(path):
    d = {"out": [], "err": [], "exit": "0", "flags": [], "mode": "run"}
    for m in re.finditer(r"^//! ?(\w+): ?(.*)$", open(path).read(), re.M):
        k, v = m.groups()
        if k in ("out", "err"):
            d[k].append(v)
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


def run_test(c30c, path):
    main = os.path.join(path, "main.c30") if os.path.isdir(path) else path
    d = directives(main)
    for opt in ("-O0", "-O2"):
        p = run([c30c, d["mode"], main, opt, *d["flags"]])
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


def main():
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    c30c, filters = os.path.abspath(sys.argv[1]), sys.argv[2:]
    jobs = []
    for kind, fn in (("run", run_test), ("fail", fail_test)):
        for name in sorted(os.listdir(os.path.join(HERE, kind))):
            label = f"{kind}/{name}"
            if not filters or any(f in label for f in filters):
                jobs.append((label, fn, os.path.join(HERE, kind, name)))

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
