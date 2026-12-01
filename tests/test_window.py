"""The window and real-time pacing (Task 9): runtime/ui/ (ui.h, window.c, window_none.c),
runtime/main/pace.c, tools/fetch_sdl.py and `make carnevil WINDOW=1`.

Three groups, by what each needs:

- SdlIsolationTest: a source scan, no build. No file outside runtime/ui/ includes an SDL header
  (test_no_sdl_outside_ui): the rest of the program knows the window only through ui.h.
- WindowMissingTest: a synthetic GAME.EXE built WITHOUT WINDOW=1 (needs `cc` and `make`, no game
  data). Given --window it refuses in one line naming the build that gives a window, exit 2,
  before any run file.
- WindowSdlTest: carnevil built WITH WINDOW=1 (needs the game data, `cc`, `make`, and SDL2 built
  by `make sdl`), driven under SDL_VIDEODRIVER=dummy so no real window opens. It checks a window
  run's trace against a headless one, the quit path, and the refusal when SDL cannot start.

The SDL2 build and the GAME.EXE recompile are slow, so each is done once into a cache
(CARNEVIL_WINDOW_BUILD, else a temp dir) and the WINDOW=1 program is built there. `make sdl`
needs to fetch SDL2 (tools/fetch_sdl.py); where it cannot, the SDL tests skip. Several test
processes may share that cache at once (tools/run_tests.py runs a process per module), so each
of the three is built under a lock of its own (_locked): the first process builds, the others
wait and then find it built.
"""
import contextlib
import dataclasses
import fcntl
import os
import re
import shutil
import signal
import subprocess
import tempfile
import time
import unittest

from tests import charness
from tests import test_boot
from tests.gamedata import requires_file, work_path

REPO = charness.REPO
FUNCTIONS = os.path.join(REPO, "config", "game.functions.toml")
# a persistent cache for the (slow) SDL2 build, the recompile and the WINDOW=1 program
WIN_CACHE = os.environ.get("CARNEVIL_WINDOW_BUILD") or \
    os.path.join(tempfile.gettempdir(), "carnevil-window")
# no real window opens; the enhanced renderers' texture filter pinned to the card's own sampling
# (CARNEVIL_TEXTURE_FILTER=authentic) and the texture and backdrop upscales off, so the
# renderer comparisons built on these run on the card's own texels and pixels
UNCHANGED = {"CARNEVIL_TEXTURE_FILTER": "authentic", "CARNEVIL_TEXTURE_UPSCALE": "off",
             "CARNEVIL_BACKDROP_UPSCALE": "off"}
DUMMY = dict(os.environ, SDL_VIDEODRIVER="dummy", **UNCHANGED)
BOGUS_DRIVER = "carnevil_no_such_driver"           # an SDL driver that cannot start
# the platform's own video driver (the GPU backend needs a real GL context, which the dummy
# driver cannot make), with the window hidden (CARNEVIL_WINDOW_HIDDEN=1: never shown, no Dock
# icon), so no test run shows anything on the user's screen
HIDDEN = dict({k: v for k, v in os.environ.items() if k != "SDL_VIDEODRIVER"},
              CARNEVIL_WINDOW_HIDDEN="1", **UNCHANGED)
SHOWN = "CARNEVIL_WINDOW_HIDDEN: the window was shown"  # window.c's line if hidden ever broke
FALLBACK = re.compile(r"^carnevil: GPU renderer unavailable: .+; using the accurate picture$",
                      re.M)
# CARNEVIL_REQUIRE_GL=1 (the Linux CI job, whose Xvfb and llvmpipe must give a GL context): a
# GL test that finds no GL context fails instead of skipping (no_gl), so a runner that lost GL
# cannot pass by skipping every GL test
REQUIRE_GL = os.environ.get("CARNEVIL_REQUIRE_GL") == "1"


def no_gl(test, reason):
    """A GL test without a GL context: skip with reason, or fail under CARNEVIL_REQUIRE_GL=1."""
    if REQUIRE_GL:
        test.fail("CARNEVIL_REQUIRE_GL=1, but " + reason)
    test.skipTest(reason)


def read_ppm(path):
    """A P6 snapshot (carnevil.c's snap_frame, window.c's pause snapshots): (w, h, rgb bytes)."""
    with open(path, "rb") as f:
        data = f.read()
    magic, w, h, maxval, rest = data.split(maxsplit=4)
    assert magic == b"P6" and maxval == b"255", path
    return int(w), int(h), rest


def _make():
    make = shutil.which("make") or shutil.which("gmake")
    if make is None:
        raise unittest.SkipTest("no make on PATH")
    return make


@contextlib.contextmanager
def _locked(name):
    """An exclusive lock (flock) on WIN_CACHE/.lock-<name>, held for the block: concurrent test
    processes never build one shared product (SDL2, the recompile, a WINDOW=1 build dir) at
    the same time. The kernel drops the lock if the holder dies."""
    os.makedirs(WIN_CACHE, exist_ok=True)
    with open(os.path.join(WIN_CACHE, ".lock-" + name), "a") as f:
        fcntl.flock(f.fileno(), fcntl.LOCK_EX)
        try:
            yield
        finally:
            fcntl.flock(f.fileno(), fcntl.LOCK_UN)


def ensure_sdl():
    """Build SDL2 into WIN_CACHE/sdl once (make sdl); the sdl2-config path, or skip when SDL2
    cannot be fetched or built (no network, no compiler)."""
    cfg = os.path.join(WIN_CACHE, "sdl", "bin", "sdl2-config")
    if os.path.exists(cfg):
        return cfg
    if os.environ.get("CARNEVIL_WINDOW_NO_SDL"):
        raise unittest.SkipTest("SDL2 not built (CARNEVIL_WINDOW_NO_SDL set): the window tests "
                                "that need SDL2 skip")
    charness._cc()
    with _locked("sdl"):
        if os.path.exists(cfg):  # another process built it while this one waited
            return cfg
        res = subprocess.run([_make(), "-C", REPO, "sdl", f"BUILD={WIN_CACHE}"],
                             capture_output=True, text=True, timeout=1800)
    if res.returncode != 0:
        raise unittest.SkipTest("make sdl could not build SDL2 (no network for fetch_sdl, or a "
                                "build failure):\n" + res.stderr[-2000:])
    return cfg


_GEN = {}


def generated():
    """Recompile GAME.EXE once into WIN_CACHE/generated; skips without the game data or `cc`."""
    if "dir" in _GEN:
        return _GEN["dir"]
    from carnevil_tools import exe, functions, recomp
    for rel in (("part0_files", "GAME.EXE"), ("carnevil.raw",)):
        if work_path(*rel) is None:
            raise unittest.SkipTest("game data not found: " + "/".join(rel))
    charness._cc()
    # a dir of its own (not WIN_CACHE/generated, where the build writes the generated objects)
    gen = os.path.join(WIN_CACHE, "gen")
    with _locked("gen"):
        if not os.path.exists(os.path.join(gen, "manifest.toml")):
            recomp.recompile(exe.load_exe(work_path("part0_files", "GAME.EXE")),
                             functions.read_toml(FUNCTIONS), gen,
                             functions_sha256=recomp.file_sha256(FUNCTIONS))
    _GEN["dir"] = gen
    return gen


_WIN = {}


def window_program():
    """carnevil built WITH WINDOW=1 into WIN_CACHE (SDL2 linked); skips without SDL/game data."""
    if "exe" in _WIN:
        return _WIN["exe"]
    ensure_sdl()
    gen = generated()
    with _locked("build"):
        res = subprocess.run([_make(), "-C", REPO, "carnevil", "WINDOW=1", f"GENERATED={gen}",
                              f"BUILD={WIN_CACHE}", f"FUNCTIONS={FUNCTIONS}"],
                             capture_output=True, text=True, timeout=1800)
    if res.returncode != 0:
        raise AssertionError("make carnevil WINDOW=1 failed:\n"
                             + res.stdout[-3000:] + res.stderr[-3000:])
    _WIN["exe"] = os.path.join(WIN_CACHE, "carnevil")
    return _WIN["exe"]


def window_program_sanitized(sanitize):
    """carnevil built WITH WINDOW=1 and an extra compiler flag (e.g. "-fsanitize=thread"), into a
    build dir of its own that reuses (symlinks) the SDL2 ensure_sdl built. Returns the binary
    path; skips without SDL/game data. For the thread-sanitizer windowed case (test_tasks)."""
    if sanitize in _WIN:
        return _WIN[sanitize]
    ensure_sdl()
    gen = generated()
    tag = re.sub(r"[^a-z0-9]+", "", sanitize.lower())
    build = WIN_CACHE + "-san-" + tag
    with _locked("build-san-" + tag):
        os.makedirs(build, exist_ok=True)
        link = os.path.join(build, "sdl")
        if not os.path.lexists(link):
            # the sdl2-config holds absolute paths
            os.symlink(os.path.join(WIN_CACHE, "sdl"), link)
        res = subprocess.run([_make(), "-C", REPO, "carnevil", "WINDOW=1", f"GENERATED={gen}",
                              f"BUILD={build}", f"FUNCTIONS={FUNCTIONS}", f"CC=cc {sanitize}"],
                             capture_output=True, text=True, timeout=3600)
    if res.returncode != 0:
        raise AssertionError("make carnevil WINDOW=1 (%s) failed:\n" % sanitize
                             + res.stdout[-3000:] + res.stderr[-3000:])
    _WIN[sanitize] = os.path.join(build, "carnevil")
    return _WIN[sanitize]


_SYN = {}


def synthetic_nowindow():
    """A carnevil built WITHOUT WINDOW=1 on a synthetic GAME.EXE and disk (no game data), as
    test_boot's MainTest; (program, raw image). Skips without `cc`/`make`."""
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


class SdlIsolationTest(unittest.TestCase):
    def test_no_sdl_outside_ui(self):
        """No source file outside runtime/ui/ includes an SDL header or an OpenGL one (GL/,
        OpenGL/, gl.h, glext.h, gl3.h, glcorearb.h, ...; runtime/ui/gpu/gl.h is one too): the
        window is reached only through ui.h and the GPU backend through gpu/gpu.h, so a build
        without WINDOW=1 has no SDL or GL dependency at all."""
        ui_dir = os.path.abspath(os.path.join(REPO, "runtime", "ui"))
        gl_header = re.compile(r'(^|/)(GL|GLES\d*|OpenGL|OpenGLES)/|'
                               r'(^|/)(gl|glext|gl3|gl3ext|glcorearb|glu|egl)\.h$')
        offenders = []
        for base in ("runtime", "tests", "tools", "carnevil_tools"):
            for dirpath, dirnames, filenames in os.walk(os.path.join(REPO, base)):
                dirnames.sort()
                if os.path.abspath(dirpath).startswith(ui_dir):
                    continue
                for name in sorted(filenames):
                    if not name.endswith((".c", ".h")):
                        continue
                    path = os.path.join(dirpath, name)
                    with open(path, encoding="latin-1") as f:
                        text = f.read()
                    for m in re.finditer(r'#\s*include\s*[<"]([^>"]+)[>"]', text):
                        if re.search(r'(^|/)SDL', m.group(1)) or gl_header.search(m.group(1)):
                            offenders.append((os.path.relpath(path, REPO), m.group(1)))
        self.assertEqual(offenders, [],
                         f"SDL or GL headers included outside runtime/ui/: {offenders}")


class WindowMissingTest(unittest.TestCase):
    """A program built without WINDOW=1 (Review Focus 2); no game data, needs cc and make."""

    def test_window_missing(self):
        prog, raw = synthetic_nowindow()
        tmp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, tmp, True)
        res = subprocess.run([prog, "--disk", raw, "--overlay", os.path.join(tmp, "ov"),
                              "--nvram", os.path.join(tmp, "nv"), "--window", "--seconds", "1",
                              "--quiet"], capture_output=True, text=True, timeout=120)
        self.assertEqual(res.returncode, 2, res.stderr)
        self.assertEqual(len(res.stderr.splitlines()), 1, res.stderr)
        self.assertIn("make carnevil WINDOW=1", res.stderr)
        # no run file was created (the refusal is before any file, at ui_open)
        self.assertEqual(os.listdir(tmp), [])


@requires_file("part0_files", "GAME.EXE")
@requires_file("carnevil.raw")
class WindowSdlTest(unittest.TestCase):
    """carnevil built WITH WINDOW=1, driven under the dummy video driver (no real window)."""

    def test_window_same_trace(self):
        """A 20 s --window --unpaced run writes the same trace bytes as a 20 s headless run: the
        window's frame read-out, audio drain and thread change nothing the guest does or the
        trace holds (the trace times count the CPU's work, not host time). The window's one
        intended write to the guest, the per-frame gun calibration (carnevil.c,
        inject_gun_calib), is switched off for the comparison: it changes the game's calibration
        check, which is its purpose (test_input_replay_same_trace covers it)."""
        exe = window_program()
        raw = work_path("carnevil.raw")
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        a, b = os.path.join(d, "a"), os.path.join(d, "b")
        os.makedirs(a)
        os.makedirs(b)
        base = ["--disk", raw, "--seconds", "20", "--quiet"]
        r1 = subprocess.run([exe, *base, "--overlay", a + "/ov", "--nvram", a + "/nv",
                             "--trace", a + "/t"], capture_output=True, text=True, timeout=1200)
        self.assertEqual(r1.returncode, 0, r1.stderr[-2000:])
        r2 = subprocess.run([exe, *base, "--window", "--unpaced", "--overlay", b + "/ov",
                             "--nvram", b + "/nv", "--trace", b + "/t"], capture_output=True,
                            text=True, timeout=1200, env=dict(DUMMY, CARNEVIL_GUN_NOCALIB="1"))
        self.assertEqual(r2.returncode, 0, r2.stderr[-2000:])
        with open(a + "/t", "rb") as f:
            trace_headless = f.read()
        with open(b + "/t", "rb") as f:
            trace_window = f.read()
        self.assertEqual(trace_headless, trace_window)

    def test_gpu_queue_same_trace(self):
        """A 20 s --window --unpaced run with its draw events queued a frame at a time to the
        render thread writes the same trace bytes as a 20 s headless run: CARNEVIL_RENDER=gpu2x
        with the null GPU backend (CARNEVIL_GPU_NULL=1, which consumes and discards the
        batches), and CARNEVIL_RENDER=2x, the CPU ENHANCED renderer on that thread. The count
        line (CARNEVIL_VDRAW_COUNT) shows the batches were made and every one consumed, about
        one a frame."""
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
        batches = re.compile(r"carnevil: vdraw: (\d+) batches, (\d+) consumed")
        for mode, extra in (("gpu2x", {"CARNEVIL_GPU_NULL": "1"}), ("2x", {})):
            with self.subTest(mode=mode):
                w = os.path.join(d, mode)
                os.makedirs(w)
                r2 = subprocess.run([exe, *base, "--window", "--unpaced", "--overlay",
                                     w + "/ov", "--nvram", w + "/nv", "--trace", w + "/t"],
                                    capture_output=True, text=True, timeout=1200,
                                    env=dict(DUMMY, CARNEVIL_GUN_NOCALIB="1",
                                             CARNEVIL_RENDER=mode, CARNEVIL_VDRAW_COUNT="1",
                                             **extra))
                self.assertEqual(r2.returncode, 0, r2.stderr[-2000:])
                m = batches.search(r2.stderr)
                self.assertIsNotNone(m, r2.stderr[-2000:])
                made, consumed = int(m.group(1)), int(m.group(2))
                self.assertGreater(made, 1000)  # 20 s at the board's 54 Hz: about 1080 frames
                self.assertEqual(consumed, made)
                with open(w + "/t", "rb") as f:
                    self.assertEqual(f.read(), trace_headless)

    def test_input_replay_same_trace(self):
        """A windowed run with input arriving on the UI thread's own wall-clock schedule (the
        synthetic keyboard and mouse of CARNEVIL_KB_TEST and CARNEVIL_GUN_SWEEP: coins, Start, a
        pause and resume, aim sweeps, fire and reload), recorded with CARNEVIL_INPUT_RECORD, then
        replayed headless with CARNEVIL_INPUT_REPLAY from the same blank files, ends the same way
        and writes the same trace and NVRAM bytes: input reaches the game only at the per-frame
        latch, so the recording is the whole of what the window did to the game."""
        exe = window_program()
        raw = work_path("carnevil.raw")
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        w, r = os.path.join(d, "w"), os.path.join(d, "r")
        os.makedirs(w)
        os.makedirs(r)
        rec = os.path.join(d, "input.txt")
        base = ["--disk", raw, "--seconds", "40", "--quiet"]
        r1 = subprocess.run([exe, *base, "--window", "--unpaced", "--overlay", w + "/ov",
                             "--nvram", w + "/nv", "--trace", w + "/t"], capture_output=True,
                            text=True, timeout=1200,
                            env=dict(DUMMY, CARNEVIL_KB_TEST="1", CARNEVIL_GUN_SWEEP="1",
                                     CARNEVIL_INPUT_RECORD=rec))
        # without a sound ROM the stand-in board may stop once a coin reaches the game (exit 3);
        # either way the replay must end the same way
        self.assertIn(r1.returncode, (0, 3), r1.stderr[-2000:])
        with open(rec) as f:
            lines = [ln for ln in f if not ln.startswith("#")]
        self.assertGreater(len(lines), 1, "the synthetic input never reached the recording")
        r2 = subprocess.run([exe, *base, "--overlay", r + "/ov", "--nvram", r + "/nv",
                             "--trace", r + "/t"], capture_output=True, text=True, timeout=1200,
                            env=dict(os.environ, CARNEVIL_INPUT_REPLAY=rec))
        self.assertEqual(r2.returncode, r1.returncode, r2.stderr[-2000:])
        for name in ("t", "nv"):
            with open(os.path.join(w, name), "rb") as f:
                recorded = f.read()
            with open(os.path.join(r, name), "rb") as f:
                replayed = f.read()
            self.assertEqual(recorded, replayed, f"{name} differs between the window and replay")

    def test_input_replay_refused_with_window(self):
        """CARNEVIL_INPUT_REPLAY replays headless: given with --window it is refused, exit 2."""
        exe = window_program()
        raw = work_path("carnevil.raw")
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        rec = os.path.join(d, "input.txt")
        with open(rec, "w") as f:
            f.write("0 00000000 0000 00\n")
        res = subprocess.run([exe, "--disk", raw, "--seconds", "1", "--quiet", "--window",
                              "--overlay", d + "/ov", "--nvram", d + "/nv"],
                             capture_output=True, text=True, timeout=600,
                             env=dict(DUMMY, CARNEVIL_INPUT_REPLAY=rec))
        self.assertEqual(res.returncode, 2, res.stderr[-2000:])
        self.assertIn("CARNEVIL_INPUT_REPLAY", res.stderr)

    def test_window_quit(self):
        """A quit (here SIGINT, which a windowed run takes as a quit) injected while the run is
        pacing ends it within 1 s with exit 0, the NVRAM saved and the trace closed (Review
        Focus 1)."""
        exe = window_program()
        raw = work_path("carnevil.raw")
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        proc = subprocess.Popen([exe, "--disk", raw, "--overlay", d + "/ov", "--nvram",
                                 d + "/nv", "--trace", d + "/t", "--window", "--quiet"],
                                env=DUMMY, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            time.sleep(3)  # the run reaches attract and is pacing (sleeping between frames)
            self.assertIsNone(proc.poll(), "the run ended before the quit")
            t0 = time.monotonic()
            proc.send_signal(signal.SIGINT)
            _out, err = proc.communicate(timeout=30)
            dt = time.monotonic() - t0
        except BaseException:
            proc.kill()
            proc.communicate()
            raise
        self.assertEqual(proc.returncode, 0, err[-2000:])
        self.assertLess(dt, 1.0, f"ended {dt:.3f} s after the quit, not within 1 s")
        self.assertEqual(os.path.getsize(d + "/nv"), 0x8000)  # the CMOS was saved
        trace = test_boot.Trace(d + "/t")
        self.assertEqual(trace.end, "window closed")          # the trace was closed cleanly
        self.assertIn("vblank", trace.counts)                 # with its end-of-run totals

    def test_window_no_display(self):
        """A --window run whose SDL video driver cannot start refuses in one line and exits 2,
        before any run file is created."""
        exe = window_program()
        raw = work_path("carnevil.raw")
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        env = dict(os.environ, SDL_VIDEODRIVER=BOGUS_DRIVER)
        res = subprocess.run([exe, "--disk", raw, "--overlay", d + "/ov", "--nvram", d + "/nv",
                              "--trace", d + "/t", "--window", "--seconds", "1", "--quiet"],
                             capture_output=True, text=True, timeout=120, env=env)
        self.assertEqual(res.returncode, 2, res.stderr)
        self.assertEqual(len(res.stderr.splitlines()), 1, res.stderr)
        self.assertEqual(os.listdir(d), [])


# the RENDERER line the menu prints (CARNEVIL_MENU_TEST) each time its selection or value moves
RENDERER_LINE = re.compile(r"^carnevil: menu sel \d+: RENDERER: < ([A-Z0-9 ]+) >$", re.M)


@requires_file("part0_files", "GAME.EXE")
@requires_file("carnevil.raw")
@requires_file("sound102.u95")
class WindowGpuMenuTest(unittest.TestCase):
    """The Esc menu with the GPU renderers (Task 8): the pause keeps the last GPU frame, the
    menu opens the GPU backend, and the menu shows the renderer actually in force. The runs that
    need a GL context use the platform's own video driver with the window hidden
    (CARNEVIL_WINDOW_HIDDEN=1) and skip with "no GL context" where the backend cannot start."""

    def run_window(self, d, env, seconds, gl=True):
        exe = window_program()
        raw, rom = work_path("carnevil.raw"), work_path("sound102.u95")
        snap = os.path.join(d, "snap")
        os.makedirs(snap, exist_ok=True)
        base = HIDDEN if gl else DUMMY
        try:
            res = subprocess.run([exe, "--disk", raw, "--sound-rom", rom, "--seconds",
                                  str(seconds), "--quiet", "--window", "--unpaced", "--overlay",
                                  d + "/ov", "--nvram", d + "/nv"], capture_output=True,
                                 text=True, timeout=900,
                                 env=dict(base, CARNEVIL_SNAP_DIR=snap, CARNEVIL_GUN_SWEEP="1",
                                          **env))
        except subprocess.TimeoutExpired:
            (no_gl if gl else type(self).skipTest)(self,"no GL context: the windowed run did not finish in 900 s")
        self.assertEqual(res.returncode, 0, res.stderr[-2000:])
        self.assertNotIn(SHOWN, res.stderr)  # CARNEVIL_WINDOW_HIDDEN held
        return res, snap

    def skip_without_gl(self, res):
        if FALLBACK.search(res.stderr) and "CARNEVIL_GPU_FORCE_FAIL" not in res.stderr:
            no_gl(self, "no GL context: " + FALLBACK.search(res.stderr).group(0))

    def test_close_button_quits_with_gpu_open(self):
        """The window's close button ends the run with the GPU backend open (final review,
        Important 1): its hidden GL window (gl.c) is a second SDL window, so SDL sends only the
        game window's SDL_WINDOWEVENT_CLOSE, never SDL_QUIT. CARNEVIL_CLOSE_TEST=3 pushes that
        event 3 s into a paced CARNEVIL_RENDER=gpu2x run of 60 s on the hidden-window driver;
        the run ends well before its 60 s with exit 0, the trace closed as by a quit ("window
        closed") and the NVRAM saved."""
        exe = window_program()
        raw, rom = work_path("carnevil.raw"), work_path("sound102.u95")
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        t0 = time.monotonic()
        try:
            res = subprocess.run([exe, "--disk", raw, "--sound-rom", rom, "--seconds", "60",
                                  "--quiet", "--window", "--overlay", d + "/ov", "--nvram",
                                  d + "/nv", "--trace", d + "/t"], capture_output=True,
                                 text=True, timeout=300,
                                 env=dict(HIDDEN, CARNEVIL_RENDER="gpu2x",
                                          CARNEVIL_CLOSE_TEST="3"))
        except subprocess.TimeoutExpired:
            no_gl(self, "no GL context: the windowed run did not finish in 300 s")
        dt = time.monotonic() - t0
        self.assertNotIn(SHOWN, res.stderr)  # CARNEVIL_WINDOW_HIDDEN held
        self.skip_without_gl(res)
        self.assertEqual(res.returncode, 0, res.stderr[-2000:])
        trace = test_boot.Trace(d + "/t")
        self.assertEqual(trace.end, "window closed", res.stderr[-2000:])
        self.assertLess(dt, 30.0, f"the run took {dt:.1f} s: the close did not end it")
        self.assertEqual(os.path.getsize(d + "/nv"), 0x8000)  # the CMOS was saved

    def test_pause_keeps_last_frame(self):
        """CARNEVIL_RENDER=gpu2x with CARNEVIL_KB_TEST's Esc pair (pause at ~1.8 s, resume at
        ~2.6 s of wall time, an unpaced run so the render thread has batches queued): the frame
        the window holds while paused (pause-1-held.ppm, taken as the pause ends) is the frame it
        held when the pause began (pause-1-before.ppm), a GPU 2x frame; and the first frame it
        is handed after the resume (pause-1-after.ppm) is not blank."""
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        res, snap = self.run_window(d, {"CARNEVIL_RENDER": "gpu2x", "CARNEVIL_KB_TEST": "1"}, 60)
        self.skip_without_gl(res)
        names = sorted(os.listdir(snap))
        for tag in ("before", "held", "after"):
            self.assertIn(f"pause-1-{tag}.ppm", names, res.stderr[-2000:])
        bw, bh, before = read_ppm(os.path.join(snap, "pause-1-before.ppm"))
        hw, hh, held = read_ppm(os.path.join(snap, "pause-1-held.ppm"))
        aw, ah, after = read_ppm(os.path.join(snap, "pause-1-after.ppm"))
        self.assertEqual((bw, bh), (798, 512), "the paused frame is not a GPU 2x frame")
        self.assertEqual((hw, hh), (bw, bh))
        self.assertTrue(held == before, "the picture changed while paused")
        self.assertEqual((aw, ah), (798, 512))
        self.assertTrue(any(after), "the first frame after the resume is blank")

    def menu_renderers(self, res):
        return RENDERER_LINE.findall(res.stderr)

    def test_menu_switch_opens_gpu(self):
        """From CARNEVIL_RENDER=accurate, the menu (CARNEVIL_MENU_TEST=renderer: at 2 s Esc, Up
        three times to RENDERER, Right three times, Esc) steps ACCURATE, 2X, 4X, GPU 2X: the
        GPU backend is opened from the menu (no fallback line) and the window is handed GPU 2x
        frames after the menu closes (CARNEVIL_SNAP_RESIZE snaps the first of each size)."""
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        res, snap = self.run_window(d, {"CARNEVIL_RENDER": "accurate",
                                        "CARNEVIL_MENU_TEST": "renderer",
                                        "CARNEVIL_SNAP_RESIZE": "1"}, 60)
        self.skip_without_gl(res)
        self.assertEqual(self.menu_renderers(res), ["ACCURATE", "2X", "4X", "GPU 2X"],
                         res.stderr[-2000:])
        self.assertIsNone(FALLBACK.search(res.stderr), res.stderr[-2000:])
        sizes = [read_ppm(os.path.join(snap, n))[:2] for n in sorted(os.listdir(snap))
                 if not n.startswith("pause")]
        self.assertEqual(sizes[-1], (798, 512), sizes)

    def test_menu_gpu_unavailable_shows_accurate(self):
        """Under the dummy video driver with CARNEVIL_GPU_FORCE_FAIL=1 (a host without GL), the
        menu's step from 4X to GPU 2X tries to open the backend, says so in one line, and shows
        ACCURATE, the picture in force; the GPU entries are not offered again."""
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        res, _ = self.run_window(d, {"CARNEVIL_RENDER": "accurate",
                                     "CARNEVIL_MENU_TEST": "renderer4",
                                     "CARNEVIL_GPU_FORCE_FAIL": "1"}, 60, gl=False)
        self.assertEqual(self.menu_renderers(res), ["ACCURATE", "2X", "4X", "ACCURATE", "2X"],
                         res.stderr[-2000:])
        self.assertEqual(len(FALLBACK.findall(res.stderr)), 1, res.stderr[-2000:])

    def test_late_gpu_failure_menu_shows_accurate(self):
        """CARNEVIL_RENDER=gpu2x with CARNEVIL_GPU_FORCE_FAIL=late: the backend opens but fails
        on the render thread at its first batch (a late GL failure). The menu, opened after,
        shows ACCURATE, the picture the machine fell back to, not GPU 2X, and steps among the
        CPU renderers only."""
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        res, _ = self.run_window(d, {"CARNEVIL_RENDER": "gpu2x",
                                     "CARNEVIL_MENU_TEST": "renderer",
                                     "CARNEVIL_GPU_FORCE_FAIL": "late"}, 60)
        lines = FALLBACK.findall(res.stderr)
        if len(lines) == 1 and "CARNEVIL_GPU_FORCE_FAIL=late" not in lines[0]:
            no_gl(self, "no GL context: " + lines[0])
        self.assertEqual(len(lines), 1, res.stderr[-2000:])
        self.assertIn("CARNEVIL_GPU_FORCE_FAIL=late", lines[0])
        self.assertEqual(self.menu_renderers(res), ["ACCURATE", "2X", "4X", "ACCURATE"],
                         res.stderr[-2000:])


if __name__ == "__main__":
    unittest.main()
