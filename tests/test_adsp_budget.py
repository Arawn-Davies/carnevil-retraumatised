"""The ADSP-2115 real-time instruction budget (M5 Task 4).

The DCS board's ADSP-2115 runs at 16 MHz (one instruction per cycle). The primary clocking design
interprets it on the machine thread, alongside the recompiled MIPS, so the interpreter must clear
16 M instr/s with room to spare. `adsp_driver bench N` runs N instructions of two representative
loops -- an idle poll and a MAC-heavy decode -- and prints the wall-clock ns of each; this test
asserts the measured rate, on the SLOWER of them, clears the floor times the margin on THIS host.

A host that fails this is the fallback trigger (separate ADSP thread + resampling bridge); see
docs/analysis/dcs-board.md. To measure another host, cross-build the driver and run
`python3 tests/test_adsp_budget.py <driver>` there (see rates_from_driver).
"""
import os
import subprocess
import sys
import unittest

ADSP_HZ = 16_000_000            # the DCS ADSP-2115 clock: instructions/second needed for real time
MARGIN = 3.0                    # shared-thread headroom: the machine thread also runs the MIPS
FLOOR_IPS = ADSP_HZ * MARGIN    # instr/s the slower loop must clear
BENCH_INSTRS = 20_000_000
RUN_ALONE = True                # tools/run_tests.py runs this alone, first: it measures the host


def rates_from_driver(exe, n=BENCH_INSTRS):
    """Run `bench n` on the driver binary `exe`; return {loop name: instr/s}."""
    res = subprocess.run([exe], input=f"bench {n:x}\n", capture_output=True, text=True, timeout=300)
    if res.returncode != 0:
        raise AssertionError(f"driver exited {res.returncode}: {res.stderr}")
    rates = {}
    for line in res.stdout.splitlines():
        parts = line.split()
        if len(parts) == 4 and parts[0] == "bench":
            instrs, ns = int(parts[2]), int(parts[3])
            rates[parts[1]] = instrs * 1e9 / ns
    return rates


def assert_budget(testcase, rates):
    testcase.assertEqual(sorted(rates), ["idle", "mac"], f"bench must report both loops: {rates}")
    worst = min(rates.values())
    testcase.assertGreaterEqual(
        worst, FLOOR_IPS,
        f"interpreted ADSP-2115 does {worst / 1e6:.1f} M instr/s (idle {rates['idle'] / 1e6:.1f}, "
        f"mac {rates['mac'] / 1e6:.1f}); needs >= {FLOOR_IPS / 1e6:.0f} M "
        f"({MARGIN:g}x the {ADSP_HZ / 1e6:.0f} MHz clock). This is the fallback trigger.")


class AdspBudgetTest(unittest.TestCase):
    def test_adsp_budget(self):
        from tests.test_adsp import build_adsp_driver
        rates = rates_from_driver(build_adsp_driver(False))
        print("\nadsp bench: " + ", ".join(f"{k} {v / 1e6:.1f} M instr/s" for k, v in sorted(rates.items())))
        assert_budget(self, rates)


if __name__ == "__main__":
    if len(sys.argv) == 2 and os.path.exists(sys.argv[1]):
        r = rates_from_driver(sys.argv[1])
        print({k: round(v / 1e6, 1) for k, v in r.items()}, "M instr/s")
        sys.exit(0 if min(r.values()) >= FLOOR_IPS else 1)
    unittest.main()
