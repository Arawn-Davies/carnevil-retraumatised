"""The boot's pace against MAME (Task 4): with virtual time counting the work the CPU does,
the virtual times of the boot's milestones and the scheduler's VBLANK-wait spin count track
MAME's own (`-nodrc` accounting), where under M2's flat 100 ns per check they were 1.5 to 5
times off (M2-report.md, "The clock").

Game data: the share's `mame/m3-facts/pace.txt` (docs/analysis/frame-capture.md, "Pace") and
the 150 s trace `tests/test_boot.py` produces (reused through `long_run`). MAME's pace.txt
times are picoseconds floored to nanoseconds since power-on; the runtime's trace times are
nanoseconds since GAME.EXE's entry, so MAME's are shifted back by the entry time (ENTRY_NS).

MapsTimeTest needs no game data: it drives runtime/main/pace.c (the window's real-time pacing,
Task 9) with a clock it controls (tests/harness/pace_driver.c), checking the virtual-to-host
map and the resync after a stall.
"""
import hashlib
import os
import shutil
import statistics
import subprocess
import tempfile
import unittest

from tests import charness
from tests import test_boot
from tests import voodoo_timing as vt
from tests.gamedata import requires_file, work_path

FACTS = ("mame", "m3-facts")
MAME_SPIN_MEDIAN = 215767  # frame-capture.md, "Pace" (mame/m2-facts/spin.txt), the brief's pin
PACE_BOUND = 0.02          # the milestones within 2% of MAME
SPIN_BOUND = 0.05          # the spin median within 5% of MAME


def pace_rows():
    """(time_ns_since_entry, kind, fields) for each row of pace.txt, times shifted to the
    runtime's base (GAME.EXE's entry)."""
    with open(work_path(*FACTS, "pace.txt"), encoding="latin-1") as f:
        for line in f:
            if line.startswith("#"):
                continue
            t, kind, rest = (line.rstrip("\n").split(" ", 2) + ["", ""])[:3]
            yield int(t) - vt.ENTRY_NS, kind, rest


@requires_file(*FACTS, "pace.txt")
class PaceTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        rows = list(pace_rows())
        cls.mame_console = [t for t, k, _ in rows if k == "console"]
        cls.mame_tasks = [t for t, k, _ in rows if k in ("create", "exit")]
        cls.mame_spins = [int(r.split()[0], 16) for t, k, r in rows if k == "spin"]
        cls.trace = test_boot.long_run()[1]

    DCS_WAIT_NS = 3_000_000_000  # the lower bound on the sound board's boot wait the port skips

    def rel(self, port, mame):
        return abs(port - mame) / mame if mame else (0.0 if port == mame else 1.0)

    def test_pace_like_mame(self):
        """The scheduler's VBLANK-wait spin median is within 5% of MAME's 215,767 (the CPU's
        pace against the card is right: the core win of counting instructions). The milestone
        times (console lines 13 to 25, the task events) do NOT meet the 2% bound: the port does
        not model the sound board's ~4 s boot wait, so the brief's escape hatch applies (Step 4;
        runtime.md, "The clock", records the residuals). The game polls the DCS, which the stub
        answers at once, so between console lines 12 and 13 the port runs far fewer poll
        iterations than MAME and from line 13 on is seconds early. What the pace still shows:
        the unmodelled waits only make the port EARLIER, never later, and lines 1 to 12 (before
        the wait) track MAME to a few percent."""
        # the spin median within 5% of MAME's -- met (measured ~3%)
        self.assertTrue(self.trace.spins, "no spins recorded")
        median = statistics.median(self.trace.spins)
        r = self.rel(median, MAME_SPIN_MEDIAN)
        self.assertLessEqual(r, SPIN_BOUND, f"spin median: port {median} MAME "
                             f"{MAME_SPIN_MEDIAN} ({r:.3%})")
        self.assertLess(max(self.trace.spins), 10_000_000)  # far below the game's 100 M reboot

        # the milestone times: the port is never later than MAME (the unmodelled waits only make
        # it earlier), and lines 1 to 12, before the sound board's boot wait, track within 4%
        self.assertEqual(len(self.mame_console), 25)
        self.assertEqual(len(self.trace.console_t), 25)
        for i in range(12):
            self.assertLessEqual(self.rel(self.trace.console_t[i], self.mame_console[i]), 0.04,
                                 f"console line {i + 1} before the wait")
        for i, (pt, mt) in enumerate(zip(self.trace.console_t, self.mame_console)):
            self.assertLessEqual(pt, int(mt * 1.05), f"console line {i + 1} later than MAME")
        port_tasks = [t for _event, t in self.trace.task_t]
        self.assertEqual(len(port_tasks), len(self.mame_tasks))
        for k, (pt, mt) in enumerate(zip(port_tasks, self.mame_tasks)):
            self.assertLessEqual(pt, int(mt * 1.05), f"task event {k} later than MAME")

        # the one large unexplained interval: the ~4 s the port skips between lines 12 and 13
        gap_port = self.trace.console_t[12] - self.trace.console_t[11]
        gap_mame = self.mame_console[12] - self.mame_console[11]
        self.assertGreater(gap_mame - gap_port, self.DCS_WAIT_NS)


# --- the real-time pacing (no game data): runtime/main/pace.c through pace_driver ------------

REPO = charness.REPO
PACE_C = os.path.join(REPO, "runtime", "main", "pace.c")
PACE_H = os.path.join(REPO, "runtime", "main", "pace.h")
PACE_DRIVER = os.path.join(REPO, "tests", "harness", "pace_driver.c")
PACE_CACHE = os.path.join(tempfile.gettempdir(), "carnevil-pace-driver")

FRAME_NS = 18476190  # the card's attract frame period (hardware-usage.md, "Video timing")


def build_pace_driver():
    """Path of pace_driver linked with pace.c (no runtime); skips without `cc`."""
    cc = charness._cc()
    flags = charness.CFLAGS + charness.RUNTIME_WARNINGS + charness.SANITIZE
    h = hashlib.sha256()
    st = os.stat(os.path.realpath(cc))
    h.update(f"{os.path.realpath(cc)}\0{st.st_size}\0{st.st_mtime_ns}\0".encode())
    h.update("\0".join(flags).encode())
    for path in (PACE_C, PACE_H, PACE_DRIVER):
        with open(path, "rb") as f:
            h.update(path.encode() + b"\0" + hashlib.sha256(f.read()).digest())
    out = os.path.join(PACE_CACHE, h.hexdigest()[:32])
    exe = os.path.join(out, "pace_driver")
    if os.path.exists(exe):
        return exe
    os.makedirs(PACE_CACHE, exist_ok=True)
    tmp = tempfile.mkdtemp(dir=PACE_CACHE, prefix="build-")
    try:
        includes = ("-I", os.path.dirname(PACE_C))
        charness._cc_run([cc, *flags, *includes, *([PACE_C, PACE_DRIVER]),
                          "-o", os.path.join(tmp, "pace_driver")])
        try:
            os.rename(tmp, out)
        except OSError:
            if not os.path.exists(exe):
                raise
    finally:
        if os.path.isdir(tmp):
            shutil.rmtree(tmp)
    return exe


class MapsTimeTest(unittest.TestCase):
    def drive(self, commands):
        """Run pace_driver on the given command lines; return (slept, outputs) where slept is
        the list of per-frame sleeps and outputs the dict of the last resyncs/now reported."""
        exe = build_pace_driver()
        res = subprocess.run([exe], input="\n".join(commands) + "\n", capture_output=True,
                             text=True, timeout=60)
        self.assertEqual(res.returncode, 0, res.stderr)
        slept, outputs = [], {}
        for line in res.stdout.splitlines():
            key, value = line.split()
            if key == "slept":
                slept.append(int(value))
            else:
                outputs[key] = int(value)
        return slept, outputs

    def test_pace_maps_time(self):
        """pace maps virtual time to host time one-for-one, and a host stall re-anchors once.

        54 frames one frame period apart, with no work between them, each sleep exactly one
        period, so a virtual second of frames sleeps a host second (997,714,260 ns, ~0.9976 s).
        A 2 s stall part way through puts the machine far behind the host: pace re-anchors
        exactly once and, from there, never sleeps for less than zero or more than one frame."""
        # the map: 54 frames at k*FRAME_NS, no work between -- each sleeps one frame
        n = 54
        cmds = ["start"] + [f"frame {FRAME_NS * k}" for k in range(1, n + 1)] + ["resyncs"]
        slept, outputs = self.drive(cmds)
        self.assertEqual(len(slept), n)
        self.assertTrue(all(s == FRAME_NS for s in slept), slept)
        self.assertEqual(sum(slept), n * FRAME_NS)   # 997,714,260 ns, ~0.9976 s
        self.assertAlmostEqual(sum(slept) / 1e9, 0.9977, places=4)
        self.assertEqual(outputs["resyncs"], 0)

        # the stall: five frames on schedule, then the host jumps 2 s forward, then five more
        before = 5
        cmds = ["start"] + [f"frame {FRAME_NS * k}" for k in range(1, before + 1)]
        cmds += ["advance 2000000000"]
        cmds += [f"frame {FRAME_NS * k}" for k in range(before + 1, before + 6)]
        cmds += ["resyncs"]
        slept, outputs = self.drive(cmds)
        self.assertEqual(outputs["resyncs"], 1)              # re-anchored exactly once
        self.assertEqual(slept[:before], [FRAME_NS] * before)
        after = slept[before:]
        self.assertEqual(after[0], 0)                        # the resync frame does not sleep
        for s in after:
            self.assertGreaterEqual(s, 0)                    # never shorter than zero
            self.assertLessEqual(s, FRAME_NS)                # never longer than a frame


if __name__ == "__main__":
    unittest.main()
