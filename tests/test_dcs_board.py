"""Task 6: boot the DCS board from the real sound102.u95 EPROM.

The board's power-on, as the game drives it: the SDRC selects the bootrom page, the ADSP boots it
through `adsp2115_load_boot_data`, and the DSP runs its own ROM code to the host-command wait loop.
Three tests, driven through `tests/harness/dcs_driver.c` and the `carnevil` program:

- `test_bootrom_rejects_bad_size`: `dcs_load_bootrom` refuses a buffer that is not the measured
  32 KB, with the size in the reason, and accepts one that is (the design's -1/0 contract). No
  game data.
- `test_board_boots_to_waitloop` (board-ROM data, skips without it): after `dcs_load_bootrom` and
  the boot, running the DSP forward reaches its host-command wait loop -- spinning on the
  latch-status register DM 0x0403 (dcs2_2115_data_map's latch_status_r) in the relocated code at
  ~0x3F69, where the loader waits for a host word -- in a bounded instruction count that is
  identical on two independent runs. The boot wait emerges from running the EPROM's loader, not
  from a constant. No unmodelled access faults.
- `test_sound_rom_missing_refuses` (no data): `carnevil --sound-rom <nonexistent>` prints one line
  and exits 2 before any overlay or NVRAM file is created, like the disk-missing path.

The board is NOT clocked into the live run at Task 6 (that is Task 9), so these exercise the board
in the harness; the plain `carnevil --disk` run and the rest of the suite stay trace-neutral.
"""
import dataclasses
import os
import shutil
import subprocess
import tempfile
import unittest

from tests import charness, test_boot
from tests.gamedata import requires_file, requires_sound_rom, sound_rom, work_path
from tests.test_sdrc import Out, build_dcs_driver

# DCS2/ADSP-2115 data map (MAME dcs.cpp dcs2_2115_data_map). The booted sound102.u95 loader
# relocates its 24-bit main routine into high program SRAM (~0x3F69) and runs there; its
# host-command WAIT LOOP spins polling the latch-status register DM 0x0403 (latch_status_r). It
# reads the input-latch DATA at DM 0x0400 (input_latch_r) only once in early init and again when a
# host word actually arrives -- so "booted to the host-command wait loop" is the steady 0x0403 poll.
WAIT_POLL = 0x0403       # latch_status_r: where the booted loader's host-command wait loop spins
INPUT_LATCH = 0x0400     # input_latch_r: the host->DSP data word (read only when one is waiting)
# NOTE: carnevil's set_polling_offset(0x0af7) is a DIFFERENT address -- the spot the UPLOADED game
# program (OSYS) polls, which MAME overlays with install_speedup's cycle-eating hack. It is not
# mapped or read until OSYS is running, so it is NOT the boot-loader wait address. Earlier
# revisions of this test watched 0x0af7, then 0x0400, for the boot wait; both were oracle errors
# (the real EPROM's wait loop polls the status register 0x0403), corrected here.
PROGRAM_POLL_OFFSET = 0x0AF7  # documented only; the uploaded program's poll spot, unused in boot
BOOTROM_BYTES = 0x8000           # dcs.c DCS_BOOTROM_BYTES: the measured sound102.u95 size
# A ceiling well past the ~4 s boot wait (4 s * 16 MHz ~= 64 M instructions); the run stops at the
# poll loop long before this, and a divergent engine would hit the cap instead of spinning forever.
INSTR_CAP = 0x8000000            # 128 M instructions


def run_driver(commands, sanitize=False, timeout=600):
    exe = build_dcs_driver(sanitize)
    res = subprocess.run([exe], input="\n".join(commands) + "\n", capture_output=True,
                         text=True, timeout=timeout)
    if res.returncode != 0:
        raise AssertionError(f"dcs_driver exited {res.returncode}: {res.stderr}")
    return Out(res.stdout.splitlines())


class BootromSizeTest(unittest.TestCase):
    def _write(self, data):
        fd, path = tempfile.mkstemp(suffix=".u95")
        with os.fdopen(fd, "wb") as f:
            f.write(data)
        self.addCleanup(os.unlink, path)
        return path

    def test_bootrom_rejects_bad_size(self):
        """A wrong-length buffer to dcs_load_bootrom is refused with the size named; the measured
        32 KB is accepted (the -1-with-a-reason / 0 contract). Run sanitized too (UB-clean)."""
        for sanitize in (False, True):
            short = self._write(b"\x00" * 100)
            o = run_driver([f"loadbootrom {short}"], sanitize=sanitize)
            line = o.next("loadbootrom")
            self.assertEqual(line[1], "refused", f"100 bytes should be refused ({line})")
            reason = " ".join(line[2:])
            self.assertIn("100", reason, reason)
            self.assertIn("32768", reason, reason)

            exact = self._write(b"\x00" * BOOTROM_BYTES)
            o = run_driver([f"loadbootrom {exact}"], sanitize=sanitize)
            self.assertEqual(o.next("loadbootrom")[1], "ok",
                             "a 32 KB sound ROM must be accepted")


@requires_sound_rom
class BoardBootTest(unittest.TestCase):
    def _boot_and_run(self, extra=(), sanitize=False):
        rom = sound_rom()
        cmds = [f"loadbootrom {rom}", f"watch {WAIT_POLL:x}", f"runto {INSTR_CAP:x}", "getfault",
                *extra]
        o = run_driver(cmds, sanitize=sanitize)
        self.assertEqual(o.next("loadbootrom")[1], "ok", "the 32 KB EPROM must load")
        return o

    def test_board_boots_to_waitloop(self):
        """Booted from the real EPROM, the DSP runs its own loader to the host-command wait loop at
        DM 0x0403 (latch_status) in a bounded, deterministic instruction count -- identical on
        two runs -- without any unmodelled-access fault, then keeps polling (a loop, not a one-off
        read)."""
        o = self._boot_and_run(extra=["run 100000"])
        reached, instrs, reads = o.next("runto")[1:4]
        reached, instrs, reads = int(reached, 16), int(instrs, 16), int(reads, 16)
        self.assertEqual(reached, 1,
                         "the booted EPROM never reached its host-command wait loop at DM 0x0403 "
                         f"(latch_status) within {INSTR_CAP:#x} instructions")
        self.assertGreater(instrs, 0)
        self.assertLess(instrs, INSTR_CAP, "the boot must settle into the poll loop, not run on")
        self.assertGreaterEqual(reads, 1)

        fault = o.next("fault")
        self.assertEqual(fault[1], "0",
                         "an unmodelled access faulted during the boot: " + " ".join(fault[2:]))

        # it is a loop: a further 0x100000 instructions keep polling DM 0x0403
        ran = o.next("ran")
        self.assertGreater(int(ran[2], 16), reads,
                           "the DSP did not keep polling 0x0403 -- not a stable wait loop")

        # determinism: a second, independent process reaches the loop at the same instruction count
        o2 = self._boot_and_run()
        instrs2 = int(o2.next("runto")[2], 16)
        self.assertEqual(instrs2, instrs,
                         "the boot-to-waitloop instruction count is not deterministic "
                         f"({instrs2:#x} != {instrs:#x})")

    def test_board_boots_to_waitloop_ubsan(self):
        """The boot path is UB-clean: the same reach under -fsanitize=undefined."""
        o = self._boot_and_run(sanitize=True)
        self.assertEqual(int(o.next("runto")[1], 16), 1, "the sanitized boot must reach the loop")
        self.assertEqual(o.next("fault")[1], "0")


# --- Task 7: the real host-latch responder (dcs_host_*), driven through dcs_driver.c ----------
#
# These exercise the real board M (the ADSP-2115 core + the SDRC + the 2 MB DRAM) through the
# host latch wired into the SDRC data map at DM 0x0400-0x0402, NOT the synthesised stub (which
# still serves the live `carnevil --disk` path until Task 9). The DSP side of the latch is driven
# by the harness (rdm/wdm at 0x0400/0x0401), standing in for the booted DSP where no EPROM is
# needed. The full attract handshake, which needs the booted EPROM to run and post 0x000A (and the
# uploaded OSYS to post 0x000C/0x0223), is the faithful MAME-trace replay in BoardReplayTest and
# skips without the sound ROM and the trace.


class RealResponderTest(unittest.TestCase):
    """The host-latch mechanics that do not need a booted EPROM: SOUNDSTAT derivation from the
    real latch + FIFO, the draining sound FIFO, and the no-guess SOUNDCTL gate surviving the
    rewrite."""

    def _stats(self, o, n):
        return [int(o.next("soundstat")[1], 16) for _ in range(n)]

    def test_soundstat_derivation(self):
        """SOUNDSTAT's 0x80 (can-take), 0x40 (word-waiting), 0x8000 (program) and 0x08 (FIFO
        empty) bits track the real latch/FIFO state across a scripted exchange: a host word fills
        the input latch (0x80 clears), the DSP reads and acks it (0x80 returns), the DSP posts an
        output word (0x40 sets), the host reads it (0x40 clears); 0x002A boots the uploaded
        program (0x8000 sets), a reset clears it."""
        o = run_driver([
            "reset", "soundstat",                 # 0x88: can-take + FIFO empty
            "dataw 1234", "soundstat",            # 0x08: input latch full, cannot take
            "rdm 400", "wdm 400 0", "soundstat",  # 0x88: DSP read + ack -> can take again
            "wdm 401 ab", "soundstat",            # 0xC8: DSP posted a word -> 0x40 waiting
            "datar", "soundstat", "ackw",         # datar 0xAB, 0x88: read clears 0x40
            "dataw 2a", "soundstat",              # 0x8008: 0x002A booted the program; input full
            "wdm 400 0", "soundstat",             # 0x8088: program + can-take
            "reset", "soundstat",                 # 0x88: the reset clears the program bit
        ])
        self.assertEqual(self._stats(o, 2), [0x88, 0x08])
        self.assertEqual(self._stats(o, 2), [0x88, 0xC8])
        self.assertEqual(int(o.next("datar")[1], 16), 0xAB)
        self.assertEqual(self._stats(o, 3), [0x88, 0x8008, 0x8088])
        self.assertEqual(self._stats(o, 1), [0x88])

    def test_fifo_drains(self):
        """Unlike the stub, writing the sound FIFO and having the board consume it DRAINS it: the
        fill rises as words are written (0x08 empty -> 0x10 half -> 0x30 full) and FALLS as the
        board reads them; a write to a full FIFO does not stop, the fill holds at the depth."""
        o = run_driver(
            ["reset", "soundstat"]
            + ["fifow"] * 256 + ["soundstat"]        # half full
            + ["fifow"] * 256 + ["soundstat"]        # full (512)
            + ["fifow", "fifofill"]                  # a write to a full FIFO: no stop, holds at 512
            + ["fifor"] * 256 + ["soundstat", "fifofill"]
            + ["fifor"] * 256 + ["soundstat", "fifofill"])
        self.assertEqual(self._stats(o, 1), [0x88])        # empty: 0x08
        self.assertEqual(self._stats(o, 1), [0x90])        # half: 0x10
        self.assertEqual(self._stats(o, 1), [0xB0])        # full: 0x30 (half + full)
        self.assertEqual(int(o.next("fifofill")[1], 16), 512, "a full FIFO must not overflow/stop")
        self.assertEqual(self._stats(o, 1), [0x90])        # drained to half
        self.assertEqual(int(o.next("fifofill")[1], 16), 256)
        self.assertEqual(self._stats(o, 1), [0x88])        # drained to empty
        self.assertEqual(int(o.next("fifofill")[1], 16), 0)

    def test_soundctl_takes_any_value_bit0_is_reset(self):
        """SOUNDCTL follows MAME (midwayic.cpp IOASIC_SOUNDCTL -> dcs reset_w(newreg & 1)): every
        value is accepted and only bit 0 reaches the board. The attract trace only ever showed
        0x0000/0x0001/0x000F, but the game writes 0x000E at game over -- refusing it stopped the
        run there."""
        o = run_driver(["reset", "soundctl f", "soundctl 0", "soundctl 1",
                        "soundctl 3", "soundctl 2", "soundctl e"])
        for v in ("000F", "0000", "0001", "0003", "0002", "000E"):
            self.assertEqual(o.next("soundctl")[1], "ok", v)

    def test_soundctl_bit2_clear_empties_the_fifo(self):
        """Every SOUNDCTL write with bit 2 clear empties the IOASIC's sound FIFO (midwayic.cpp
        IOASIC_SOUNDCTL: fifo_reset_w(~newreg & 4)); a write with bit 2 set leaves it. The game
        writes 0x0001 then 0x000F before each stream starts: the 0x0001 must drop the words a
        stopped stream left, or the board (which starts reading on a full FIFO) and the game's
        streamer (which refills on an empty one) wait on each other for ever -- the level-load
        hang."""
        o = run_driver(
            ["reset"] + ["fifow"] * 256 + ["fifofill", "soundstat"]
            + ["soundctl f", "fifofill"]                       # bit 2 set: kept
            + ["soundctl e", "fifofill"]                       # bit 2 set: kept
            + ["soundctl 1", "fifofill", "soundstat"]          # bit 2 clear: emptied
            + ["fifow"] * 3 + ["soundctl 0", "fifofill"]       # 0x0000 (reset hold) too
            + ["soundctl 1", "fifow", "soundctl b", "fifofill"])  # 0x000B: bit 2 clear
        self.assertEqual(int(o.next("fifofill")[1], 16), 256)
        self.assertEqual(self._stats(o, 1), [0x90])
        self.assertEqual(int(o.next("fifofill")[1], 16), 256, "0x000F must not empty the FIFO")
        self.assertEqual(int(o.next("fifofill")[1], 16), 256, "0x000E must not empty the FIFO")
        self.assertEqual(int(o.next("fifofill")[1], 16), 0, "0x0001 must empty the FIFO")
        self.assertEqual(self._stats(o, 1), [0x88])        # empty again: 0x08
        self.assertEqual(int(o.next("fifofill")[1], 16), 0, "0x0000 must empty the FIFO")
        self.assertEqual(int(o.next("fifofill")[1], 16), 0, "0x000B must empty the FIFO")


# The 150 s attract capture has 112 SOUNDIN reads; the oracle (dcs-handshake.md, "the replies the
# game reads") splits into two kinds. The HLE-computable replies -- 0x000A after each reset, each
# 0x001A boot-block and 0x55D0/0x55D1 bank-block 16-bit data sum, and the 0x000A after each boot
# block -- are produced host-side by the download protocol and reproduced bit-for-bit here (97 of
# the 112). The remaining 15 are the booted-program replies (0x000C after 0x002A, 0x0223 after
# 0x55D4, and the stale reads that echo them): those require the uploaded OSYS to RUN its sound
# loop, which stalls (see the KNOWN GAP note on the second test).
TRACE = ("mame", "m2-facts", "dcs-trace.txt")
SOUNDIN_TOTAL = 112                  # the 150 s trace's SOUNDIN (0x690A) read count
HLE_REPLIES_MATCHED = 97             # every reset/boot-block/bank-block reply (host-side)
FIRST_BLOCK_SUM = 0xD9D2             # the 1st 0x001A boot block's measured 16-bit data sum
RESET_REPLY = 0x000A
BOOTED_REPLY = 0x000C                # after 0x002A (from the running OSYS program)
VERSION_REPLY = 0x0223              # after 0x55D4 (from the running OSYS program)

_REPLAY = {}


def _replay(testcase):
    """Boot the real board and replay the captured host-write trace through the real dcs_host_*
    responder once (cached). Returns a dict of the summary the driver's `dcsreplay` prints."""
    if "out" not in _REPLAY:
        rom, trace = sound_rom(), work_path(*TRACE)
        o = run_driver([f"loadbootrom {rom}", f"dcsreplay {trace}"], timeout=900)
        testcase.assertEqual(o.next("loadbootrom")[1], "ok", "the 32 KB EPROM must load")
        s = o.next("dcsreplay")      # soundin <matched> <total> <first_bad_line> <got> <want>
        k = o.next("dcsreplay")      # counts resets <> blocks <> commands <> soundout <> soundstat <>
        m = o.next("dcsreplay")      # key reset <g> <w> block <g> <w> booted <g> <w> version <g> <w>
        p = o.next("dcsreplay")      # pcm produced <> dropped <> highwater <>
        _REPLAY["out"] = {
            "matched": int(s[2]), "total": int(s[3]), "first_bad_line": int(s[4]),
            "first_bad_got": int(s[5], 16), "first_bad_want": int(s[6], 16),
            "resets": int(k[3]), "blocks": int(k[5]), "commands": int(k[7]),
            "reset": (int(m[3], 16), int(m[4], 16)), "block": (int(m[6], 16), int(m[7], 16)),
            "booted": (int(m[9], 16), int(m[10], 16)), "version": (int(m[12], 16), int(m[13], 16)),
            "pcm_produced": int(p[3]), "pcm_dropped": int(p[5]),
        }
    return _REPLAY["out"]


@requires_sound_rom
class BoardReplayTest(unittest.TestCase):
    """EPROM-gated faithful replay of the measured attract exchange (dcs-handshake.md) against the
    REAL booted board: feed the captured host-write stream (mame/m2-facts/dcs-trace.txt, incl. the
    OSYS/bank uploads) into the real dcs_host_* responder, run the booted DSP, and compare every
    word the game READ from SOUNDIN to MAME's recorded value. Replaces the old synthetic
    test_board_handshake_matches_measured (which fed a hand-built 0x001A block and so never started
    the real program). Needs the real sound102.u95 AND the trace; skips without either."""

    @requires_file(*TRACE)
    def test_replay_reproduces_the_hle_replies(self):
        """Every host-side (HLE-computable) reply the game read matches MAME bit-for-bit: 0x000A
        after each reset, each 0x001A boot-block and 0x55D0/0x55D1 bank-block data sum, and the
        0x000A after each boot block -- 97 of the 112 SOUNDIN reads. With the clocked SPORT1
        autobuffer landed (Task F8) there is no remaining divergence; the full 112/112 is asserted in
        test_osys_program_replies_and_pcm_frames below."""
        r = _replay(self)
        self.assertEqual(r["total"], SOUNDIN_TOTAL, "the 150 s trace has 112 SOUNDIN reads")
        self.assertEqual(r["reset"], (RESET_REPLY, RESET_REPLY),
                         "the reset reply must be 0x000A, posted by the running booted EPROM")
        self.assertEqual(r["block"][0], r["block"][1],
                         "the first boot-block checksum the board returns must match MAME's record")
        self.assertEqual(r["block"][1], FIRST_BLOCK_SUM,
                         "the 1st 0x001A boot block's measured data sum")
        self.assertGreaterEqual(r["matched"], HLE_REPLIES_MATCHED,
                                "every reset/boot-block/bank-block checksum reply must match")

    @requires_file(*TRACE)
    def test_osys_program_replies_and_pcm_frames(self):
        """Task F8 (the clocked SPORT1 autobuffer auto-transmit) landed. OSYS loads and runs, arms
        the SPORT1 autobuffer, and the core's clocked reg-timer auto-streams it: IRQ1 now fires on
        each buffer wrap, so OSYS advances past its DM 0x0AF7 poll and posts its program replies --
        0x000C after 0x002A and 0x0223 after 0x55D4 -- making the full 112/112 SOUNDIN match. The
        same auto-transmit feeds the PCM ring, so real audio frames are produced. (This test was
        @unittest.expectedFailure while the per-word SPORT model stalled OSYS; F8 flips it to green.)"""
        r = _replay(self)
        self.assertEqual(r["booted"], (BOOTED_REPLY, BOOTED_REPLY),
                         "0x002A must yield the 0x000C program reply from the running OSYS")
        self.assertEqual(r["version"], (VERSION_REPLY, VERSION_REPLY),
                         "0x55D4 must yield the 0x0223 version reply from the running OSYS")
        self.assertEqual(r["matched"], SOUNDIN_TOTAL,
                         "all 112 SOUNDIN reads must match MAME bit-for-bit")
        self.assertEqual(r["first_bad_line"], 0, "no SOUNDIN divergence may remain")
        self.assertGreater(r["pcm_produced"], 0,
                           "the clocked autobuffer must stream PCM frames into the ring (real audio)")


# --- Task 9: clock the real board into the live run, deterministically -----------------------
#
# The live `carnevil --sound-rom` run switches the DCS ioctl path from the stub to the REAL booted
# board (dcs_ioctl -> dcs_ioctl_live) and clocks the DSP from the virtual clock: the board advances
# to instr = floor(now_ns * 16e6 / 1e9) at each host sound access (and on a 1 ms clock event in the
# live run), a pure function of virtual time, so SPORT1 streams into the PCM ring. These exercise
# that path through dcs_driver.c's live commands (activate / vnow / ioctl / clockto / dcsclock), which
# drive the exact production code (dcs_ioctl / dcs_clock_advance_ns) with a settable virtual clock.

DCS_C = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                     "runtime", "hw", "dcs.c")


def _run_driver_raw(commands, timeout=120):
    """Run dcs_driver.c on `commands`, returning its raw stdout string (for byte-exact compares)."""
    exe = build_dcs_driver(False)
    res = subprocess.run([exe], input="\n".join(commands) + "\n", capture_output=True,
                         text=True, timeout=timeout)
    if res.returncode != 0:
        raise AssertionError(f"dcs_driver exited {res.returncode}: {res.stderr}")
    return res.stdout


class BoardClockDeterminismTest(unittest.TestCase):
    def test_no_host_clock_read_in_dcs_c(self):
        """The live board advance is a pure function of virtual time: dcs.c reads NO host clock, so a
        run is the same every time (the determinism contract)."""
        with open(DCS_C, encoding="utf-8") as f:
            src = f.read()
        import re
        # strip C comments and strings so prose like "the board advances by virtual time" cannot
        # masquerade as a host-clock call, then forbid the wall-clock/host-time APIs and <time.h>.
        code = re.sub(r"/\*.*?\*/", " ", src, flags=re.S)
        code = re.sub(r"//[^\n]*", " ", code)
        code = re.sub(r'"(?:\\.|[^"\\])*"', '""', code)
        for pat in (r"\bclock_gettime\b", r"\bgettimeofday\b", r"\bCLOCK_MONOTONIC\b",
                    r"\bCLOCK_REALTIME\b", r"\bmach_absolute_time\b", r"\bgetrusage\b",
                    r"\btime\s*\(", r"\bclock\s*\(", r"#\s*include\s*<time\.h>"):
            self.assertIsNone(re.search(pat, code),
                              f"dcs.c reads the host clock ({pat}) -- the board advance must be a "
                              "pure function of virtual time")

    @requires_sound_rom
    def test_board_clock_deterministic(self):
        """Two independent processes clock the booted+activated board to the same virtual time through
        the real live ioctl path (a reset hold at 1 ms, a release at 2 ms, then advance to 30 ms) and
        produce byte-identical output -- the same instruction count, SOUNDSTAT and the reset reply
        0x000A the running booted EPROM posts. No host-clock read (above)."""
        rom = sound_rom()
        seq = [f"loadbootrom {rom}", "activate",
               "vnow f4240",  "ioctl 6906 0",     # SOUNDCTL hold in reset @ 1 ms (0xf4240 ns)
               "vnow 1e8480", "ioctl 6906 1",     # SOUNDCTL release @ 2 ms -> reboot the booted EPROM
               "clockto 1c9c380",                 # advance the board to 30 ms (0x1c9c380 ns)
               "ioctl 6909 0", "ioctl 690a 0", "instr"]
        a = _run_driver_raw(seq)
        b = _run_driver_raw(seq)
        self.assertEqual(a, b, "the clocked board is not deterministic across two runs")
        o = Out(a.splitlines())
        self.assertEqual(o.next("activate")[1], "1", "the board must be clocked in")
        # advanced to 30 ms: floor(30e6 * 16e6 / 1e9) = 480000 = 0x75300 instructions
        clk = o.next("clockto")   # clockto <ns> instr <n> stat <s>
        self.assertEqual(int(clk[3], 16), 0x75300,
                         "instr != floor(now_ns * 16e6 / 1e9): the advance is not a pure function "
                         "of virtual time")
        # the booted EPROM, released from reset, posts 0x000A; the live SOUNDIN read returns it.
        # ioctl lines in order: two SOUNDCTL writes (6906), SOUNDSTAT (6909), SOUNDIN (690a).
        o.next("ioctl")                 # 6906 hold
        o.next("ioctl")                 # 6906 release
        o.next("ioctl")                 # 6909 SOUNDSTAT
        soundin = o.next("ioctl")       # 690a SOUNDIN -> value (field 2) is the reply
        self.assertEqual(int(soundin[2], 16), 0x000A,
                         "the live board did not post the 0x000A reset reply the booted EPROM runs")

    @requires_sound_rom
    @requires_file(*TRACE)
    def test_live_clock_streams_the_handshake_and_pcm(self):
        """Driving the measured host-write stream through the REAL live path (dcs_ioctl ->
        dcs_advance_to, the board clocked by the trace's own virtual timestamps, capped just past the
        first handshake ~10.3 s) reproduces the handshake the running board posts -- the 0x000A reset
        reply, the first boot-block checksum, the 0x000C booted reply and the 0x0223 version reply --
        and streams PCM into the ring (real audio). This is the integration proof the game plays with
        sound. NB: exact 112/112 SOUNDIN reproduction under the pure virtual-time clock (vs the
        harness's run-until-reply drive) is the DEFERRED WITH-EPROM trace re-baseline, not asserted
        here; the authoritative byte-for-byte oracle is BoardReplayTest (run-until-reply), still 112/112."""
        rom, trace = sound_rom(), work_path(*TRACE)
        tcap = 10_500_000_000  # ns: past the 1st 0x55D4 version reply (~10.26 s); bounds the DSP work
        o = run_driver([f"loadbootrom {rom}", "activate", f"dcsclock {tcap:x} {trace}"], timeout=900)
        self.assertEqual(o.next("loadbootrom")[1], "ok")
        self.assertEqual(o.next("activate")[1], "1")
        s = o.next("dcsclock")   # soundin <matched> <total> <first_bad_line> <got> <want>
        k = o.next("dcsclock")   # key reset <g> <w> block <g> <w> booted <g> <w> version <g> <w>
        p = o.next("dcsclock")   # pcm produced <> dropped <> highwater <>
        reset = (int(k[3], 16), int(k[4], 16))
        block = (int(k[6], 16), int(k[7], 16))
        booted = (int(k[9], 16), int(k[10], 16))
        version = (int(k[12], 16), int(k[13], 16))
        self.assertEqual(reset, (RESET_REPLY, RESET_REPLY),
                         "the live clocked board did not post the 0x000A reset reply")
        self.assertEqual(block, (FIRST_BLOCK_SUM, FIRST_BLOCK_SUM),
                         "the first boot-block checksum the live board returned did not match MAME")
        self.assertEqual(booted, (BOOTED_REPLY, BOOTED_REPLY),
                         "0x002A did not yield the 0x000C program reply under the live clock")
        self.assertEqual(version, (VERSION_REPLY, VERSION_REPLY),
                         "0x55D4 did not yield the 0x0223 version reply under the live clock")
        self.assertGreater(int(p[3]), 0,
                           "the live clocked board streamed no PCM frames into the ring (no audio)")


# --- the --sound-rom option, on a synthetic carnevil (no game data) --------------------------

_SYN = {}


def _synthetic_carnevil():
    """A carnevil built WITHOUT WINDOW=1 on a synthetic GAME.EXE and disk (no game data), as
    test_boot's MainTest / test_window.synthetic_nowindow; (program, raw image)."""
    if "exe" in _SYN:
        return _SYN["exe"], _SYN["raw"]
    from carnevil_tools import functions, recomp
    charness._cc()
    d = tempfile.mkdtemp()
    _SYN["dir"] = d
    folder = os.path.join(d, "main")
    os.makedirs(os.path.join(folder, "disk"))
    image = test_boot.synthetic_exe(os.path.join(folder, "GAME.EXE"))
    analysis = functions.analyse(image, test_boot.ENTRY, (),
                                 [(test_boot.STUB, test_boot.STUB_END)])
    analysis = dataclasses.replace(analysis, exe_sha256=image.sha256)
    toml = os.path.join(folder, "f.functions.toml")
    gen = os.path.join(folder, "generated")
    functions.write_toml(analysis, toml)
    recomp.recompile(image, analysis, gen, functions_sha256=recomp.file_sha256(toml))
    prog = test_boot.build(gen, os.path.join(folder, "build"), functions_path=toml)
    raw = test_boot.synthetic_disk(os.path.join(folder, "disk", "carnevil.raw"),
                                   os.path.join(folder, "GAME.EXE"))
    _SYN["exe"], _SYN["raw"] = prog, raw
    return prog, raw


def tearDownModule():
    if "dir" in _SYN:
        shutil.rmtree(_SYN["dir"], ignore_errors=True)
        _SYN.clear()


class SoundRomOptionTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.program, cls.raw = _synthetic_carnevil()

    def test_sound_rom_missing_refuses(self):
        """carnevil --sound-rom <nonexistent> prints one line on stderr and exits 2 before any
        overlay or NVRAM file is created, like the disk-missing path."""
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, ignore_errors=True)
        overlay = os.path.join(d, "carnevil.overlay")
        nvram = os.path.join(d, "carnevil.nvram")
        missing = os.path.join(d, "no_such_sound.u95")
        res = subprocess.run([self.program, "--disk", self.raw, "--overlay", overlay,
                              "--nvram", nvram, "--sound-rom", missing, "--seconds", "1",
                              "--quiet"], capture_output=True, text=True, timeout=120)
        self.assertEqual(res.returncode, 2, res.stderr)
        self.assertEqual(len(res.stderr.splitlines()), 1, res.stderr)
        self.assertIn(missing, res.stderr)
        self.assertFalse(os.path.exists(overlay), "no overlay must be created before the refusal")
        self.assertFalse(os.path.exists(nvram), "no NVRAM must be created before the refusal")


if __name__ == "__main__":
    unittest.main()
