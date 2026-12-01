#!/usr/bin/env python3
"""run_tests.py: the unit tests, one process per test module, several at a time (standard
library only). `make test-parallel` runs it; `make test` stays the one-process run.

    python3 tools/run_tests.py [-j N] [MODULE ...]

Each tests/test*.py module (or each MODULE named, as `test_gpu` or `tests.test_gpu`) runs as
`python3 -W error -m unittest tests.<module>` in a process of its own, from the top of the
repository, with this process's environment; N of them at once (default: os.cpu_count()).
The longest modules start first (the durations of the last run, kept in
$TMPDIR/carnevil-test-durations.json; the file's size before there is one), so the slowest
module does not start last.

Output: each module's full output (stdout and stderr together, as the module wrote them) under a
header line, in module-name order whatever order they finish in (a module is printed once it
and every module before it have finished); one line per finished module on stderr as it
finishes; then a summary, per module and in total, of the tests run, the failures, the errors
and the skips. Exit status 0 when every module passed; 1 when any module failed, had errors,
ran no test or did not end with unittest's summary, or when the SDL2 step crashed.

Shared build caches. The modules' C drivers each build into a content-keyed cache dir under the
temp dir (a build in a dir of its own, renamed into place: concurrent first builds cannot mix).
SDL2 (tests/test_window.py's ensure_sdl, `make sdl`) builds into one fixed dir, so it is built
here once, at the start, while the modules that do not use it (directly or through the test
modules they import) already run; the modules that use it start once it is built (or has
failed to build, when they skip as they would alone). ensure_sdl also holds a lock while it
builds, so a module run on its own, or one this misjudges, is just as safe.

Modules that measure this host's speed (a top-level `RUN_ALONE = True`, as tests/test_adsp_budget.py
has) run first, one at a time, before the SDL2 step and the other modules start: a throughput
measured while other modules compile and run measures the contention, not the host (on a 3-CPU CI
runner the ADSP bench read 33.8 M instr/s beside two cold C builds, against 64-146 alone).
"""
import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TESTS = os.path.join(ROOT, "tests")
DURATIONS = os.path.join(tempfile.gettempdir(), "carnevil-test-durations.json")

SDL_STEP = """\
import unittest
from tests.test_window import ensure_sdl
try:
    print("run_tests: SDL2 ready:", ensure_sdl())
except unittest.SkipTest as e:
    print("run_tests: no SDL2, the tests that need it skip:", str(e).splitlines()[0])
"""

RAN = re.compile(r"^Ran (\d+) tests? in [0-9.]+s$", re.M)
RESULT = re.compile(r"^(OK|FAILED)(?: \((.*)\))?$", re.M)
TESTS_IMPORT = re.compile(r"\btests(?:\.(\w+)|\s+import\s+([\w, ]+))")
RUN_ALONE = re.compile(r"^RUN_ALONE\s*=\s*True\b", re.M)


def all_modules():
    return sorted(f[:-3] for f in os.listdir(TESTS)
                  if f.startswith("test") and f.endswith(".py"))


def module_name(arg):
    name = arg[len("tests."):] if arg.startswith("tests.") else arg
    name = name[:-3] if name.endswith(".py") else name
    name = os.path.basename(name)
    if not os.path.isfile(os.path.join(TESTS, name + ".py")):
        raise SystemExit(f"run_tests: no test module tests/{name}.py")
    return name


def _imports(module):
    """The tests/ modules `module` names in a `tests.X` or `from tests import X`."""
    with open(os.path.join(TESTS, module + ".py"), encoding="utf-8") as f:
        text = f.read()
    names = set()
    for dotted, listed in TESTS_IMPORT.findall(text):
        names.update([dotted] if dotted else (n.strip() for n in listed.split(",")))
    return {n for n in names if n and os.path.isfile(os.path.join(TESTS, n + ".py"))}


def uses_sdl(module):
    """True when the module is tests.test_window or imports it, directly or not (ensure_sdl
    lives there)."""
    seen, todo = set(), [module]
    while todo:
        m = todo.pop()
        if m == "test_window":
            return True
        if m not in seen:
            seen.add(m)
            todo.extend(_imports(m) - seen)
    return False


def runs_alone(module):
    """True when the module declares a top-level RUN_ALONE = True (it measures the host's speed)."""
    with open(os.path.join(TESTS, module + ".py"), encoding="utf-8") as f:
        return bool(RUN_ALONE.search(f.read()))


def load_durations():
    try:
        with open(DURATIONS, encoding="utf-8") as f:
            data = json.load(f)
        return {k: float(v) for k, v in data.items()}
    except (OSError, ValueError, TypeError, AttributeError):
        return {}


def save_durations(times):
    data = load_durations()
    data.update(times)
    tmp = f"{DURATIONS}.{os.getpid()}"
    try:
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(data, f, indent=0, sort_keys=True)
        os.replace(tmp, DURATIONS)
    except OSError:
        pass


def parse(output):
    """(ran, failures, errors, skipped, expected_failures, unexpected_successes) from unittest's
    closing lines, or None when they are missing."""
    ran = RAN.findall(output)
    result = RESULT.findall(output)
    if not ran or not result:
        return None
    counts = {"failures": 0, "errors": 0, "skipped": 0, "expected failures": 0,
              "unexpected successes": 0}
    for part in filter(None, (p.strip() for p in result[-1][1].split(","))):
        key, _, value = part.partition("=")
        counts[key.strip()] = int(value)
    return (int(ran[-1]), counts["failures"], counts["errors"], counts["skipped"],
            counts["expected failures"], counts["unexpected successes"])


def run(argv):
    """(exit status, stdout and stderr together) of a python3 subprocess at the top."""
    res = subprocess.run([sys.executable, *argv], cwd=ROOT, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
    return res.returncode, res.stdout.decode("utf-8", errors="replace")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 1,
                    help="modules run at once (default: os.cpu_count(), here %(default)s)")
    ap.add_argument("modules", nargs="*", help="test modules (default: every tests/test*.py)")
    args = ap.parse_args(argv)
    if args.jobs < 1:
        ap.error("-j must be at least 1")
    modules = sorted({module_name(m) for m in args.modules}) if args.modules else all_modules()
    t0 = time.monotonic()

    known = load_durations()
    alone = [m for m in modules if runs_alone(m)]
    pending = sorted((m for m in modules if m not in alone),
                     key=lambda m: (-known.get(m, -1.0),
                                    -os.path.getsize(os.path.join(TESTS, m + ".py"))))
    needs_sdl = {m for m in modules if uses_sdl(m)}
    cond = threading.Condition()
    state = {"sdl": not needs_sdl, "sdl_failed": False, "printed": 0}
    results = {}

    def sdl_step():
        code, output = run(["-W", "error", "-c", SDL_STEP])
        with cond:
            sys.stdout.write(output if output.endswith("\n") else output + "\n")
            if code != 0:
                print(f"run_tests: the SDL2 step failed (exit {code})")
                state["sdl_failed"] = True
            print(f"run_tests: SDL2 step took {time.monotonic() - t0:.1f}s", flush=True)
            state["sdl"] = True
            cond.notify_all()

    def flush_in_order():
        while state["printed"] < len(modules) and modules[state["printed"]] in results:
            m = modules[state["printed"]]
            code, output, secs = results[m]
            sys.stdout.write(f"\n===== tests.{m} (exit {code}, {secs:.1f}s) =====\n")
            sys.stdout.write(output if output.endswith("\n") else output + "\n")
            sys.stdout.flush()
            state["printed"] += 1

    def run_module(m):
        start = time.monotonic()
        code, output = run(["-W", "error", "-m", "unittest", "tests." + m])
        secs = time.monotonic() - start
        with cond:
            results[m] = (code, output, secs)
            sys.stderr.write(f"run_tests: [{len(results)}/{len(modules)}] tests.{m} "
                             f"{'ok' if code == 0 else 'FAILED'} in {secs:.1f}s"
                             f"{' (alone)' if m in alone else ''}\n")
            sys.stderr.flush()
            flush_in_order()

    def worker():
        while True:
            with cond:
                while True:
                    if not pending:
                        return
                    ready = [m for m in pending if state["sdl"] or m not in needs_sdl]
                    if ready:
                        m = ready[0]
                        pending.remove(m)
                        break
                    cond.wait()
            run_module(m)

    # the speed measurements first, each with the machine to itself (an alone module that uses
    # SDL2 would build it itself, under ensure_sdl's lock, as it does when run on its own)
    for m in alone:
        run_module(m)

    threads = [threading.Thread(target=worker) for _ in range(min(args.jobs, len(modules)))]
    if needs_sdl:
        threads.insert(0, threading.Thread(target=sdl_step))
    for t in threads:
        t.start()
    for t in threads:
        t.join()

    save_durations({m: r[2] for m, r in results.items()})

    total = [0] * 6
    bad = []
    rows = []
    for m in modules:
        code, output, secs = results[m]
        counts = parse(output)
        ok = code == 0 and counts is not None and counts[0] > 0
        if counts is None:
            counts = (0,) * 6
        if not ok:
            bad.append("tests." + m)
        total = [a + b for a, b in zip(total, counts)]
        rows.append((m, counts, secs, ok, code))
    width = max(len(m) for m in modules)
    print("\n===== summary =====")
    print(f"{'module':<{width}}  {'run':>5} {'fail':>5} {'error':>5} {'skip':>5}  {'time':>7}")
    for m, c, secs, ok, code in rows:
        extra = "" if ok else f"  FAILED (exit {code})"
        if c[4] or c[5]:
            extra += f"  expected failures={c[4]} unexpected successes={c[5]}"
        print(f"{m:<{width}}  {c[0]:>5} {c[1]:>5} {c[2]:>5} {c[3]:>5}  {secs:>6.1f}s{extra}")
    print(f"{'total':<{width}}  {total[0]:>5} {total[1]:>5} {total[2]:>5} {total[3]:>5}  "
          f"{time.monotonic() - t0:>6.1f}s wall, -j {args.jobs}")
    if total[4] or total[5]:
        print(f"expected failures={total[4]} unexpected successes={total[5]}")
    if state["sdl_failed"]:
        bad.append("the SDL2 step")
    if bad:
        print("FAILED: " + " ".join(bad))
        return 1
    print("OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
