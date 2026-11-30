"""The DCS audio output stage (M5 Tasks 1 and 8): runtime/ui/audio.c (SDL2) and window_none.c's
no-op audio_* stubs (ui.h), and the SPORT1 -> ring-buffer -> audio_push output path (runtime/hw/dcs.c).
Driven through tests/harness/audio_driver.c and tests/harness/dcs_driver.c; neither needs game data.

Task 1 (the SDL output seam):
- NoSdlTest (test_audio_optional_without_sdl): linked with window_none.c, audio_open returns -1
  naming the build without a window, and audio_push / audio_close are safe no-ops, so the caller
  runs silent. Needs only `cc`.
- SdlAudioTest (test_audio_open_push_close): linked with audio.c and the SDL2 `make sdl` builds,
  under SDL_AUDIODRIVER=dummy (no sound device). audio_open(31250, 2) opens, a push of 1024 stereo
  frames returns, audio_close tears down; a bad rate or channel count is -1. Skips where SDL2
  cannot be built (tests/test_window.py ensure_sdl).

Task 8 (the board's SPORT1 -> ring -> audio_push path), driven through dcs_driver.c (dcs.c + the
ADSP-2115 core), no game data:
- RingTest: test_ring_no_overrun (a full ring caps at DCS_PCM_RING_CAP and counts the drops, no
  corruption; draining recovers the kept frames in order), test_ring_roundtrip (a ramp pushed
  through the SPORT handler drains back in order, interleaved stereo intact), test_ring_nonblocking
  (a producer thread fills while a consumer thread drains; never blocks, no reordering, accurate
  accounting, the high-water mark reported).
- SportStereoTest (test_sport_produces_stereo): a synthetic DSP program that ARMS the SPORT1
  autobuffer (the real OSYS model) yields a known stereo tone in the ring at ~31250 Hz as the
  clocked reg-timer auto-streams the buffer (frame count over virtual time within tolerance).
"""
import hashlib
import os
import shlex
import shutil
import subprocess
import tempfile
import unittest

from tests import charness
from tests import test_window
from tests.test_adsp import op_jump, op_tx1, R as ADSP_R

DRIVER = os.path.join(charness.REPO, "tests", "harness", "audio_driver.c")
UI = os.path.join(charness.REPO, "runtime", "ui")
FLAGS = ("-std=c11", "-O2", "-Wall", "-Wextra", "-Werror")
_BUILT = {}

# --- the board driver (dcs.c + the ADSP-2115 core + dcs_driver.c), threaded for the ring tests ----
HW = os.path.join(charness.REPO, "runtime", "hw")
DCS_DRIVER = os.path.join(charness.REPO, "tests", "harness", "dcs_driver.c")
DCS_CACHE = os.path.join(tempfile.gettempdir(), "carnevil-dcs-audio-driver")


def build_dcs_driver():
    """Compile dcs.c + adsp2115.c + dcs_driver.c (threaded) once; return the binary path."""
    cc = charness._cc()
    flags = list(charness.CFLAGS + charness.RUNTIME_WARNINGS + charness.SANITIZE)
    flags += ["-DDCS_DRIVER_THREADS", "-pthread"]
    srcs = [os.path.join(HW, "dcs.c"), os.path.join(HW, "adsp2115.c"), DCS_DRIVER]
    h = hashlib.sha256()
    st = os.stat(os.path.realpath(cc))
    h.update(f"{os.path.realpath(cc)}\0{st.st_size}\0{st.st_mtime_ns}\0".encode())
    h.update("\0".join(flags).encode())
    for path in srcs + [os.path.join(HW, "hw.h"), os.path.join(HW, "adsp2115.h"),
                        os.path.join(HW, "adsp2115_ops.h"),
                        os.path.join(charness.INCLUDE, "machine.h"),
                        os.path.join(charness.INCLUDE, "recomp.h")]:
        with open(path, "rb") as f:
            h.update(path.encode() + b"\0" + hashlib.sha256(f.read()).digest())
    out = os.path.join(DCS_CACHE, h.hexdigest()[:32])
    exe = os.path.join(out, "dcs_driver")
    if os.path.exists(exe):
        return exe
    os.makedirs(DCS_CACHE, exist_ok=True)
    tmp = tempfile.mkdtemp(dir=DCS_CACHE, prefix="build-")
    try:
        charness._cc_run([cc, *flags, "-I", HW, "-I", charness.INCLUDE, "-I", os.path.dirname(DCS_DRIVER),
                          *srcs, "-o", os.path.join(tmp, "dcs_driver")])
        try:
            os.rename(tmp, out)
        except OSError:
            if not os.path.exists(exe):
                raise
    finally:
        if os.path.isdir(tmp):
            shutil.rmtree(tmp)
    return exe


def dcs_drive(commands):
    exe = build_dcs_driver()
    res = subprocess.run([exe], input="\n".join(commands) + "\n", capture_output=True,
                         text=True, timeout=120)
    if res.returncode != 0:
        raise AssertionError(f"dcs_driver exited {res.returncode}: {res.stderr}")
    return res.stdout.splitlines()


def _one(lines, prefix):
    """The single line with `prefix`, split into fields."""
    hits = [ln.split() for ln in lines if ln.split() and ln.split()[0] == prefix]
    assert len(hits) == 1, f"expected one {prefix!r} line, got {len(hits)}: {lines}"
    return hits[0]


def _frames(lines):
    """The (l, r) stereo frames from the 'pcm <l> <r>' lines, in order (16-bit unsigned)."""
    return [(int(p[1], 16), int(p[2], 16)) for p in (ln.split() for ln in lines)
            if p and p[0] == "pcm"]


def build(name, sources, extra=(), libs=()):
    """Compile DRIVER with `sources` into a temp dir (kept for the process); the binary path."""
    if name in _BUILT:
        return _BUILT[name]
    cc = charness._cc()
    d = tempfile.mkdtemp(prefix="carnevil-audio-")
    exe = os.path.join(d, name)
    charness._cc_run([cc, *FLAGS, *extra, "-I", UI, DRIVER, *sources, *libs, "-o", exe])
    _BUILT[name] = exe
    return exe


def run(exe, *args, env=None):
    res = subprocess.run([exe, *args], capture_output=True, text=True, timeout=60, env=env)
    return res.returncode, res.stdout.splitlines(), res.stderr


class NoSdlTest(unittest.TestCase):
    def test_audio_optional_without_sdl(self):
        exe = build("audio_none", [os.path.join(UI, "window_none.c")])
        rc, out, err = run(exe, "open", "31250", "2", "push", "1024", "pushnull", "close")
        self.assertEqual(rc, 0, err)
        self.assertEqual(len(out), 4, out)
        self.assertTrue(out[0].startswith("open -1 "), out)
        self.assertIn("built without a window", out[0])
        self.assertEqual(out[1:], ["pushed", "pushed", "closed"])


class SdlAudioTest(unittest.TestCase):
    ENV = dict(os.environ, SDL_AUDIODRIVER="dummy", SDL_VIDEODRIVER="dummy")

    @classmethod
    def setUpClass(cls):
        cfg = test_window.ensure_sdl()
        cflags = subprocess.run([cfg, "--cflags"], capture_output=True, text=True,
                                check=True).stdout
        libs = subprocess.run([cfg, "--static-libs"], capture_output=True, text=True,
                              check=True).stdout
        cls.exe = build("audio_sdl", [os.path.join(UI, "audio.c")],
                        extra=("-DHAVE_WINDOW", *shlex.split(cflags)), libs=shlex.split(libs))

    def test_audio_open_push_close(self):
        rc, out, err = run(self.exe, "open", "31250", "2", "push", "1024", "pushnull", "close",
                           env=self.ENV)
        self.assertEqual(rc, 0, err)
        self.assertEqual(out, ["open 0", "pushed", "pushed", "closed"])
        # push after close, and a second close, are safe
        rc, out, err = run(self.exe, "open", "31250", "2", "close", "push", "64", "close",
                           env=self.ENV)
        self.assertEqual(rc, 0, err)
        self.assertEqual(out, ["open 0", "closed", "pushed", "closed"])

    def test_audio_bad_args(self):
        for rate, ch in (("0", "2"), ("-1", "2"), ("31250", "0"), ("31250", "-3")):
            rc, out, err = run(self.exe, "open", rate, ch, "push", "128", "close", env=self.ENV)
            self.assertEqual(rc, 0, err)
            self.assertTrue(out[0].startswith("open -1 audio: bad rate"), out)
            self.assertEqual(out[1:], ["pushed", "closed"])


class RingTest(unittest.TestCase):
    """The lock-free SPORT1 -> PCM ring (runtime/hw/dcs.c), driven through dcs_driver.c."""

    def _cap(self):
        return int(_one(dcs_drive(["pcmcap"]), "pcmcap")[1], 16)

    def test_ring_no_overrun(self):
        cap = self._cap()
        extra = 5
        # push cap+extra frames (2 words each) through the SPORT handler with no drain
        lines = dcs_drive(["reset", "pcmreset", f"sportramp {2 * (cap + extra):x}", "pcmstats"])
        p, d, hw = (int(v, 16) for v in _one(lines, "pcmstats")[1:])
        self.assertEqual(p, cap, "accepted exactly the capacity")
        self.assertEqual(d, extra, "counted every frame past capacity as a drop")
        self.assertEqual(hw, cap, "high-water reached the capacity, never beyond")
        # draining recovers the kept frames (the first `cap`), in order, interleaved intact
        lines = dcs_drive(["reset", "pcmreset", f"sportramp {2 * (cap + extra):x}",
                           f"pcmdrain {cap + 100:x}", "pcmstats"])
        frames = _frames(lines)
        self.assertEqual(len(frames), cap, "drained exactly the kept frames")
        self.assertEqual(frames[:4], [(0, 1), (2, 3), (4, 5), (6, 7)], "kept frames from the start")
        self.assertTrue(all(frames[j] == ((2 * j) & 0xffff, (2 * j + 1) & 0xffff)
                            for j in range(len(frames))), "ramp order, L/R interleave intact")

    def test_ring_full_hook_drains_instead_of_dropping(self):
        # a consumer on the producer's thread (a --wav run's capture) drains a full ring on the
        # spot: three times the capacity pushed with no other drain, none dropped, all in order
        cap = self._cap()
        m = 3 * cap
        lines = dcs_drive(["reset", "pcmreset", "pcmfullhook", f"sportramp {2 * m:x}",
                           "pcmstats", "pcmsink"])
        p, d, hw = (int(v, 16) for v in _one(lines, "pcmstats")[1:])
        self.assertEqual((p, d), (m, 0), "every frame accepted, none dropped")
        self.assertEqual(hw, cap, "the ring filled before the hook drained it")
        frames, ordered = _one(lines, "pcmsink")[1:]
        self.assertEqual((int(frames, 16), int(ordered)), (m, 1), "all drained, ramp order kept")

    def test_ring_roundtrip(self):
        m = 300  # frames, well under capacity
        lines = dcs_drive(["reset", "pcmreset", f"sportramp {2 * m:x}", f"pcmdrain {m + 50:x}",
                           "pcmstats"])
        frames = _frames(lines)
        self.assertEqual(frames, [(2 * j, 2 * j + 1) for j in range(m)],
                         "the ramp drained back in order, stereo interleave intact")
        p, d, hw = (int(v, 16) for v in _one(lines, "pcmstats")[1:])
        self.assertEqual((p, d), (m, 0), "all accepted, none dropped")

    def test_ring_nonblocking(self):
        cap = self._cap()
        n = 0x5000  # 20480 frames: > capacity (so the ring is stressed), < 0x8000 (no 16-bit wrap)
        collected, ordered, produced, dropped, hw = (
            int(v, 16) if i != 1 else int(v)
            for i, v in enumerate(_one(dcs_drive([f"pcmconcurrent {n:x}"]), "pcmconcurrent")[1:]))
        # the producer thread never blocked: every frame it pushed was either accepted or dropped
        self.assertEqual(produced + dropped, n, "accurate accounting across the two threads")
        # the consumer thread drained everything accepted, in order (no reordering, no corruption)
        self.assertEqual(collected, produced, "consumer drained exactly the accepted frames")
        self.assertEqual(ordered, 1, "ordering preserved (strictly increasing ramp, R == L+1)")
        self.assertGreater(hw, 0, "a high-water mark was reported")
        self.assertLessEqual(hw, cap, "the fill never exceeded the capacity")


class SportStereoTest(unittest.TestCase):
    """A synthetic DSP program that ARMS the SPORT1 autobuffer (the real OSYS model) produces a known
    stereo tone in the ring at ~31250 Hz: the clocked reg-timer auto-streams the buffer with no
    per-word TX (frame count over virtual time within tolerance)."""

    ADSP_CLOCK_HZ = 16_000_000
    NOMINAL_HZ = 31250

    def test_sport_produces_stereo(self):
        base, tone = 0x3820, [0x1111, 0x2222, 0x3333, 0x4444]
        autobuf = 0x0002 | (2 << 9) | (2 << 7)   # enable | ireg=2 (I2/L2) | mreg bits -> M2
        # the autobuffer model: a single TX1 write arms the SPORT1 stream; the board computes its
        # half-buffer period and arms the core's clocked reg-timer, which auto-streams the buffer
        # into the ring. L2=4 words (2 stereo frames), incs=1, channels=2 -> period =
        # 512*4/(2*2*1) = 512 cycles, one frame per fire -> 31250 stereo frames/s. The DSP then just
        # spins while the hardware streams (it does NOT transmit per word).
        prog = {0x00: op_tx1(),           # arm the SPORT1 autobuffer
                0x01: op_jump(0x01)}      # spin while the reg-timer auto-transmits
        cmds = ["reset",
                f"set {ADSP_R['I2']:x} {base:x}", f"set {ADSP_R['L2']:x} 4",
                f"set {ADSP_R['M2']:x} 1",
                f"wdm 3fef {autobuf:x}", "wdm 3fff 800"]     # S1_AUTOBUF enable, SYSCONTROL SPORT1 on
        for k, v in enumerate(tone):
            cmds.append(f"wdm {base + k:x} {v:x}")
        for addr, opc in prog.items():
            cmds.append(f"wpm {addr:x} {opc:x}")
        cycles = 0x20000  # 131072 cycles ~= 8.2 ms of virtual time; ~256 stereo frames at 31250 Hz
        cmds += ["pcmreset", f"runq {cycles:x} 80", "pcmrate", "pcmstats", "pcmdrain 8"]
        lines = dcs_drive(cmds)

        # CarnEvil uses the external SPORT clock, so the reported rate is the nominal 31250 Hz (the
        # internal-timer factor is unconfigured here, and dcs_pcm_rate falls back to the external rate)
        self.assertEqual(int(_one(lines, "pcmrate")[1], 16), self.NOMINAL_HZ)
        produced = int(_one(lines, "pcmstats")[1], 16)
        self.assertGreater(produced, 0, "the clocked autobuffer drove stereo frames into the ring")
        # frame count over virtual time (executed cycles / the 16 MHz ADSP clock) ~= 31250 Hz
        executed = int(_one(lines, "ranq")[1], 16)
        measured = produced * self.ADSP_CLOCK_HZ / executed
        self.assertAlmostEqual(measured, self.NOMINAL_HZ, delta=0.05 * self.NOMINAL_HZ,
                               msg=f"{measured:.0f} Hz over {executed} cycles, want ~{self.NOMINAL_HZ}")
        # a known stereo tone: the autobuffer's 4-word ramp pairs into two repeating frames
        frames = _frames(lines)
        self.assertEqual(frames[:4], [(0x1111, 0x2222), (0x3333, 0x4444),
                                      (0x1111, 0x2222), (0x3333, 0x4444)], "the known tone, stereo")


if __name__ == "__main__":
    unittest.main()
