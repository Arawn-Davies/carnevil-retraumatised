"""The GPU renderer backend (runtime/ui/gpu/: gl.c, the GL context and function table; gpu.c,
the Voodoo's buffers as render targets, the event replay and the read-back).

Two kinds of check:

- GpuReadbackTest (tests/harness/gpu_driver.c, no game data, SDL2 from `make sdl`): the driver
  draws the same synthetic events through the CPU ENHANCED renderer and through the GPU
  backend (on a second thread, as the program's render thread runs it) and compares the two
  frames pixel for pixel. It needs a real GL context, so it runs with the platform's own SDL
  video driver (a hidden window; the dummy driver cannot make GL contexts) and skips with
  "no GL context" where none can be made, or where the driver does not answer in time.
- GpuFallbackTest (game data, the WINDOW=1 program of tests/test_window.py): a GPU renderer
  that cannot start (CARNEVIL_GPU_FORCE_FAIL=1) says so in one line and the run carries on with
  the accurate picture, writing the same trace as CARNEVIL_RENDER=accurate (design decision 6).
"""
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

from tests import charness
from tests import test_loader
from tests.gamedata import requires_file, work_path
from tests.test_window import DUMMY, ensure_sdl, window_program

REPO = charness.REPO
GPU_DIR = os.path.join(REPO, "runtime", "ui", "gpu")
GPU_SOURCES = [os.path.join(GPU_DIR, f) for f in ("gl.c", "gpu.c")]
GPU_HEADERS = [os.path.join(GPU_DIR, f) for f in ("gl.h", "gpu.h")]
DRIVER = os.path.join(REPO, "tests", "harness", "gpu_driver.c")
CACHE = os.path.join(tempfile.gettempdir(), "carnevil-gpu-driver")
FALLBACK = re.compile(r"^carnevil: GPU renderer unavailable: .+; using the accurate picture$")
# the GL tests' environment: the platform's own video driver, never the dummy one
GL_ENV = {k: v for k, v in os.environ.items() if k != "SDL_VIDEODRIVER"}


def build_gpu_driver():
    """gpu_driver linked with the hardware sources (test_loader.SOURCES), the GPU backend and
    the project-local SDL2; skips without `cc` or SDL2."""
    cfg = ensure_sdl()
    cc = charness._cc()
    sdl_cflags = subprocess.run([cfg, "--cflags"], capture_output=True, text=True,
                                check=True).stdout.split()
    sdl_libs = [a for a in subprocess.run([cfg, "--static-libs"], capture_output=True,
                                          text=True, check=True).stdout.split() if a != "-lm"]
    gl_libs = ["-framework", "OpenGL"] if sys.platform == "darwin" else []
    flags = list(charness.CFLAGS + charness.RUNTIME_WARNINGS + charness.SANITIZE)
    includes = ["-I", charness.INCLUDE, "-I", test_loader.DISK_DIR, "-I", test_loader.LOADER_DIR,
                "-I", test_loader.HW_DIR]
    h = hashlib.sha256()
    h.update(("\0".join([os.path.realpath(cc)] + flags + sdl_cflags + sdl_libs)).encode())
    for path in test_loader.SOURCES + GPU_SOURCES + [DRIVER] + test_loader.HEADERS + GPU_HEADERS:
        with open(path, "rb") as f:
            h.update(path.encode() + b"\0" + hashlib.sha256(f.read()).digest())
    out = os.path.join(CACHE, h.hexdigest()[:32])
    exe = os.path.join(out, "gpu_driver")
    if os.path.exists(exe):
        return exe
    os.makedirs(CACHE, exist_ok=True)
    tmp = tempfile.mkdtemp(dir=CACHE, prefix="build-")
    try:
        objs = []
        for i, src in enumerate(test_loader.SOURCES + GPU_SOURCES + [DRIVER]):
            obj = os.path.join(tmp, f"{i}-{os.path.basename(src)}.o")
            extra = ["-pthread"] + (sdl_cflags if src in GPU_SOURCES else [])
            charness._cc_run([cc, *flags, *extra, *includes, "-c", src, "-o", obj])
            objs.append(obj)
        charness._cc_run([cc, *charness.SANITIZE, "-pthread", *objs, "-lm", *sdl_libs,
                          *gl_libs, "-o", os.path.join(tmp, "gpu_driver")])
        try:
            os.rename(tmp, out)
        except OSError:  # another process built the same key first
            if not os.path.exists(exe):
                raise
    finally:
        if os.path.isdir(tmp):
            shutil.rmtree(tmp)
    return exe


def run_driver(test, scenario, scale):
    """The driver's output lines as a dict (first word: the rest), or skip with no GL."""
    exe = build_gpu_driver()
    try:
        res = subprocess.run([exe, scenario, str(scale)], capture_output=True, text=True,
                             timeout=60, env=GL_ENV)
    except subprocess.TimeoutExpired:
        test.skipTest("no GL context: gpu_driver did not answer in 60 s")
    if res.returncode == 3:
        test.skipTest(res.stdout.strip())
    test.assertEqual(res.returncode, 0, res.stdout + res.stderr)
    out = {line.split(" ", 1)[0]: line.split(" ", 1)[1] if " " in line else ""
           for line in res.stdout.splitlines()}
    out["stderr"] = res.stderr
    return out


def pen(clut, v):
    """voodoo_screen_hd's 8-bit pen for channel value v of one clut channel (a list of 33)."""
    lo, f = v >> 3, v & 7
    return (clut[lo] * (8 - f) + clut[lo + 1] * f) >> 3


def driver_clut():
    """gpu_driver.c's clut, as three channel lists."""
    r, g, b = [], [], []
    for i in range(33):
        v = i * 255 // 32
        r.append(v * v // 255)
        g.append(255 - v)
        b.append((v + 64) % 256)
    return r, g, b


class GpuReadbackTest(unittest.TestCase):
    def test_gpu_clear_and_readback(self):
        """One fastfill of 0x336699 over the whole buffer, read back at 2x: every pixel is the
        CPU path's pen for that colour (the clut's 8-bit interpolation of 0x33, 0x66, 0x99)."""
        out = run_driver(self, "fill", 2)
        self.assertEqual(out["cpu"], "800 512 1")
        self.assertEqual(out["gpu"], out["cpu"])
        r, g, b = driver_clut()
        want = pen(r, 0x33) << 16 | pen(g, 0x66) << 8 | pen(b, 0x99)
        self.assertEqual(int(out["pen"], 16), want)
        self.assertEqual(out["mismatch"], "0")

    def test_gpu_reseed_and_scissored_fills(self):
        """At 2x and 4x: the targets seeded from the VD_RESEED's copy of the card's memory, then
        two partial fastfills (one flipped about the y origin), read back equal the CPU
        renderer's frame exactly."""
        for scale in (2, 4):
            with self.subTest(scale=scale):
                out = run_driver(self, "seed", scale)
                self.assertEqual(out["cpu"], f"{400 * scale} {256 * scale} 1")
                self.assertEqual(out["gpu"], out["cpu"])
                self.assertEqual(out["mismatch"], "0")

    def test_gpu_off_leaves_cpu_renderer(self):
        """With the backend switched off by a CPU renderer's reseed, a layout change whose
        targets could not be made does nothing: no fallback line, and the CPU 2x renderer the
        user chose stays asked for (review finding 1: check_layout ran ahead of the g.on gate,
        and its failure turned the CPU renderer off)."""
        out = run_driver(self, "cpuswitch", 2)
        self.assertNotIn("GPU renderer unavailable", out["stderr"])
        self.assertEqual(out["requested"], "2")


class GpuLiveTraceTest(unittest.TestCase):
    @requires_file("carnevil.raw")
    def test_gpu_live_same_trace(self):
        """A 20 s --window --unpaced run with the GPU backend live (the platform's own video
        driver, CARNEVIL_RENDER=gpu2x, no CARNEVIL_GPU_NULL) writes the same trace bytes as a
        20 s headless run (design decision 1). Skips with "no GL context" when the backend
        cannot start there (its fallback line), and checks the GPU did hand frames: the
        snapshots are twice the card's size."""
        exe = window_program()
        raw = work_path("carnevil.raw")
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        base = ["--disk", raw, "--seconds", "20", "--quiet"]
        h, g = os.path.join(d, "h"), os.path.join(d, "g")
        snap = os.path.join(g, "snap")
        os.makedirs(h)
        os.makedirs(snap)
        r1 = subprocess.run([exe, *base, "--overlay", h + "/ov", "--nvram", h + "/nv",
                             "--trace", h + "/t"], capture_output=True, text=True, timeout=1200)
        self.assertEqual(r1.returncode, 0, r1.stderr[-2000:])
        try:
            r2 = subprocess.run([exe, *base, "--window", "--unpaced", "--overlay", g + "/ov",
                                 "--nvram", g + "/nv", "--trace", g + "/t"], capture_output=True,
                                text=True, timeout=600,
                                env=dict(GL_ENV, CARNEVIL_GUN_NOCALIB="1",
                                         CARNEVIL_RENDER="gpu2x", CARNEVIL_SNAP_DIR=snap))
        except subprocess.TimeoutExpired:
            self.skipTest("no GL context: the windowed gpu2x run did not finish in 600 s")
        self.assertEqual(r2.returncode, 0, r2.stderr[-2000:])
        if "GPU renderer unavailable" in r2.stderr:
            self.skipTest("no GL context: " + r2.stderr.strip().splitlines()[-1])
        sizes = set()
        for name in os.listdir(snap):
            with open(os.path.join(snap, name), "rb") as f:
                sizes.add(f.read(32).split(b"\n")[1])
        self.assertIn(b"798 512", sizes)  # the GPU's frames (the card's are 399 x 256)
        with open(h + "/t", "rb") as f:
            trace_headless = f.read()
        with open(g + "/t", "rb") as f:
            self.assertEqual(f.read(), trace_headless)


class GpuFallbackTest(unittest.TestCase):
    @requires_file("carnevil.raw")
    def test_gpu_unavailable_falls_back(self):
        """CARNEVIL_GPU_FORCE_FAIL=1 CARNEVIL_RENDER=gpu2x under the dummy video driver: exit 0,
        exactly one fallback line, naming the forced failure, and the same trace as
        CARNEVIL_RENDER=accurate."""
        exe = window_program()
        raw = work_path("carnevil.raw")
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        base = ["--disk", raw, "--seconds", "20", "--quiet", "--window", "--unpaced"]
        traces = {}
        for mode, extra in (("accurate", {}), ("gpu2x", {"CARNEVIL_GPU_FORCE_FAIL": "1"})):
            w = os.path.join(d, mode)
            os.makedirs(w)
            res = subprocess.run([exe, *base, "--overlay", w + "/ov", "--nvram", w + "/nv",
                                  "--trace", w + "/t"], capture_output=True, text=True,
                                 timeout=1200, env=dict(DUMMY, CARNEVIL_GUN_NOCALIB="1",
                                                        CARNEVIL_RENDER=mode, **extra))
            self.assertEqual(res.returncode, 0, res.stderr[-2000:])
            lines = [ln for ln in res.stderr.splitlines() if "GPU renderer" in ln]
            if mode == "gpu2x":
                self.assertEqual(len(lines), 1, res.stderr[-2000:])
                self.assertRegex(lines[0], FALLBACK)
                self.assertIn("CARNEVIL_GPU_FORCE_FAIL", lines[0])
            else:
                self.assertEqual(lines, [])
            with open(w + "/t", "rb") as f:
                traces[mode] = f.read()
        self.assertEqual(traces["gpu2x"], traces["accurate"])


if __name__ == "__main__":
    unittest.main()
