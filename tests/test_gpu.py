"""The GPU renderer backend (runtime/ui/gpu/: gl.c, the GL context and function table; gpu.c,
the Voodoo's buffers as render targets, the event replay and the read-back).

The checks:

- GpuReadbackTest (tests/harness/gpu_driver.c, no game data, SDL2 from `make sdl`): the driver
  draws the same synthetic events through the CPU ENHANCED renderer and through the GPU
  backend (on a second thread, as the program's render thread runs it) and compares the two
  frames pixel for pixel. It needs a real GL context, so it runs with the platform's own SDL
  video driver (a hidden window; the dummy driver cannot make GL contexts) and skips with
  "no GL context" where none can be made, or where the driver does not answer in time; under
  CARNEVIL_REQUIRE_GL=1 (the Linux CI job) every such skip is a failure instead. Its forcefail
  scenario checks the fallback line with no GL context at all.
- GpuTextureTest (the same driver, its tex* scenarios): the texture cache's GL textures, read
  back, against the card's own texel samples (tmu_texel), and its invalidation and LRU bound.
- GpuTriangleTest (the same driver, its tris and texdraw scenarios): triangles through the
  uber-shader (shaders.c) against the CPU renderer's, sample by sample, and a texture rewritten
  between two draws of one batch.
- GpuBlendDepthTest (the same driver, its blend, depth and lfb scenarios): blending, the depth
  test, the depth and alpha writes (the aux target read back), clipping and the write masks as
  stacks of triangles against the CPU renderer's, and the LFB writes pixel for pixel, with the
  destination read both ways the backend has (texture barrier, copy). CARNEVIL_GPU_HEAVY_TESTS=0
  skips it (the macOS CI job: about 210 s on Apple's software renderer; Linux CI runs it), and
  the sprites and upscaled-tris tests of GpuTextureFilterTest and GpuTextureUpscaleTest.
- GpuTextureFilterTest (the same driver, tris and its sprites scenario, under
  CARNEVIL_TEXTURE_FILTER=smooth and authentic): the smooth texture filter's key-aware bilinear
  on point-sampled textures, GPU against CPU, chroma-keyed, alpha-tested and blended edges.
  Every other test here runs the authentic filter (gpu_driver's default; GL_ENV pins it for the
  program's runs). TextureFilterTraceTest (game data): smooth leaves the trace a headless run's.
- GpuLfbMovieTest (game data): the attract movie's raw LFB frame at 30 s, GPU 2x against CPU
  2x, byte for byte above the coin line.
- GpuCompareToolTest (no game data): tools/gpu_compare.py's scores and exit status on
  hand-made snapshot folders.
- GpuFrameTest (game data, GL): whole frames, GPU against the CPU ENHANCED renderer: the first
  frame after a 2x -> 4x switch (CARNEVIL_RENDER_SCRIPT) reseeded, and 60 s of attract at 2x
  within the frame thresholds (tools/gpu_compare.py).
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
from tests.test_window import DUMMY, REQUIRE_GL, ensure_sdl, no_gl, window_program

REPO = charness.REPO
GPU_DIR = os.path.join(REPO, "runtime", "ui", "gpu")
GPU_SOURCES = [os.path.join(GPU_DIR, f) for f in ("gl.c", "gpu.c", "texcache.c", "shaders.c")]
GPU_HEADERS = [os.path.join(GPU_DIR, f) for f in ("gl.h", "gpu.h", "texcache.h", "shaders.h")]
DRIVER = os.path.join(REPO, "tests", "harness", "gpu_driver.c")
CACHE = os.path.join(tempfile.gettempdir(), "carnevil-gpu-driver")
FALLBACK = re.compile(r"^carnevil: GPU renderer unavailable: .+; using the accurate picture$")
# the GL tests' environment: the platform's own video driver, never the dummy one
# and the program's window made hidden (CARNEVIL_WINDOW_HIDDEN=1, window.c), so no test run
# shows a window on the user's screen
# (CARNEVIL_TEXTURE_FILTER=authentic: the equivalence tests compare the renderers on the card's
# own sampling; GpuTextureFilterTest sets smooth where it means to; the texture and backdrop
# upscales off likewise, GpuTextureUpscaleTest turning the texture one on)
GL_ENV = dict({k: v for k, v in os.environ.items() if k != "SDL_VIDEODRIVER"},
              CARNEVIL_WINDOW_HIDDEN="1", CARNEVIL_TEXTURE_FILTER="authentic",
              CARNEVIL_TEXTURE_UPSCALE="off", CARNEVIL_BACKDROP_UPSCALE="off")
SMOOTH = {"CARNEVIL_TEXTURE_FILTER": "smooth"}
SHOWN = "CARNEVIL_WINDOW_HIDDEN: the window was shown"  # window.c's line if hidden ever broke
_GL_NAMED = []  # the GL implementation has been written to stderr this run (run_driver)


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


def run_driver(test, scenario, scale, env=None):
    """The driver's output lines as a dict (first word: the rest), or skip with no GL. env:
    variables added to the GL tests' environment. Under CARNEVIL_REQUIRE_GL=1 (test_window's
    no_gl) every "no GL context" fails instead, as does a driver that cannot be built."""
    try:
        exe = build_gpu_driver()
    except unittest.SkipTest as e:
        if REQUIRE_GL:
            test.fail(f"CARNEVIL_REQUIRE_GL=1, but gpu_driver could not be built: {e}")
        raise
    try:
        res = subprocess.run([exe, scenario, str(scale)], capture_output=True, text=True,
                             timeout=120,
                             env=dict(GL_ENV, **(env or {}), CARNEVIL_WINDOW_HIDDEN="1"))
    except subprocess.TimeoutExpired:
        no_gl(test, "no GL context: gpu_driver did not answer in 120 s")
    if res.returncode == 3:
        no_gl(test, res.stdout.strip())
    test.assertEqual(res.returncode, 0, res.stdout + res.stderr)
    out = {line.split(" ", 1)[0]: line.split(" ", 1)[1] if " " in line else ""
           for line in res.stdout.splitlines()}
    out["stderr"] = res.stderr
    out["stdout"] = res.stdout
    if "renderer" in out and not _GL_NAMED:  # once a run, so CI logs name the GL
        _GL_NAMED.append(1)
        sys.stderr.write(f"\ngpu_driver GL: GL_RENDERER {out['renderer']!r}, GL_VERSION "
                         f"{out.get('glversion', '?')!r}, quadlod {out.get('quadlod', '?')}\n")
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

    def test_gpu_shown_buffer_through_clut(self):
        """At 2x and 4x: the card's memory a pattern, fills into buffer 0, then a new clut
        latched (VD_CLUT), a swap and a frame showing buffer 1: the GPU frame is buffer 1's
        through the new clut, equal to the CPU renderer's exactly (and not buffer 0's)."""
        for scale in (2, 4):
            with self.subTest(scale=scale):
                out = run_driver(self, "swap", scale)
                self.assertEqual(out["cpu"], f"{400 * scale} {256 * scale} 1")
                self.assertEqual(out["gpu"], out["cpu"])
                self.assertEqual(out["mismatch"], "0")
                self.assertGreater(int(out["front"]), 1000)  # buffer 0 would differ

    def test_reseed_same_targets_new_staging(self):
        """A reseed from 4x at a row pitch of 256 to 2x at 512 (gpu_driver's restage): the same
        1024 x 512 targets, but four times the 1x raw LFB staging. The staging is made again for
        the new pitch and rows (final review, T6 minor 2: it was kept with the targets, and the
        next raw LFB write past its end was a heap overflow on the render thread), and raw
        writes past the old staging's end read back equal to the CPU renderer's exactly."""
        out = run_driver(self, "restage", 4)  # opened at 4x: trial targets of another size
        pitch, rows, lpitch, lrows = map(int, out["staging"].split())
        self.assertEqual((lpitch, lrows), (512, 256))
        self.assertEqual((pitch, rows), (lpitch, lrows), "the staging is not the layout's")
        self.assertEqual(out["cpu"], "800 512 1")
        self.assertEqual(out["gpu"], out["cpu"])
        self.assertEqual(out["mismatch"], "0")

    def test_force_fail_says_one_line(self):
        """Review Focus 2 without game data (final review, Important 2): CARNEVIL_GPU_FORCE_FAIL=1
        fails gpu_open before any GL call, so this runs with no GL context at all, and its reason
        comes out in exactly one fallback line naming it; CARNEVIL_GPU_FORCE_FAIL=late (GL
        needed) opens, then the render thread gives up at its first batch: exactly one line
        naming it, gpu_failed set, the accurate picture asked for, and the next batch silent."""
        out = run_driver(self, "forcefail", 2, {"CARNEVIL_GPU_FORCE_FAIL": "1"})
        lines = [ln for ln in out["stderr"].splitlines() if "GPU renderer" in ln]
        self.assertEqual(out["open"], "-1")
        self.assertEqual(len(lines), 1, out["stderr"])
        self.assertRegex(lines[0], FALLBACK)
        self.assertIn("CARNEVIL_GPU_FORCE_FAIL=1", lines[0])
        out = run_driver(self, "forcefail", 2, {"CARNEVIL_GPU_FORCE_FAIL": "late"})
        lines = [ln for ln in out["stderr"].splitlines() if "GPU renderer" in ln]
        if out["open"] != "0":
            no_gl(self, "no GL context: " + (lines[0] if lines else out["stderr"]))
        self.assertEqual(len(lines), 1, out["stderr"])
        self.assertRegex(lines[0], FALLBACK)
        self.assertIn("CARNEVIL_GPU_FORCE_FAIL=late", lines[0])
        self.assertEqual(out["failed"], "1")
        self.assertEqual(out["requested"], "0")

    def test_gpu_off_leaves_cpu_renderer(self):
        """With the backend switched off by a CPU renderer's reseed, a layout change whose
        targets could not be made does nothing: no fallback line, and the CPU 2x renderer the
        user chose stays asked for (review finding 1: check_layout ran ahead of the g.on gate,
        and its failure turned the CPU renderer off)."""
        out = run_driver(self, "cpuswitch", 2)
        self.assertNotIn("GPU renderer unavailable", out["stderr"])
        self.assertEqual(out["requested"], "2")


def census_formats():
    """The texture formats (textureMode bits 8 to 11) of the attract-mode triangles, from the
    feature census's textureMode lines (`mode triangle 0xC0 VALUE N`, tmu_census's modes)."""
    formats = set()
    with open(work_path("mame", "m3-facts", "feature-census.txt"), encoding="ascii") as f:
        for line in f:
            w = line.split()
            if w[:3] == ["mode", "triangle", "0xC0"]:
                formats.add(int(w[3], 16) >> 8 & 0xF)
    return sorted(formats)


class GpuTextureTest(unittest.TestCase):
    """The texture cache (runtime/ui/gpu/texcache.c) through gpu_driver's tex* scenarios: the
    textures it builds from the backend's own copy of texture memory (VD_RESEED, VD_TEX_WRITE),
    read back level by level with glGetTexImage, against the card's own point samples."""

    @requires_file("mame", "m3-facts", "feature-census.txt")
    def test_texture_decode_matches_tmu(self):
        """For each texture format of the attract census: a 256 x 256 texture with all nine mip
        levels, written half before the reseed (seeded from its copy) and half after (as
        VD_TEX_WRITE events), cached as one GL texture; every texel of every level equals
        tmu_texel's point sample at that texel's centre with the LOD held at the level."""
        formats = census_formats()
        self.assertTrue(formats)
        for fmt in formats:
            with self.subTest(format=fmt):
                out = run_driver(self, f"texdecode{fmt}", 1)
                for lod in range(9):
                    size = 256 >> lod
                    self.assertEqual(out[f"level{lod}"], f"{size} {size} 0 0",
                                     f"format {fmt} level {lod}: W H mismatch unknown")
                self.assertEqual(out["builds"], "1")

    def test_texture_decode_table_formats(self):
        """test_texture_decode_matches_tmu for the formats that read a table, which the attract
        census does not have (final review, T4 minor 2): format 1 (8-bit YIQ through NCC table
        0) and format 5 (8-bit palette), with random tables written through the card's own
        register writes; every texel of every level equals tmu_texel's point sample."""
        for fmt in (1, 5):
            with self.subTest(format=fmt):
                out = run_driver(self, f"texdecode{fmt}", 1)
                for lod in range(9):
                    size = 256 >> lod
                    self.assertEqual(out[f"level{lod}"], f"{size} {size} 0 0",
                                     f"format {fmt} level {lod}: W H mismatch unknown")
                self.assertEqual(out["builds"], "1")

    def test_texture_table_change_invalidates(self):
        """A palette (format 5) or NCC table 0 (format 1) texture cached for a draw, then the
        table it reads changed with the texture's memory and base left as they were: the next
        get rebuilds it, and its texels are the card's samples through the new table, not the
        old (Review Focus 1's table path, final review, T4 minor 2). Then a change to only the
        tables it does not read rebuilds nothing."""
        n = 256 * 256
        for scenario in ("texpalette", "texncc"):
            with self.subTest(scenario=scenario):
                out = run_driver(self, scenario, 1)
                self.assertEqual(out["phase1"].split()[:2], ["1", "0"])
                b2, new2, old2 = out["phase2"].split()
                self.assertEqual((b2, new2), ("2", "0"))
                self.assertGreater(int(old2), n // 2)  # the old table's texels differ
                self.assertEqual(out["phase3"].split(), ["2", "0", "0"])

    def test_texture_rewrite_invalidates(self):
        """A texture cached for a draw, then new texels written into its range (VD_TEX_WRITE
        events in the next frame's batch), then the same draw's state again: the cache rebuilds
        it, and its texels are the card's point samples after the rewrite, not before. A write
        outside the texture's range rebuilds nothing."""
        out = run_driver(self, "texrewrite", 1)
        # phase: builds, mismatches against the samples after this phase's writes, and
        # against the samples of the phase before
        n = 256 * 256
        self.assertEqual(out["phase1"].split()[:2], ["1", "0"])
        b2, new2, old2 = out["phase2"].split()
        self.assertEqual((b2, new2), ("2", "0"))
        self.assertGreater(int(old2), n // 2)  # the stale texture would differ almost everywhere
        self.assertEqual(out["phase3"].split()[:2], ["2", "0"])

    def test_texture_rewrite_after_generation_wrap(self):
        """As test_texture_rewrite_invalidates, with the cache's generation moved 3 * 2^31
        writes on (gpu_texture_age) between the texture's build and the rewrite of its memory:
        a generation past 2^32 (a 32-bit count would have wrapped to 2^31 past the entry's,
        and a signed comparison then calls every newer write older) must still rebuild it
        (review finding, fix round 1)."""
        out = run_driver(self, "texage", 1)
        self.assertEqual(out["phase1"].split()[:2], ["1", "0"])
        b2, new2, old2 = out["phase2"].split()
        self.assertEqual((b2, new2), ("2", "0"))
        self.assertGreater(int(old2), 256 * 256 // 2)
        self.assertEqual(out["phase3"].split()[:2], ["2", "0"])

    def test_texture_levels_reported_as_built(self):
        """The level range a draw hands the shader (texcache_get's report, the base its
        texelFetch level is relative to and the last level it clamps to) is the cached GL
        texture's own GL_TEXTURE_BASE_LEVEL and GL_TEXTURE_MAX_LEVEL, and the card's LOD range
        in whole levels: for [0, 8], [1, 8], lodmin past lodmax, the odd/even split (one level
        more, capped at 8), an lodmax field past 8 and fractional LODs (Task 5 review: the
        range was decoded twice, in gpu.c and in the cache's key, with nothing tying them)."""
        out = run_driver(self, "texlevels", 1)
        want = {0x00000800: (0, 8), 0x00000804: (1, 8), 0x0000010C: (1, 3),
                0x000C0704: (1, 8), 0x00080800: (0, 8), 0x00000F00: (0, 8),
                0x000002C2: (0, 2)}
        lines = [ln for ln in out["stdout"].splitlines() if ln.startswith("levels ")]
        self.assertEqual(len(lines), len(want))
        for ln in lines:
            w = ln.split()
            tlod, (r, lo, hi, base, top) = int(w[1], 16), map(int, w[2:])
            with self.subTest(tlod=hex(tlod)):
                self.assertEqual(r, 0)
                self.assertEqual((lo, hi), (base, top), "reported range != GL texture's")
                self.assertEqual((lo, hi), want[tlod])

    def test_texture_cache_bounded_lru(self):
        """600 distinct textures: the cache holds at most 512, the least recently used one goes
        first (asking for the first texture again builds it again), and the most recent one is
        still held (asking for it again builds nothing)."""
        out = run_driver(self, "texlru", 1)
        self.assertEqual(out["filled"], "600 512")
        self.assertEqual(out["first"], "601 512")
        self.assertEqual(out["last"], "601 512")


TRI_FIELDS = ("cover", "edge", "disc", "covbad", "interior", "bad", "maxdiff", "exact",
              "replica")


def tri_stats(line):
    """A driver `all` / `triK` line as a dict of TRI_FIELDS."""
    return dict(zip(TRI_FIELDS, (int(v) for v in line.split())))


class GpuTriangleTest(unittest.TestCase):
    """Triangles through the uber-shader (runtime/ui/gpu/shaders.c) against the CPU ENHANCED
    renderer's hd_triangle and pix_draw_hd, at scale 2, sample by sample (gpu_driver's tris and
    texdraw scenarios). A sample is compared unless it lies on a discontinuity the float32 GPU
    and the double CPU may legitimately resolve apart: within 0.01 sample of an edge (the
    coverage rule there is the rasteriser's tie-break), or where the CPU pipeline itself jumps
    within 0.02 sample (a texel or mip boundary under point sampling, a bilinear weight step,
    an alpha-test or alpha-mask threshold); the driver finds those by probing the CPU's own
    pipeline around the sample."""

    def assert_equivalent(self, s, first):
        self.assertEqual(s["replica"], 0, "the driver's replica of hd_triangle disagrees")
        self.assertEqual(s["covbad"], 0, f"coverage differs: {first}")
        self.assertEqual(s["bad"], 0, f"an interior sample differs by more than 2: {first}")
        self.assertLessEqual(s["maxdiff"], 2)

    def test_gpu_matches_cpu_synthetic(self):
        """64 synthetic triangles, one an 8 x 8 grid cell: every fbzColorPath combine form of
        the attract census and seven more, Gouraud and flat, textured (formats 10 and 13, the
        census textureModes with their filter, perspective and clamps re-drawn) bilinear and
        point, fog off and in each of its modes, Z and W depth, the y-origin flip, stipple,
        chroma key, the alpha mask and the alpha test. Coverage is identical away from edges;
        interior samples differ by at most 2 per channel (Task 5's tolerance, ruling R19: the
        float32 iteration is not identical to the CPU's double by construction, so how many
        samples come out exact is the GL implementation's, not a bar; Apple's GL and Mesa's
        llvmpipe both give over 90%)."""
        out = run_driver(self, "tris", 2)
        self.assertEqual(out["cpu"], "800 512 1")
        self.assertEqual(out["gpu"], out["cpu"])
        feats = dict(zip(("bilinear", "point", "persp", "fog", "flip", "wbuf", "flat",
                          "gouraud"), (int(v) for v in out["features"].split())))
        for name, n in feats.items():
            self.assertGreater(n, 0, f"no triangle covers {name}")
        s = tri_stats(out["all"])
        firsts = [ln.split(" ", 2) for ln in out["stdout"].splitlines()
                  if ln.startswith("first ")]
        if out["quadlod"].split()[0] == "1":
            self.assert_equivalent_quad_lod(out, firsts)
        else:
            self.assert_equivalent(s, " ".join(firsts[0][1:]) if firsts else "")
        self.assertGreater(s["interior"], 40000)
        self.assertLess(s["disc"], s["interior"] // 10)

    def assert_equivalent_quad_lod(self, out, firsts):
        """assert_equivalent for a GL implementation that takes texelFetch's level of detail
        once per 2 x 2 fragment quad instead of per fragment, as the driver's behavioural probe
        (gpu_quadlod_probe, `quadlod 1`) finds. GLSL gives texelFetch's lod per invocation (no
        implicit derivatives, no uniformity rule), and texel()'s level and coordinates are in
        range for every fragment (ilod clamped to the texture's base and max level, coordinates
        masked to that level's size), so this is the driver's: on Apple's paravirtual GPU
        (macOS CI VMs) a quad straddling a mip boundary has its finer-level fragments read the
        coarser level with their finer coordinates, out of range there, so they read 0 (CI run
        46336692435: tri 24, 4 samples, exactly the quads that model predicts). Every triangle
        whose level cannot vary across its fragments (not in the driver's lodvar list) is held
        to the full bar; one whose level can vary keeps exact coverage and its replica check,
        and only a handful of its samples, those in quads straddling a level boundary, may be
        off (macOS CI on Apple's paravirtual GPU: 4 of tri 24's 730, the rest within 2)."""
        lodvar = {int(k) for k in out["lodvar"].split()}
        scoped_bad = 0
        for k in range(64):
            s = tri_stats(out[f"tri{k}"])
            first = " ".join(f[2] for f in firsts if int(f[1]) == k)
            if k not in lodvar:
                self.assert_equivalent(s, f"{k} {first}")
                continue
            self.assertEqual(s["replica"], 0, "the driver's replica of hd_triangle disagrees")
            self.assertEqual(s["covbad"], 0, f"coverage differs: {k} {first}")
            scoped_bad += s["bad"]
        self.assertLessEqual(scoped_bad, 32, "more samples off in the LOD-varying triangles "
                             "than quads straddling a level boundary explain")

    def test_texture_rewrite_invalidates(self):
        """Ruling R13, at the draw: a textured triangle, then every texel of its texture
        written again (VD_TEX_WRITE events between the two draws of one batch), then the same
        triangle one cell to the right with the same S and T from its vertex A. The second
        draw's GPU samples match the CPU renderer's second draw, which differs from its first
        (the GPU did not sample the texture cached for the first)."""
        out = run_driver(self, "texdraw", 2)
        self.assertEqual(out["gpu"], out["cpu"])
        lines = {k: tri_stats(v) for k, v in out.items() if k.startswith("tri")}
        first = out.get("first", "")
        for k in ("tri0", "tri1"):
            self.assert_equivalent(lines[k], first)
        self.assertGreater(lines["tri1"]["interior"], 1000)
        self.assertGreater(int(out["stale"]), lines["tri1"]["interior"] // 2)


def dst_reads(exact=True):
    """The destination-read modes to run a scenario under: the backend's default (the texture
    barrier where the driver offers it) and the copy forced (CARNEVIL_GPU_DSTREAD=copy); with
    exact, every blending or depth-testing draw on the exact shader-read path
    (CARNEVIL_GPU_EXACT=1), else the default fast path (GL's blend and depth test, ruling R16)."""
    base = {"CARNEVIL_GPU_EXACT": "1"} if exact else {}
    return (("default", dict(base)), ("copy", dict(base, CARNEVIL_GPU_DSTREAD="copy")))


# CARNEVIL_GPU_HEAVY_TESTS=0 (the macOS CI job) skips GpuBlendDepthTest: about 210 s of its 230
# s test_gpu on a runner with no GPU, where Apple's software renderer draws every stack on the
# runner's CPUs. The Linux CI job runs it on every change (llvmpipe, CARNEVIL_REQUIRE_GL=1, so
# a GL skip there fails), and a local run on a real GPU runs it unless the variable is set.
# It skips as well the sprites comparisons under the smooth filter and the texture upscale
# and the upscaled tris (measured on Apple's software renderer, the runner's, on an M1 Pro:
# upscaled sprites 187 s, smooth sprites 101 s, upscaled tris 58 s, authentic sprites 28 s;
# with them the macOS job's test_gpu took 710 s). Their cheap checks stay: the smooth tris
# (11 s) and the backdrop upscale's (26 s).
HEAVY = os.environ.get("CARNEVIL_GPU_HEAVY_TESTS") != "0"
HEAVY_SKIP = "CARNEVIL_GPU_HEAVY_TESTS=0: the long GPU comparisons run on the Linux CI job"


@unittest.skipUnless(HEAVY, "CARNEVIL_GPU_HEAVY_TESTS=0: the blend and depth stacks run on the "
                            "Linux CI job")
class GpuBlendDepthTest(unittest.TestCase):
    """Blending, the depth test, the depth and alpha writes, clipping and the colour write mask
    (runtime/ui/gpu/shaders.c's last stages, gpu.c's draw state) against the CPU ENHANCED
    renderer, at scale 2, through gpu_driver's stacked scenarios: each cell is two or three
    triangles drawn in order, compared sample by sample against the CPU frame with every
    triangle's edges excluded and the cell's whole stack (the driver's replica of
    pix_draw_hd on it) probed for discontinuities, the tolerance of GpuTriangleTest. Each runs
    with the destination read both ways the backend has (dst_reads)."""

    def run_stacked(self, scenario, min_interior, exact=True):
        """exact: the shader-read path (CARNEVIL_GPU_EXACT=1), told from the fast path by the
        draws it takes (every reading draw read in the shader); else the fast path. Either
        way every interior sample within 2 a channel and every stored depth or alpha within
        2 (ruling R19: the plan's tolerances, since the float32 iteration is not identical to
        the CPU's by construction; Apple's GL and Mesa's llvmpipe both do better, the exact
        path to within 1 with over 99.9% of samples equal)."""
        outs = []
        for name, env in dst_reads(exact):
            with self.subTest(dst_read=name, exact=exact):
                out = run_driver(self, scenario, 2, env)
                self.assertEqual(out["cpu"], "800 512 1")
                self.assertEqual(out["gpu"], out["cpu"])
                s = tri_stats(out["all"])
                firsts = [ln for ln in out["stdout"].splitlines() if ln.startswith("first ")]
                first = firsts[0] if firsts else ""
                self.assertEqual(s["replica"], 0, "the driver's stack replica disagrees")
                self.assertEqual(s["covbad"], 0, f"coverage differs: {first}")
                self.assertEqual(s["bad"], 0, f"an interior sample differs by more than 2: {first}")
                self.assertLessEqual(s["maxdiff"], 2)
                self.assertGreater(s["interior"], min_interior)
                self.assertLess(s["disc"], s["interior"] // 10)
                fast, shader, reading = map(int, out["paths"].split())
                if exact:
                    # the exact path: every blending or depth-testing draw read in the shader
                    self.assertEqual(shader, reading, "a reading draw took the fast path")
                # the stored depth and alpha, read back from the aux target, against the stack's
                r, cmp, disc, _auxexact, worst = map(int, out["aux"].split())
                self.assertEqual(r, 0, "the aux target could not be read back")
                self.assertGreater(cmp, min_interior)
                self.assertLess(disc, cmp // 100)
                self.assertLessEqual(worst, 2, f"an aux value differs by more than 2: {first}")
                outs.append(out)
        return outs

    def test_gpu_blend_modes_match_cpu(self):
        """Every alphaMode RGB factor pair, source and destination each of codes 0 to 7 and 15
        (source saturate; destination colour before fog, with fog on so it differs), one a
        cell, a Gouraud-alpha triangle blended over an opaque one and the background; random
        alpha factors (one, zero, the codes the card ignores); alpha planes in a third of the
        cells (the destination alpha read from the aux buffer, the blended alpha written to
        it); and the census's blended words (alphaMode 0x40045119 and 0x00045119, its four
        fbzMode words: W depth test, bias, clip, y flip) on textured triangles. Every pair's
        cell has compared samples."""
        for out in self.run_stacked("blend", 25000):
            pairs, census, planes, fogdst = map(int, out["blendcover"].split())
            self.assertEqual((pairs, census), (81, 9))
            self.assertGreater(planes, 0)
            self.assertGreater(fogdst, 0)
            for k in range(90):
                self.assertGreater(tri_stats(out[f"tri{k}"])["interior"], 30, f"cell {k}")

    def test_gpu_fast_path_blend_within_two(self):
        """Ruling R16: the same blend set on the default fast path (GL's glBlendFuncSeparate
        for every factor code with a GL equivalent; the shader-read path for code 15 and alpha
        planes): coverage identical, every interior sample within 2 a channel of the CPU, the
        stored depth and alpha as exact as before."""
        for out in self.run_stacked("blend", 25000, exact=False):
            fast, shader, _ = map(int, out["paths"].split())
            self.assertGreater(fast, shader)

    def test_gpu_fast_path_depth_within_two(self):
        """Ruling R16: the depth set on the default fast path (GL's depth test against the
        depth attachment kept in step with the aux values): as test_gpu_depth_clip_masks_
        match_cpu, colour within 2 a channel."""
        for out in self.run_stacked("depth", 40000, exact=False):
            fast, shader, _ = map(int, out["paths"].split())
            self.assertGreater(fast, shader)

    def test_gpu_fast_path_census_modes(self):
        """The census's blended, depth-tested words (alphaMode 0x40045119 / 0x00045119, fbzMode
        0x000B4779, 0x000342F9, 0x000B43F9, 0x00034679, textured) all take the fast path: no
        draw reads in the shader; and they are within 2 a channel of the CPU."""
        for out in self.run_stacked("census", 2000, exact=False):
            fast, shader, _ = map(int, out["paths"].split())
            self.assertEqual(shader, 0, "a census draw took the shader-read path")
            self.assertEqual(fast, 18)

    def test_gpu_depth_clip_masks_match_cpu(self):
        """Stacks of a depth (or alpha-plane) writing triangle and one or two depth-tested
        over it: every depth function, the depth value or zaColor as the source (fbzMode bit
        20), Z, W and the Z pseudo-float (bit 21) depth, the depth bias, flat equal depths
        (equal and not-equal tests), the aux write on and off, the colour write off (bit 9
        clear: the triangle writes only depth, seen through the one after), clipping (bit 0,
        a rectangle inside the cell), the y flip."""
        for out in self.run_stacked("depth", 40000):
            cover = list(map(int, out["depthcover"].split()))
            names = ["func0", "func1", "func2", "func3", "func4", "func5", "func6", "func7",
                     "z", "w", "zfloat", "bias", "zasrc", "coloroff", "clip", "equal",
                     "planes", "auxoff"]
            for name, n in zip(names, cover):
                self.assertGreater(n, 0, f"no cell covers {name}")

    def test_gpu_lfb_writes_exact(self):
        """Raw LFB colour and depth writes (staged at 1x, drawn as a quad), pipeline LFB writes
        depth-tested against them and blended (some alpha-tested, with alpha planes, fogged),
        raw writes over those, a fastfill between and raw writes over it, and a raw run past a
        row's end: at 2x and 4x, both destination reads, the GPU frame equals the CPU's
        exactly (no arithmetic on raw pixels; the pipeline's is integer)."""
        for scale in (2, 4):
            for name, env in dst_reads():
                with self.subTest(scale=scale, dst_read=name):
                    out = run_driver(self, "lfb", scale, env)
                    self.assertEqual(out["cpu"], f"{400 * scale} {256 * scale} 1")
                    self.assertEqual(out["gpu"], out["cpu"])
                    self.assertEqual(out["mismatch"], "0")


MOVIE_FRAME = "01620.ppm"  # the 30 s attract snapshot (every 270th frame): the attract movie
MOVIE_ROWS = 448  # its rows (at 2x) above the coin line, which triangles draw


class GpuLfbMovieTest(unittest.TestCase):
    @requires_file("carnevil.raw")
    @requires_file("sound102.u95")
    def test_gpu_lfb_movie_frame(self):
        """The attract movie is raw LFB writes: in the 30 s attract frame (snapshot 01620),
        drawn by the GPU backend at 2x and read back, the movie picture (every row above the
        coin line) equals the CPU ENHANCED renderer's at 2x byte for byte (31 s --window
        --unpaced runs on the platform's own video driver, the same frame number from each).
        The coin line under it ("INSERT 2 COINS") is textured, blended triangles, whose
        float32 iteration parts from the CPU's double at the few samples sitting exactly on a
        bilinear weight step (Task 5's discontinuities): there fewer than 1% of the pixels may
        differ on the exact path (CARNEVIL_GPU_EXACT=1), and fewer than 1% by more than 2 on
        the default fast path, whose GL blend rounds where the card truncates (ruling R16).
        Skips with "no GL context" when the backend cannot start."""
        exe = window_program()
        raw, rom = work_path("carnevil.raw"), work_path("sound102.u95")
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        frames = {}
        runs = {"2x": ("2x", {}), "gpu2x": ("gpu2x", {"CARNEVIL_GPU_EXACT": "1"}),
                "fast": ("gpu2x", {})}
        for name, (mode, extra) in runs.items():
            w = os.path.join(d, name)
            snap = os.path.join(w, "snap")
            os.makedirs(snap)
            try:
                res = subprocess.run(
                    [exe, "--disk", raw, "--sound-rom", rom, "--seconds", "31", "--quiet",
                     "--window", "--unpaced", "--overlay", w + "/ov", "--nvram", w + "/nv"],
                    capture_output=True, text=True, timeout=900,
                    env=dict(GL_ENV, CARNEVIL_GUN_NOCALIB="1", CARNEVIL_RENDER=mode,
                             CARNEVIL_SNAP_DIR=snap, **extra))
            except subprocess.TimeoutExpired:
                no_gl(self, f"no GL context: the windowed {mode} run did not finish in 900 s")
            self.assertEqual(res.returncode, 0, res.stderr[-2000:])
            self.assertNotIn(SHOWN, res.stderr)  # CARNEVIL_WINDOW_HIDDEN held
            if "GPU renderer unavailable" in res.stderr:
                no_gl(self, "no GL context: " + res.stderr.strip().splitlines()[-1])
            path = os.path.join(snap, MOVIE_FRAME)
            self.assertTrue(os.path.exists(path), f"{name}: no {MOVIE_FRAME}")
            with open(path, "rb") as f:
                frames[name] = f.read()
        head = b"P6\n798 512\n255\n"
        for name in runs:
            self.assertTrue(frames[name].startswith(head), name)
        cpu = frames["2x"][len(head):]
        cut = MOVIE_ROWS * 798 * 3
        band = (512 - MOVIE_ROWS) * 798 // 100
        self.assertGreater(sum(1 for v in cpu[:cut:3] if v), MOVIE_ROWS * 798 // 2,
                           "the movie picture is not on screen at 30 s")
        for name, slack in (("gpu2x", 0), ("fast", 2)):
            # the exact path (CARNEVIL_GPU_EXACT=1): coin-line pixels differing at all; the
            # default fast path (GL's blend, ruling R16): those differing by more than 2
            gpu = frames[name][len(head):]
            with self.subTest(path=name):
                self.assertEqual(gpu[:cut], cpu[:cut], "the movie's raw LFB pixels differ")
                differ = sum(1 for i in range(cut, len(cpu), 3)
                             if max(abs(cpu[i + k] - gpu[i + k]) for k in range(3)) > slack)
                self.assertLess(differ, band, "the coin line differs")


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
            no_gl(self, "no GL context: the windowed gpu2x run did not finish in 600 s")
        self.assertEqual(r2.returncode, 0, r2.stderr[-2000:])
        self.assertNotIn(SHOWN, r2.stderr)  # CARNEVIL_WINDOW_HIDDEN held
        if "GPU renderer unavailable" in r2.stderr:
            no_gl(self, "no GL context: " + r2.stderr.strip().splitlines()[-1])
        sizes = set()
        for name in os.listdir(snap):
            with open(os.path.join(snap, name), "rb") as f:
                sizes.add(f.read(32).split(b"\n")[1])
        self.assertIn(b"798 512", sizes)  # the GPU's frames (the card's are 399 x 256)
        with open(h + "/t", "rb") as f:
            trace_headless = f.read()
        with open(g + "/t", "rb") as f:
            self.assertEqual(f.read(), trace_headless)


class GpuTextureFilterTest(unittest.TestCase):
    """The smooth texture filter (CARNEVIL_TEXTURE_FILTER=smooth, voodoo_texfilter): where the
    card point-samples, both ENHANCED renderers take the four bilinear taps, run each through
    the combine, the chroma key, the alpha mask and the alpha test, leave out the ones those
    discard, draw the sample where the kept taps weigh at least half and give it their mean
    colour (premultiplied by alpha under a source-alpha blend). The GPU against the CPU, the
    oracle, at Task 5's tolerances (GpuTriangleTest, GpuBlendDepthTest), on gpu_driver's tris
    and its sprites scenario (chroma-keyed, alpha-tested and alpha-blended point-sampled
    sprites, magnified and turned, as the HUD draws them)."""

    assert_equivalent = GpuTriangleTest.assert_equivalent
    assert_equivalent_quad_lod = GpuTriangleTest.assert_equivalent_quad_lod

    def test_smooth_tris_match_cpu(self):
        """tris under smooth: its point-sampled triangles (random chroma keys, alpha masks and
        alpha tests among them) taken as taps by both renderers, the bilinear ones as before;
        coverage identical away from edges and discontinuities (the 0.5 coverage threshold is
        one), interior samples within 2."""
        out = run_driver(self, "tris", 2, SMOOTH)
        self.assertEqual(out["cpu"], "800 512 1")
        self.assertEqual(out["gpu"], out["cpu"])
        self.assertGreater(int(out["features"].split()[1]), 0, "no point-sampled triangle")
        s = tri_stats(out["all"])
        firsts = [ln.split(" ", 2) for ln in out["stdout"].splitlines() if ln.startswith("first ")]
        if out["quadlod"].split()[0] == "1":
            self.assert_equivalent_quad_lod(out, firsts)
        else:
            self.assert_equivalent(s, " ".join(firsts[0][1:]) if firsts else "")
        self.assertGreater(s["interior"], 40000)
        self.assertLess(s["disc"], s["interior"] // 10)

    def run_sprites(self, scale, env):
        """sprites at scale under env, both draw paths (the exact shader read and the default
        fast path): the GPU within the tolerances of the CPU, every kind present, and no drawn
        sample of a keyed or alpha-tested sprite any colour but the sprite's own (`fringe`:
        neither renderer lets a discarded tap's colour into the edge). The CPU-against-
        authentic `reshaped` count, which the caller checks."""
        outs = []
        for exact in (True, False):
            with self.subTest(scale=scale, exact=exact, **env):
                out = run_driver(self, "sprites", scale,
                                 dict(env, **({"CARNEVIL_GPU_EXACT": "1"} if exact else {})))
                self.assertEqual(out["cpu"], f"{400 * scale} {256 * scale} 1")
                self.assertEqual(out["gpu"], out["cpu"])
                s = tri_stats(out["all"])
                firsts = [ln for ln in out["stdout"].splitlines() if ln.startswith("first ")]
                first = firsts[0] if firsts else ""
                self.assertEqual(s["replica"], 0, "the driver's stack replica disagrees")
                self.assertEqual(s["covbad"], 0, f"coverage differs: {first}")
                self.assertEqual(s["bad"], 0, f"an interior sample differs by more than 2: {first}")
                self.assertLessEqual(s["maxdiff"], 2)
                self.assertGreater(s["interior"], 15000 * scale * scale)
                self.assertLess(s["disc"], s["interior"] // 10)
                self.assertEqual(out["spritecover"], "16 16 16 16")
                self.assertEqual(out["fringe"], "0 0", "a keyed or tested tap's colour leaked")
                outs.append(out)
        return outs

    @unittest.skipUnless(HEAVY, HEAVY_SKIP)
    def test_smooth_sprite_edges_match_cpu(self):
        """sprites under smooth at 2x and 4x: the chroma-keyed edge (kinds 0 and 3), the
        alpha-tested one (1) and the blended one (2) the same on the GPU as on the CPU; the keyed
        and tested edges moved off the texel staircase (`reshaped`, samples whose coverage
        differs from the authentic filter's, over 100 a scale step) with no fringe."""
        for scale in (2, 4):
            for out in self.run_sprites(scale, SMOOTH):
                self.assertGreater(int(out["reshaped"]), 100 * scale)

    @unittest.skipUnless(HEAVY, HEAVY_SKIP)
    def test_authentic_sprites_unchanged(self):
        """sprites under the authentic filter (the default of gpu_driver, as of every other
        equivalence test): the GPU matches the CPU as for any point-sampled draw, and nothing is
        reshaped."""
        for out in self.run_sprites(2, {"CARNEVIL_TEXTURE_FILTER": "authentic"}):
            self.assertEqual(out["reshaped"], "0")


class GpuTextureUpscaleTest(unittest.TestCase):
    """The texture upscale (CARNEVIL_TEXTURE_UPSCALE, voodoo_texupscale): both ENHANCED
    renderers sample the textures' upscaled base levels, made by the one C function
    (tex_upscale) on the same decoded texels, the GPU's cached as GL textures and the CPU's in
    its own cache (vup_get). The GPU against the CPU at the same tolerances as
    GpuTextureFilterTest, on tris and sprites, with no keyed or tested colour in any edge.

    One refinement of the comparison, under the upscale only (gpu_driver's near_diff): the GPU
    evaluates a sample's position in float32 and the CPU in double, so where the CPU's own
    picture steps within DISC_EPS of a sample the GPU's sample can land on either side of the
    step. The upscaled textures are four times finer than any other, so such steps are dense,
    and a step of 2 plus the fast path's documented blend rounding of 1 came out as 3 on
    llvmpipe and Apple's software renderer (first at 1236,66: the CPU's 807B88 on one side,
    7E7986 a 0.02-sample probe away; the exact path's GPU 7E7986, the fast path's 7D7885).
    Such a sample is held to the CPU's value on the side the GPU took, the nearer of the probes.
    The bar stays 2. It is the same treatment the test already gives steps over 2, which it
    excludes as discontinuities; the exact path passes without it."""

    assert_equivalent = GpuTriangleTest.assert_equivalent
    assert_equivalent_quad_lod = GpuTriangleTest.assert_equivalent_quad_lod
    run_sprites = GpuTextureFilterTest.run_sprites

    @unittest.skipUnless(HEAVY, HEAVY_SKIP)
    def test_upscaled_tris_match_cpu(self):
        """tris at 2x under each factor, authentic and smooth: the magnified triangles read the
        upscaled levels on both renderers, which agree as without the upscale."""
        for n in ("2x", "4x"):
            for filt in ("authentic", "smooth"):
                with self.subTest(upscale=n, filter=filt):
                    out = run_driver(self, "tris", 2, {"CARNEVIL_TEXTURE_UPSCALE": n,
                                                       "CARNEVIL_TEXTURE_FILTER": filt})
                    self.assertEqual(out["gpu"], out["cpu"])
                    self.assertGreater(int(out["upscaled"]), 1000, "nothing read upscaled")
                    s = tri_stats(out["all"])
                    firsts = [ln.split(" ", 2) for ln in out["stdout"].splitlines()
                              if ln.startswith("first ")]
                    if out["quadlod"].split()[0] == "1":
                        self.assert_equivalent_quad_lod(out, firsts)
                    else:
                        self.assert_equivalent(s, " ".join(firsts[0][1:]) if firsts else "")
                    self.assertGreater(s["interior"], 40000)

    @unittest.skipUnless(HEAVY, HEAVY_SKIP)
    def test_upscaled_sprites_match_cpu(self):
        """sprites (chroma-keyed, alpha-tested, blended; point-sampled and magnified) under the
        upscale at 2x and 4x, smooth and authentic: GPU equal to CPU within the tolerances and
        `fringe 0 0` (the upscaler never lends a keyed or tested texel's colour to the sprite)."""
        for scale, n, filt in ((2, "4x", "smooth"), (4, "2x", "smooth"), (2, "4x", "authentic"),
                               (4, "4x", "smooth")):
            for out in self.run_sprites(scale, {"CARNEVIL_TEXTURE_UPSCALE": n,
                                                "CARNEVIL_TEXTURE_FILTER": filt}):
                self.assertGreater(int(out["upscaled"]), 1000, "nothing read upscaled")


class GpuBackdropUpscaleTest(unittest.TestCase):
    """The backdrop upscale (CARNEVIL_BACKDROP_UPSCALE, the GPU's raw LFB pass; the CPU renderer
    replicates the pixels) on gpu_driver's lfbup: a checker of two neighbouring 565 values (the
    backdrop art's one-step grain) and a hard black and white diagonal, raw LFB writes."""

    def run_lfbup(self, scale, mode):
        out = run_driver(self, "lfbup", scale, {"CARNEVIL_BACKDROP_UPSCALE": mode})
        self.assertEqual(out["gpu"].split()[:2], [str(400 * scale), str(256 * scale)])
        width, mid, dev = (int(v) for v in out["edge"].split())
        return int(out["noise"]), width, mid, dev, out["hash"]

    def test_smooth_flattens_grain_keeps_edges(self):
        """smooth: the one-step checker comes out flat (spread 1 at most; off leaves the full
        step of 8), and the diagonal stays a sharp line (at most 2 samples between black and
        white a row, some of them: anti-aliased, crossing half grey within half a sample of the
        ideal line, where off's staircase is half a pixel off)."""
        for scale in (2, 4):
            with self.subTest(scale=scale):
                noise, width, mid, dev, _ = self.run_lfbup(scale, "off")
                self.assertEqual(noise, 8, "the field is not the one-step checker")
                self.assertGreaterEqual(dev, 50 * (scale - 1), "off is the staircase")
                noise, width, mid, dev, _ = self.run_lfbup(scale, "smooth")
                self.assertLessEqual(noise, 1, f"smooth leaves the grain: spread {noise}")
                self.assertLessEqual(width, 2, f"the edge spreads over {width} samples")
                self.assertGreater(mid, 0, "the edge is not anti-aliased")
                self.assertLessEqual(dev, 50, f"the edge strays {dev / 100} samples")

    def test_on_is_sharp(self):
        """CARNEVIL_BACKDROP_UPSCALE=on, the older setting, is sharp: the same frame byte for
        byte; and sharp is not smooth."""
        for scale in (2, 4):
            with self.subTest(scale=scale):
                on, sharp = self.run_lfbup(scale, "on"), self.run_lfbup(scale, "sharp")
                self.assertEqual(on, sharp)
                self.assertNotEqual(sharp[4], self.run_lfbup(scale, "smooth")[4])


class TextureFilterTraceTest(unittest.TestCase):
    @requires_file("carnevil.raw")
    def test_smooth_same_trace(self):
        """CARNEVIL_TEXTURE_FILTER=smooth is display only: 20 s --window --unpaced runs with it
        on, the CPU ENHANCED renderer at 4x (CARNEVIL_RENDER=4x, the dummy video driver) and
        the GPU backend at 4x (gpu4x, the platform's own driver, hidden), write the same trace
        bytes as a 20 s headless run (CARNEVIL_GUN_NOCALIB=1, as the other trace tests). The
        filter lives in the renderers' own copies of each draw (voodoo_hd.c, gpu.c), never in
        the card's registers. The attract mode draws no point-sampled texture (none in its
        first 180 s: those are the HUD's, in play), so this guards the plumbing, the option
        read and the renderers' state; the sampling itself is GpuTextureFilterTest's.
        The GPU run skips with "no GL context" when the backend cannot start."""
        self.same_trace(SMOOTH)

    @requires_file("carnevil.raw")
    def test_upscale_same_trace(self):
        """The texture upscale (4x) and the backdrop upscale (smooth, which runs everything the
        sharp one does and its pre-filter) are display only too: the same
        runs with both on (and the smooth filter) write the headless run's trace. The attract
        mode's textures and its raw LFB movie go through them, so the upscaled caches and the
        backdrop pass run, on the renderers' copies only."""
        self.same_trace(dict(SMOOTH, CARNEVIL_TEXTURE_UPSCALE="4x",
                             CARNEVIL_BACKDROP_UPSCALE="smooth"))

    def same_trace(self, extra):
        """20 s --window --unpaced runs under extra, CPU 4x and GPU 4x, against a headless
        run's trace bytes."""
        exe = window_program()
        raw = work_path("carnevil.raw")
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        base = ["--disk", raw, "--seconds", "20", "--quiet"]
        h = os.path.join(d, "h")
        os.makedirs(h)
        r1 = subprocess.run([exe, *base, "--overlay", h + "/ov", "--nvram", h + "/nv",
                             "--trace", h + "/t"], capture_output=True, text=True, timeout=1200)
        self.assertEqual(r1.returncode, 0, r1.stderr[-2000:])
        with open(h + "/t", "rb") as f:
            trace_headless = f.read()
        for mode, env in (("4x", DUMMY), ("gpu4x", GL_ENV)):
            with self.subTest(mode=mode):
                w = os.path.join(d, mode)
                os.makedirs(w)
                try:
                    r2 = subprocess.run([exe, *base, "--window", "--unpaced", "--overlay",
                                         w + "/ov", "--nvram", w + "/nv", "--trace", w + "/t"],
                                        capture_output=True, text=True, timeout=1200,
                                        env=dict(env, CARNEVIL_GUN_NOCALIB="1",
                                                 CARNEVIL_RENDER=mode, **extra))
                except subprocess.TimeoutExpired:
                    if mode != "gpu4x":
                        raise
                    no_gl(self, f"no GL context: the windowed {mode} run did not finish")
                self.assertEqual(r2.returncode, 0, r2.stderr[-2000:])
                self.assertNotIn(SHOWN, r2.stderr)
                if "GPU renderer unavailable" in r2.stderr:
                    no_gl(self, "no GL context: " + r2.stderr.strip().splitlines()[-1])
                with open(w + "/t", "rb") as f:
                    self.assertEqual(f.read(), trace_headless)


COMPARE = os.path.join(REPO, "tools", "gpu_compare.py")


def write_ppm(path, w, h, px):
    with open(path, "wb") as f:
        f.write(b"P6\n%d %d\n255\n" % (w, h) + bytes(px))


def ppm_pixels(path):
    """(w, h, RGB bytes) of a snap_frame PPM."""
    with open(path, "rb") as f:
        data = f.read()
    magic, size, maxval, rest = data.split(b"\n", 3)
    w, h = map(int, size.split())
    return w, h, rest


def run_compare(*args):
    return subprocess.run([sys.executable, "-I", COMPARE, *args], capture_output=True, text=True,
                          timeout=3600)


class GpuCompareToolTest(unittest.TestCase):
    """tools/gpu_compare.py on hand-made snapshot folders (no game data, no GL)."""

    def test_compare_scores_and_exit(self):
        """Identical frames score inf and pass; a frame with one pixel in 100 off by 9 in one
        channel scores PSNR 10 log10(255^2 / (81 / 300)) and 1% over 8, failing --over8 0.5
        (exit 1) and passing --over8 2; frames of different sizes cannot be compared (exit 2)."""
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        a, b = os.path.join(d, "a"), os.path.join(d, "b")
        os.makedirs(a)
        os.makedirs(b)
        px = [(i * 7) % 256 for i in range(10 * 10 * 3)]
        off = list(px)
        off[0] = (off[0] + 9) % 256 if off[0] < 247 else off[0] - 9
        write_ppm(os.path.join(a, "00270.ppm"), 10, 10, px)
        write_ppm(os.path.join(b, "00270.ppm"), 10, 10, px)
        write_ppm(os.path.join(a, "00540.ppm"), 10, 10, px)
        write_ppm(os.path.join(b, "00540.ppm"), 10, 10, off)
        write_ppm(os.path.join(b, "00810.ppm"), 10, 10, px)  # only in one folder: not compared
        res = run_compare(a, b)
        self.assertEqual(res.returncode, 1, res.stdout + res.stderr)
        lines = res.stdout.splitlines()
        self.assertTrue(lines[0].startswith("00270  psnr inf  over8 0.000%  max 0"), lines[0])
        want = 10 * __import__("math").log10(255 * 255 / (81 / 300))
        self.assertIn(f"psnr {want:.2f}  over8 1.000%  max 9  FAIL", lines[1])
        self.assertTrue(lines[2].startswith("frames 2 "), lines[2])
        self.assertEqual(run_compare(a, b, "--over8", "2").returncode, 0)
        write_ppm(os.path.join(b, "00270.ppm"), 5, 20, px)
        self.assertEqual(run_compare(a, b).returncode, 2)


def gl_run(test, exe, args, env, timeout, what):
    """A windowed run on the platform's own video driver; skips with "no GL context" when it
    does not finish or the GPU backend cannot start."""
    try:
        res = subprocess.run([exe, *args], capture_output=True, text=True, timeout=timeout,
                             env=dict(GL_ENV, CARNEVIL_GUN_NOCALIB="1", **env))
    except subprocess.TimeoutExpired:
        no_gl(test, f"no GL context: the windowed {what} run did not finish in {timeout} s")
    test.assertEqual(res.returncode, 0, res.stderr[-2000:])
    test.assertNotIn(SHOWN, res.stderr)  # CARNEVIL_WINDOW_HIDDEN held
    if "GPU renderer unavailable" in res.stderr:
        no_gl(test, "no GL context: " + res.stderr.strip().splitlines()[-1])
    return res


class GpuFrameTest(unittest.TestCase):
    """Whole frames of the attract mode, GPU backend against the CPU ENHANCED renderer (the
    oracle), through windowed --unpaced runs on the same fresh seed files (overlay and NVRAM
    created by each run), snapshots from CARNEVIL_SNAP_DIR."""

    def window_run(self, d, name, seconds, env, trace=None):
        """The run's snapshot folder; trace: a --trace file for it too."""
        exe = window_program()
        raw, rom = work_path("carnevil.raw"), work_path("sound102.u95")
        w = os.path.join(d, name)
        snap = os.path.join(w, "snap")
        os.makedirs(snap)
        gl_run(self, exe, ["--disk", raw, "--sound-rom", rom, "--seconds", str(seconds),
                           "--quiet", "--window", "--unpaced", "--overlay", w + "/ov",
                           "--nvram", w + "/nv"] + (["--trace", trace] if trace else []),
               dict(env, CARNEVIL_SNAP_DIR=snap), 1800, name)
        return snap

    def headless_trace(self, d, seconds):
        """A headless run's trace bytes (the windowed runs' disk and sound ROM, fresh files)."""
        exe = window_program()
        raw, rom = work_path("carnevil.raw"), work_path("sound102.u95")
        h = os.path.join(d, "headless")
        os.makedirs(h)
        res = subprocess.run([exe, "--disk", raw, "--sound-rom", rom, "--seconds", str(seconds),
                              "--quiet", "--overlay", h + "/ov", "--nvram", h + "/nv",
                              "--trace", h + "/t"], capture_output=True, text=True, timeout=1800)
        self.assertEqual(res.returncode, 0, res.stderr[-2000:])
        with open(h + "/t", "rb") as f:
            return f.read()

    @requires_file("carnevil.raw")
    @requires_file("sound102.u95")
    def test_rescale_reseeds_targets(self):
        """CARNEVIL_RENDER_SCRIPT=gpu2x@0,gpu4x@20 switches the GPU backend from 2x to 4x at 20 s
        of game time, as the menu would: the targets are made again at 4x and reseeded from the
        card's memory. The first 4x frame the window is handed (CARNEVIL_SNAP_RESIZE=1 snaps it)
        has no pure black pixel where the CPU 4x frame of the same number has none (unseeded
        targets would be black wherever that frame does not redraw). The CPU 4x frame is the
        CPU ENHANCED renderer's switched the same way (CARNEVIL_RENDER_SCRIPT=2x@0,4x@20), the
        oracle for a switch: it too starts its 4x shadow from the card's 1x memory, so where the
        buffer shown was drawn before the switch both show the seed. (A CPU run at 4x from the
        start is no oracle here: its 4x drawing of glyph edges covers samples the card's 1x
        pixel did not, about 1800 pixels of the coin line, black in any seed.)"""
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        gpu = self.window_run(d, "gpu", 22, {"CARNEVIL_RENDER": "gpu2x",
                                             "CARNEVIL_RENDER_SCRIPT": "gpu2x@0,gpu4x@20",
                                             "CARNEVIL_SNAP_RESIZE": "1"})
        first = None
        for name in sorted(os.listdir(gpu)):
            w, h, _ = ppm_pixels(os.path.join(gpu, name))
            if (w, h) == (1596, 1024):
                first = name
                break
        self.assertIsNotNone(first, "no 4x frame after the switch: " + str(sorted(os.listdir(gpu))))
        number = int(first[:5])
        self.assertGreater(number, 1000, "the 4x frame came before the 20 s switch")
        cpu = self.window_run(d, "cpu", 22, {"CARNEVIL_RENDER": "2x",
                                             "CARNEVIL_RENDER_SCRIPT": "2x@0,4x@20",
                                             "CARNEVIL_SNAP_FRAMES": str(number)})
        self.assertEqual(ppm_pixels(os.path.join(cpu, first))[:2], (1596, 1024))
        self.assertTrue(os.path.exists(os.path.join(cpu, first)), f"the CPU 4x run has no {first}")
        _, _, g = ppm_pixels(os.path.join(gpu, first))
        _, _, c = ppm_pixels(os.path.join(cpu, first))
        self.assertEqual(len(g), len(c))
        black = sum(1 for i in range(0, len(g), 3)
                    if g[i] == g[i + 1] == g[i + 2] == 0 and (c[i] or c[i + 1] or c[i + 2]))
        self.assertEqual(black, 0, f"frame {number}: {black} pixels black on the GPU only")

    @requires_file("carnevil.raw")
    @requires_file("sound102.u95")
    def test_switches_keep_frames_in_order(self):
        """CARNEVIL_RENDER_SCRIPT=gpu2x@0,gpu4x@15,accurate@30: from the first GPU 2x frame on,
        the window takes 2x frames, then 4x, then the card's 1x, each size once: the rescale
        lets no 1x card frame in between the GPU frames (the window keeps the last GPU frame
        for the reseed's frame without a read-back). At the switch to ACCURATE the machine
        waits for the render thread's queue to drain (vhd_apply), so nothing is dropped
        there; the window's drop of older frames (ui.h) acts on a switch the other way, from
        the card's picture to the GPU's. CARNEVIL_SNAP_RESIZE=1 snaps each frame whose size
        differs from the last one taken, so a 1x frame let in would add a snapshot that is
        not an every-270th one. The run's trace is a headless run's, byte for byte (design
        decision 1 across mid-run switches: vhd_apply's copy of the card, the sink swap and the
        drain change nothing the guest does; final review, T2 minor 5)."""
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        trace = os.path.join(d, "switch.trace")
        snap = self.window_run(d, "switch", 36, {"CARNEVIL_RENDER": "gpu2x",
                                                 "CARNEVIL_RENDER_SCRIPT":
                                                     "gpu2x@0,gpu4x@15,accurate@30",
                                                 "CARNEVIL_SNAP_RESIZE": "1"}, trace)
        with open(trace, "rb") as f:
            self.assertEqual(f.read(), self.headless_trace(d, 36),
                             "the trace differs from a headless run's")
        shots = sorted((int(n[:5]), ppm_pixels(os.path.join(snap, n))[:2])
                       for n in os.listdir(snap))
        start = next((i for i, (_, size) in enumerate(shots) if size == (798, 512)), None)
        self.assertIsNotNone(start, shots)
        shots = shots[start:]
        runs = [size for i, (_, size) in enumerate(shots) if i == 0 or size != shots[i - 1][1]]
        self.assertEqual(runs, [(798, 512), (1596, 1024), (399, 256)], shots)
        resized = [n for n, _ in shots if n % 270]
        self.assertLessEqual(len(resized), 3, shots)

    @requires_file("carnevil.raw")
    @requires_file("sound102.u95")
    def test_attract_frames_match_cpu(self):
        """60 s of attract at 2x, GPU backend (default fast path) against the CPU ENHANCED
        renderer: every snapshot both runs hold (every 270th frame) scores PSNR >= 40 dB and has
        fewer than 0.5% of its pixels differing by more than 8 in any channel
        (tools/gpu_compare.py's defaults)."""
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        cpu = self.window_run(d, "cpu", 60, {"CARNEVIL_RENDER": "2x"})
        gpu = self.window_run(d, "gpu", 60, {"CARNEVIL_RENDER": "gpu2x"})
        res = run_compare(cpu, gpu)
        report = res.stdout + res.stderr
        print("\n" + report, file=sys.stderr)
        self.assertEqual(res.returncode, 0, report)
        self.assertGreaterEqual(int(res.stdout.splitlines()[-1].split()[1]), 10, report)
        for name in os.listdir(gpu):
            self.assertEqual(ppm_pixels(os.path.join(gpu, name))[:2], (798, 512), name)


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
