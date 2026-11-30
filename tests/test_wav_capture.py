"""--wav FILE: the headless capture of the live DCS board's PCM to a WAV (runtime/main/carnevil.c).

- WavRefusalTest: `--wav` without `--sound-rom` is one line and exit 2 (no board to capture); a plain
  run without --wav writes nothing and is untouched. Needs only `cc`/`make` (a synthetic GAME.EXE).
- WavHeaderTest: a short --sound-rom --wav run on the synthetic game writes a well-formed 16-bit
  stereo WAV at the board's rate whose RIFF/data sizes match the file. Needs the sound EPROM (BYO).
- WavCaptureTest: a real attract capture is non-empty, non-silent, with no ring drops. Needs the game
  disk, the EPROM and CARNEVIL_BIN (a built carnevil), and runs ~20 s; skips without them.
"""
import array
import os
import struct
import subprocess
import tempfile
import unittest

from tests import test_window
from tests.gamedata import sound_rom, work_path

RATE = 31250


def read_wav(path):
    """(rate, channels, bits, samples array('h')) after checking the header against the file."""
    with open(path, "rb") as f:
        raw = f.read()
    assert raw[0:4] == b"RIFF" and raw[8:16] == b"WAVEfmt ", raw[:16]
    riff, = struct.unpack("<I", raw[4:8])
    fmt, chans, rate, byte_rate, align, bits = struct.unpack("<HHIIHH", raw[20:36])
    assert raw[36:40] == b"data"
    data, = struct.unpack("<I", raw[40:44])
    assert fmt == 1 and byte_rate == rate * chans * bits // 8 and align == chans * bits // 8
    assert riff == len(raw) - 8 and data == len(raw) - 44, (riff, data, len(raw))
    s = array.array("h")
    s.frombytes(raw[44:])
    return rate, chans, bits, s


class WavRefusalTest(unittest.TestCase):
    def test_wav_needs_sound_rom(self):
        exe, raw = test_window.synthetic_nowindow()
        with tempfile.TemporaryDirectory() as d:
            wav = os.path.join(d, "x.wav")
            res = subprocess.run([exe, "--disk", raw, "--wav", wav, "--frames", "1"],
                                 capture_output=True, text=True, timeout=60)
            self.assertEqual(res.returncode, 2, res.stderr)
            self.assertIn("--wav needs --sound-rom", res.stderr)
            self.assertEqual(len(res.stderr.strip().splitlines()), 1, res.stderr)
            self.assertFalse(os.path.exists(wav))


@unittest.skipUnless(sound_rom(), "sound102.u95 not found (BYO: set CARNEVIL_WORK)")
class WavHeaderTest(unittest.TestCase):
    def test_header_and_frames(self):
        exe, raw = test_window.synthetic_nowindow()
        with tempfile.TemporaryDirectory() as d:
            wav = os.path.join(d, "x.wav")
            res = subprocess.run([exe, "--disk", raw, "--sound-rom", sound_rom(), "--wav", wav,
                                  "--seconds", "1", "--quiet"],
                                 capture_output=True, text=True, timeout=120)
            self.assertEqual(res.returncode, 0, res.stderr)
            rate, chans, bits, samples = read_wav(wav)
            # the synthetic game never starts the board's stream, so the file may hold no frames
            # and the rate is then only the board's instantaneous (boot-time) timer value
            self.assertEqual((chans, bits), (2, 16))
            self.assertGreater(rate, 0)
            self.assertEqual(len(samples) % 2, 0)


@unittest.skipUnless(os.environ.get("CARNEVIL_BIN") and work_path("carnevil.raw") and sound_rom(),
                     "needs CARNEVIL_BIN (a built carnevil), carnevil.raw and sound102.u95")
class WavCaptureTest(unittest.TestCase):
    def test_attract_capture_not_silent(self):
        with tempfile.TemporaryDirectory() as d:
            wav = os.path.join(d, "a.wav")
            res = subprocess.run([os.environ["CARNEVIL_BIN"], "--disk", work_path("carnevil.raw"),
                                  "--sound-rom", sound_rom(), "--wav", wav, "--seconds", "20"],
                                 capture_output=True, text=True, timeout=600)
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertIn(" 0 dropped", res.stderr)
            rate, chans, bits, s = read_wav(wav)
            self.assertEqual((rate, chans, bits), (RATE, 2, 16))
            self.assertGreater(len(s) // 2, 15 * RATE)
            self.assertGreater(max(abs(x) for x in s), 100)
            self.assertGreater(len(set(s)), 50)


# MAME 0.276's raw DCS output (-samplerate 31250 -volume 0 -wavwrite, fresh NVRAM, -nodrc) over
# the 20 s of attract audio that the port's --wav file opens with (MAME's wav from 9.9017 s on,
# measured 2026-11-30; the two streams agree there to within 1 LSB).
MAME_ATTRACT_PEAK = 5422
MAME_ATTRACT_RMS = 386.2


@unittest.skipUnless(os.environ.get("CARNEVIL_BIN") and work_path("carnevil.raw") and sound_rom(),
                     "needs CARNEVIL_BIN (a built carnevil), carnevil.raw and sound102.u95")
class WavLevelTest(unittest.TestCase):
    """The attract audio is as loud as MAME's. The level is OSYS's master volume, which the game
    sets with SOUNDOUT 0x55AA 0xC837 only once main_init_sound has loaded the banks; when sound
    init failed ("DCS2 OBAD") OSYS kept its power-up volume and the output was ~6.3x quieter
    (peak 858, RMS 64 over this window)."""

    def test_attract_level_matches_mame(self):
        with tempfile.TemporaryDirectory() as d:
            wav = os.path.join(d, "a.wav")
            res = subprocess.run([os.environ["CARNEVIL_BIN"], "--disk", work_path("carnevil.raw"),
                                  "--sound-rom", sound_rom(), "--wav", wav, "--seconds", "22",
                                  "--overlay", os.path.join(d, "o"), "--nvram", os.path.join(d, "n")],
                                 capture_output=True, text=True, timeout=600)
            self.assertEqual(res.returncode, 0, res.stderr)
            console = res.stdout + res.stderr  # the game's own console lines are on stdout
            self.assertIn("main_init_sound(): done", console)
            self.assertNotIn("ERROR initializing sound system", console)
            rate, chans, bits, s = read_wav(wav)
            self.assertEqual((rate, chans, bits), (RATE, 2, 16))
            w = s[:20 * RATE * 2]
            self.assertEqual(len(w), 20 * RATE * 2)
            peak = max(abs(x) for x in w)
            rms = (sum(x * x for x in w) / len(w)) ** 0.5
            self.assertAlmostEqual(peak / MAME_ATTRACT_PEAK, 1.0, delta=0.05, msg=(peak, rms))
            self.assertAlmostEqual(rms / MAME_ATTRACT_RMS, 1.0, delta=0.05, msg=(peak, rms))


if __name__ == "__main__":
    unittest.main()
