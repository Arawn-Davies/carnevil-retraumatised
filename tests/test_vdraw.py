"""The draw-event layer (runtime/hw/vdraw.h, vdraw.c) and the CPU ENHANCED renderer moved onto
it (runtime/hw/voodoo_hd.c): the software Voodoo emits each draw, fully decoded, at the hooks
the ENHANCED renderer used (commit 49be213), and that renderer now reads only the events.

Four checks, by what each needs:

- EventFieldsTest (tests/harness/hw_driver.c, no game data): a Gouraud and a textured triangle
  drawn through the registers; the captured VD_TRIANGLE event's vertices, iterated starts,
  gradients, mode words and TMU state are the values written.
- QueueTest (hw_driver.c, no game data): the batches that carry a frame's events to the render
  thread. A slow consumer gets every batch in order while the producer waits at
  VDRAW_QUEUE_FRAMES pending, and a batch stores each event at its own payload size (ruling R7).
- EventsMachineTest (game data, the WINDOW=1 program of tests/test_window.py run headless): with
  the counting sink (CARNEVIL_VDRAW_COUNT=1) a 20 s trace is byte-identical to one without, and
  the count line on stderr reports triangles, fastfills and LFB pixels.
- HdGoldenTest (game data, the sound ROM, and a golden folder): a 75 s 4x run's snapshots
  (CARNEVIL_SNAP_DIR) are byte-identical to the golden ones of the pre-event build (ruling R1:
  CARNEVIL_HD_GOLDEN names the folder; the test skips without it). The golden frames depend on
  more than the renderer: on the recompiled game code, and on the build stamp the boot screen
  shows (carnevil.c's patch_boot_screen draws the commit and the date into the card's memory,
  so the boot-screen frames of two builds differ by that text alone). CARNEVIL_HD_PROGRAM
  therefore names the program to run, built from the same generated code and with the same
  stamp as the golden run's; the test skips unless both variables are set (ruling R6).
"""
import os
import re
import shutil
import subprocess
import tempfile
import unittest

from tests.gamedata import requires_file, sound_rom, work_path
from tests.test_hw import HwTestCase, wr
from tests.test_voodoo_fb import FBZCOLORPATH, TRIANGLE, reg, setup
from tests.test_window import DUMMY, window_program

TEX = 0xA8800000
# the FBI's iterated registers (offset = register * 4): startR..startA, d/dX, d/dY
STARTR, STARTG, STARTB, STARTZ, STARTA, STARTW = 0x020, 0x024, 0x028, 0x02C, 0x030, 0x03C
DRDX, DGDX, DBDX, DZDX, DADX, DWDX = 0x040, 0x044, 0x048, 0x04C, 0x050, 0x05C
DRDY, DGDY, DBDY, DZDY, DADY, DWDY = 0x060, 0x064, 0x068, 0x06C, 0x070, 0x07C
# the TMU's fixed S and T (14.18, stored << 14) and their gradients
STARTS, STARTT, DSDX, DTDX, DSDY, DTDY = 0x034, 0x038, 0x054, 0x058, 0x074, 0x078
TEXMODE, TLOD, TEXBASE = 0x300, 0x304, 0x30C
FBZMODE = 0x110
# hw_driver.c's "vdtri" line, in order
VDTRI = ("v0x v0y v1x v1y v2x v2y ax ay sr sg sb sa sz sw drdx dgdx dbdx dadx dzdx dwdx "
         "drdy dgdy dbdy dady dzdy dwdy fbz cp textured starts startt startw dsdx dtdx dwdx_t "
         "dsdy dtdy dwdy_t texmode tlod texgen count").split()
COUNT_LINE = re.compile(r"carnevil: vdraw: (\d+) triangles, (\d+) fastfills, (\d+) lfb pixels")


def sext24(v):
    v &= 0xFFFFFF
    return v - (1 << 24) if v & 0x800000 else v


def s32(v):
    v &= 0xFFFFFFFF
    return v - (1 << 32) if v & 0x80000000 else v


class EventFieldsTest(HwTestCase):
    VERTS = [(0x40, 0x30), (0x2A0, 0x58), (0x88, 0x310)]  # 12.4: three distinct rows

    def iterated(self):
        """Iterated-register writes with a mix of signs, and the values the event must carry
        (the colour registers as MAME's sign-extended 24-bit fixed form, W shifted up 2)."""
        values = {STARTR: 0x012345, STARTG: 0x0ABCDE, STARTB: 0x7FF000, STARTA: 0x800001,
                  STARTZ: 0x12345678, STARTW: 0x00000100,
                  DRDX: 0xFFF000, DGDX: 0x000123, DBDX: 0x800000, DADX: 0x7FFFFF,
                  DZDX: 0xFFFF0000, DWDX: 0xFFFFFFF0,
                  DRDY: 0x000010, DGDY: 0xFEDCBA, DBDY: 0x000001, DADY: 0xFFFFFF,
                  DZDY: 0x00010000, DWDY: 0x00000020}
        want = {"sr": sext24(values[STARTR]), "sg": sext24(values[STARTG]),
                "sb": sext24(values[STARTB]), "sa": sext24(values[STARTA]),
                "sz": s32(values[STARTZ]), "sw": s32(values[STARTW]) << 2,
                "drdx": sext24(values[DRDX]), "dgdx": sext24(values[DGDX]),
                "dbdx": sext24(values[DBDX]), "dadx": sext24(values[DADX]),
                "dzdx": s32(values[DZDX]), "dwdx": s32(values[DWDX]) << 2,
                "drdy": sext24(values[DRDY]), "dgdy": sext24(values[DGDY]),
                "dbdy": sext24(values[DBDY]), "dady": sext24(values[DADY]),
                "dzdy": s32(values[DZDY]), "dwdy": s32(values[DWDY]) << 2}
        return [reg(off, v) for off, v in values.items()], want

    def draw(self, cp, extra=()):
        cmds, want = self.iterated()
        cmds = setup() + ["vdcapture"] + cmds + list(extra) + [reg(FBZMODE, 0x200),
                                                               reg(FBZCOLORPATH, cp)]
        for i, (x, y) in enumerate(self.VERTS):
            cmds += [reg(0x008 + 8 * i, x), reg(0x00C + 8 * i, y)]
        out, _ = self.drive(cmds + [reg(TRIANGLE, 0), "vdtri"])
        lines = out.all("vdtri")
        self.assertEqual(len(lines), 1, out.text)
        got = dict(zip(VDTRI, (int(v) for v in lines[0])))
        self.assertEqual(got["count"], 1)
        return got, want

    def check_common(self, got, want, cp):
        # the vertices sorted by y, as vfb_triangle sorts them (in 1/16 pixels)
        verts = sorted(self.VERTS, key=lambda v: v[1])
        self.assertEqual([(got[f"v{i}x"], got[f"v{i}y"]) for i in range(3)], verts)
        self.assertEqual((got["ax"], got["ay"]), self.VERTS[0])
        for k, v in want.items():
            self.assertEqual(got[k], v, k)
        self.assertEqual(got["fbz"], 0x200)
        self.assertEqual(got["cp"], cp)

    def test_tri_event_fields(self):
        """A Gouraud triangle (colour path 0, the iterated RGB) and a textured one (colour path
        1, the TMU's texel): the VD_TRIANGLE event carries the sorted vertices, vertex A, the
        iterated starts and gradients, fbzMode and fbzColorPath as written; the textured one
        also TMU0's S/T starts and gradients (14.18 shifted up 14), textureMode, tLOD and the
        texture-memory generation (one per texture write)."""
        got, want = self.draw(0x0)
        self.check_common(got, want, 0x0)
        self.assertEqual(got["textured"], 0)

        tmu = {STARTS: 0x00012345, STARTT: 0xFFFF0000, DSDX: 0x00000400, DTDX: 0xFFFFFC00,
               DSDY: 0x00000010, DTDY: 0x00000020}
        tex = [reg(TEXBASE, 0), reg(TLOD, 0), reg(TEXMODE, 0x08241A00),
               wr(4, TEX, 0x12345678), wr(4, TEX + 4, 0x9ABCDEF0)]
        tex += [reg(off, v) for off, v in tmu.items()]
        got, want = self.draw(0x1, tex)
        self.check_common(got, want, 0x1)
        self.assertEqual(got["textured"], 1)
        self.assertEqual(got["texmode"], 0x08241A00)
        self.assertEqual(got["tlod"], 0)
        self.assertEqual(got["texgen"], 2)
        for name, off in (("starts", STARTS), ("startt", STARTT), ("dsdx", DSDX),
                          ("dtdx", DTDX), ("dsdy", DSDY), ("dtdy", DTDY)):
            self.assertEqual(got[name], s32(tmu[off]) << 14, name)


class QueueTest(HwTestCase):
    def test_queue_blocks_not_drops(self):
        """100 batches pushed through the batching sink (one VD_FRAME each, frames 0 to 99) to
        a render thread whose consumer sleeps 5 ms a batch: it receives every frame, in order,
        and the producer waited rather than run ahead, never more than VDRAW_QUEUE_FRAMES (8)
        batches pending, and it did reach 8 (so the wait was exercised)."""
        out, _ = self.drive(["vdqueue 100 5"])
        lines = out.all("vdqueue")
        self.assertEqual(len(lines), 1, out.text)
        fields = lines[0]
        self.assertEqual(fields[0], "maxpending")
        self.assertEqual(int(fields[1]), 8)
        self.assertEqual(fields[2], "frames")
        self.assertEqual([int(v) for v in fields[3:]], list(range(100)))

    def test_batch_stores_payload_sizes(self):
        """A queued batch stores each event at its own payload size, never the whole event
        union (ruling R7): 1000 raw LFB pixel writes and a VD_FRAME take at most 24 bytes an
        event, and every write comes back from the batch as it was given."""
        out, _ = self.drive(["vdbatch 1000"])
        lines = out.all("vdbatch")
        self.assertEqual(len(lines), 1, out.text)
        events, nbytes, intact = (int(v) for v in lines[0])
        self.assertEqual(events, 1001)
        self.assertLessEqual(nbytes, 1001 * 24)
        self.assertEqual(intact, 1)


@requires_file("part0_files", "GAME.EXE")
@requires_file("carnevil.raw")
class EventsMachineTest(unittest.TestCase):
    def test_events_do_not_change_the_machine(self):
        """A headless 20 s run with the counting sink installed (CARNEVIL_VDRAW_COUNT=1) writes
        the same trace bytes as one without: emitting the events changes nothing the machine
        does. Its count line on stderr reports triangles, fastfills and LFB pixels, so the
        hooks did fire."""
        exe = window_program()
        raw = work_path("carnevil.raw")
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        traces, errs = [], []
        for name, extra in (("off", {}), ("on", {"CARNEVIL_VDRAW_COUNT": "1"})):
            sub = os.path.join(d, name)
            os.makedirs(sub)
            res = subprocess.run([exe, "--disk", raw, "--seconds", "20", "--quiet",
                                  "--overlay", sub + "/ov", "--nvram", sub + "/nv",
                                  "--trace", sub + "/t"], capture_output=True, text=True,
                                 timeout=1200, env=dict(os.environ, **extra))
            self.assertEqual(res.returncode, 0, res.stderr[-2000:])
            with open(sub + "/t", "rb") as f:
                traces.append(f.read())
            errs.append(res.stderr)
        self.assertIsNone(COUNT_LINE.search(errs[0]), errs[0])
        m = COUNT_LINE.search(errs[1])
        self.assertIsNotNone(m, errs[1][-2000:])
        tris, fills, lfbs = (int(g) for g in m.groups())
        self.assertGreater(tris, 0)
        self.assertGreater(fills, 0)
        self.assertGreater(lfbs, 0)
        self.assertEqual(traces[0], traces[1])


@requires_file("part0_files", "GAME.EXE")
@requires_file("carnevil.raw")
class HdGoldenTest(unittest.TestCase):
    def test_hd_output_unchanged_by_events(self):
        """The ENHANCED renderer at 4x, now fed by the events, shows exactly what it showed
        before them: a 75 s windowed, unpaced run under the dummy video driver saves the same
        snapshot bytes (every 270th frame, CARNEVIL_SNAP_DIR) as the golden run of the
        pre-event build (CARNEVIL_HD_GOLDEN, ruling R1)."""
        golden = os.environ.get("CARNEVIL_HD_GOLDEN")
        exe = os.environ.get("CARNEVIL_HD_PROGRAM")
        if not golden or not os.path.isdir(golden):
            self.skipTest("CARNEVIL_HD_GOLDEN is not set to a folder of golden 4x snapshots")
        # ruling R6: no fallback build, whose boot-screen stamp would differ from the golden's
        if not exe or not os.path.isfile(exe):
            self.skipTest("CARNEVIL_HD_PROGRAM is not set to a program stamped like the golden")
        want = sorted(n for n in os.listdir(golden) if re.fullmatch(r"\d{5}\.ppm", n))
        if not want:
            self.skipTest(f"no NNNNN.ppm in {golden}")
        rom = sound_rom()
        if rom is None:
            self.skipTest("sound ROM not found: sound102.u95")
        raw = work_path("carnevil.raw")
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        res = subprocess.run([exe, "--disk", raw, "--sound-rom", rom, "--seconds", "75",
                              "--quiet", "--window", "--unpaced", "--overlay", d + "/ov",
                              "--nvram", d + "/nv"], capture_output=True, text=True,
                             timeout=1800,
                             env=dict(DUMMY, CARNEVIL_RENDER="4x", CARNEVIL_SNAP_DIR=d))
        self.assertEqual(res.returncode, 0, res.stderr[-2000:])
        got = sorted(n for n in os.listdir(d) if re.fullmatch(r"\d{5}\.ppm", n))
        self.assertEqual(got, want)
        differ = []
        for name in want:
            with open(os.path.join(golden, name), "rb") as f:
                a = f.read()
            with open(os.path.join(d, name), "rb") as f:
                b = f.read()
            if a != b:
                differ.append(name)
        self.assertEqual(differ, [], "snapshots differ from the golden run")


if __name__ == "__main__":
    unittest.main()
