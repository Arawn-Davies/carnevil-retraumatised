"""The level-load hang: a played game whose second level's load froze (sound on, picture never).

The recording (`replays/level-load-hang/` under the work folder: `input.txt`, the
CARNEVIL_INPUT_RECORD file of a window run, and `start.nvram` / `start.overlay`, the saves it
started from) plays level 1 of a game with cheats on and then picks Rickety Town. Its last open
is RICK.RAW at 408.66 s. Before the fix the load task (record 0x803F75E0, function 0x800F5CBC)
never finished: the stream start 0x8013FC64 polls the board with 0x55D9 until it reports its
stream buffers full, but the IOASIC's sound FIFO still held the 256 words level 1's stream left,
the board's streamer starts reading only on a full FIFO and the game's IP3 streamer refills only
an empty one, so neither moved. The game's SOUNDCTL 0x0001 just before the stream start empties
the FIFO on the real board (midwayic.cpp, fifo_reset_w(~newreg & 4)); the runtime did not model
that. Game data (the image, GAME.EXE, the sound EPROM, the recording) is needed; the test skips
without it. It takes a few minutes. The game-data-free check of the mechanism is
`test_soundctl_bit2_clear_empties_the_fifo` in `tests/test_dcs_board.py`.
"""
import os
import shutil
import subprocess
import tempfile
import unittest

from tests import test_boot
from tests.gamedata import requires_file, sound_rom, work_path

REPLAY = ("replays", "level-load-hang")
SECONDS = 415                      # RICK.RAW opens at 408.66 s; the load ends at 408.94 s
LOAD_TASK = ("0x803F75E0", "0x800F5CBC")
FRAMES_AFTER = 100                 # DMA chains (drawn frames) after the load, of about 330


def load_after(trace_path, name):
    """(time of the open of `name`, time the load task exited after it or None, DMA chains
    completed after that exit) from a run's trace."""
    opened = exited = None
    dma = 0
    with open(trace_path) as f:
        for line in f:
            p = line.split()
            if len(p) < 2 or not p[0].isdigit():
                continue
            t = int(p[0])
            if p[1] == "open" and p[-1] == name and opened is None:
                opened = t
            elif (opened is not None and exited is None and p[1:3] == ["task", "exit"]
                  and tuple(p[3:5]) == LOAD_TASK):
                exited = t
            elif exited is not None and p[1] == "dma":
                dma += 1
    return opened, exited, dma


@requires_file("carnevil.raw")
@requires_file("part0_files", "GAME.EXE")
@requires_file(*REPLAY, "input.txt")
@requires_file(*REPLAY, "start.nvram")
@requires_file(*REPLAY, "start.overlay")
@unittest.skipUnless(sound_rom(), "sound102.u95 not found (BYO: set CARNEVIL_WORK)")
class LevelLoadTest(unittest.TestCase):
    def test_second_level_loads_after_a_stream(self):
        """Replayed from its saves, the game opens RICK.RAW, the load task then finishes, and
        frames are drawn after it."""
        exe = test_boot.game_program()
        d = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, d, True)
        for f in ("start.nvram", "start.overlay"):
            shutil.copyfile(work_path(*REPLAY, f), os.path.join(d, f))
        trace = os.path.join(d, "trace.txt")
        env = dict(os.environ, CARNEVIL_INPUT_REPLAY=work_path(*REPLAY, "input.txt"))
        env.pop("CARNEVIL_SOUND_LOG", None)
        env.pop("CARNEVIL_DCS_TRACE", None)
        res = subprocess.run([exe, "--disk", work_path("carnevil.raw"), "--sound-rom", sound_rom(),
                              "--overlay", os.path.join(d, "start.overlay"),
                              "--nvram", os.path.join(d, "start.nvram"),
                              "--seconds", str(SECONDS), "--trace", trace, "--quiet"],
                             capture_output=True, text=True, env=env,
                             timeout=test_boot.RUN_TIMEOUT)
        self.assertEqual(res.returncode, 0, res.stderr[-2000:])
        opened, exited, dma = load_after(trace, "RICK.RAW")
        self.assertIsNotNone(opened, "the replay never reached the Rickety Town load")
        self.assertIsNotNone(exited, "the load task never finished after RICK.RAW (the hang)")
        self.assertGreater(dma, FRAMES_AFTER, "too few frames drawn after the load")


def tearDownModule():
    test_boot.tearDownModule()
