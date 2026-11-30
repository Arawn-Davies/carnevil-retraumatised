"""The texture upscaler (runtime/hw/voodoo_upscale.c, tex_upscale: TEXTURE UPSCALE, display
only) on synthetic images, through tests/harness/upscale_driver.c (no GL, no game data).

The checks: the output is (W n) x (H n) and nothing past it is written, and a bad factor or size
is refused; a flat image stays exactly flat; a hard diagonal staircase comes out as a sharp,
anti-aliased line (each row crosses half grey within a tenth of an output texel of the ideal
line, against half a source texel for a replicating magnifier, with one in-between texel a row);
a chroma-keyed texel never lends its colour to an unkeyed one and stays the key exactly (and the
keyed area keeps most of its size); likewise under the alpha mask; and the RGB of a texel of alpha
0 tints nothing (the mixing is alpha-premultiplied).
"""
import os
import shutil
import subprocess
import tempfile
import unittest

from tests import charness

REPO = charness.REPO
SRC = os.path.join(REPO, "runtime", "hw", "voodoo_upscale.c")
DRIVER = os.path.join(REPO, "tests", "harness", "upscale_driver.c")


class UpscaleTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cc = charness._cc()
        cls.dir = tempfile.mkdtemp()
        cls.exe = os.path.join(cls.dir, "upscale_driver")
        res = subprocess.run([cc, *charness.CFLAGS, *charness.RUNTIME_WARNINGS,
                              *charness.SANITIZE, "-I", charness.INCLUDE,
                              "-I", os.path.dirname(SRC), SRC, DRIVER, "-o", cls.exe],
                             capture_output=True, text=True)
        if res.returncode != 0:
            raise AssertionError(res.stderr)
        out = subprocess.run([cls.exe], capture_output=True, text=True, timeout=120)
        if out.returncode != 0:
            raise AssertionError(out.stdout + out.stderr)
        cls.lines = [line.split() for line in out.stdout.splitlines()]

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.dir, True)

    def rows(self, kind):
        return [[int(v) for v in line[1:]] for line in self.lines if line[0] == kind]

    def test_output_size(self):
        rows = self.rows("size")
        self.assertEqual(len(rows), 24)
        for n, w, h, r, over in rows:
            ok = n in (2, 4) and 1 <= w <= 256 and 1 <= h <= 256
            self.assertEqual(r, 0 if ok else -1, (n, w, h))
            self.assertEqual(over, 0, f"wrote past the {w * n} x {h * n} output")

    def test_flat_stays_flat(self):
        for n, changed in self.rows("flat"):
            self.assertEqual(changed, 0, f"{n}x")

    def test_diagonal_sharp_and_antialiased(self):
        rows = self.rows("diag")
        self.assertEqual([r[0] for r in rows], [2, 4])
        for n, dev, width, mids, step in rows:
            self.assertLessEqual(dev, 10, f"{n}x: the edge strays {dev / 100} texels")
            self.assertGreaterEqual(step, 50 * (n - 1), "the replicating reference")
            self.assertLessEqual(width, 2, f"{n}x: the edge spreads over {width} texels")
            self.assertGreater(mids, 0, f"{n}x: no anti-aliased texel on the edge")

    def test_chroma_key_never_leaks(self):
        for n, leak, keyed in self.rows("chroma"):
            self.assertEqual(leak, 0, f"{n}x")
            self.assertGreater(keyed, 750, f"{n}x: the keyed area shrank to {keyed / 10}%")
            self.assertLess(keyed, 1250, f"{n}x: the keyed area grew to {keyed / 10}%")

    def test_alpha_mask_never_leaks(self):
        for n, leak in self.rows("amask"):
            self.assertEqual(leak, 0, f"{n}x")

    def test_transparent_rgb_tints_nothing(self):
        for n, tint in self.rows("alpha"):
            self.assertEqual(tint, 0, f"{n}x")


if __name__ == "__main__":
    unittest.main()
