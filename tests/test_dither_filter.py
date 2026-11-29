"""The window's dither filter (runtime/ui/dither_filter.c): display only, so it is checked on
synthetic frames, compiled on its own with the project's warnings (no SDL, no game data).

- A flat colour dithered between two neighbouring pen values (the checker the Voodoo's ordered
  dither leaves, one step of 8 apart) comes out much closer to one flat value.
- A hard edge (more than the threshold apart) and a flat area are left exactly as they were.
"""
import os
import shutil
import subprocess
import tempfile
import unittest

from tests import charness

REPO = charness.REPO
SRC = os.path.join(REPO, "runtime", "ui", "dither_filter.c")

DRIVER = r"""
#include <stdio.h>
#include "dither_filter.h"
/* stdin: W H then W*H hex pixels; stdout: the filtered pixels, one per line */
int main(void)
{
    static uint32_t a[64 * 64], b[64 * 64];
    int w, h;
    if (scanf("%d %d", &w, &h) != 2 || w * h > 64 * 64)
        return 1;
    for (int i = 0; i < w * h; i++) {
        unsigned v;
        if (scanf("%x", &v) != 1)
            return 1;
        a[i] = v;
    }
    dither_filter(a, b, w, h);
    for (int i = 0; i < w * h; i++)
        printf("%06X\n", (unsigned)b[i]);
    return 0;
}
"""


class DitherFilterTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cc = charness._cc()
        cls.dir = tempfile.mkdtemp()
        drv = os.path.join(cls.dir, "drv.c")
        with open(drv, "w") as f:
            f.write(DRIVER)
        cls.exe = os.path.join(cls.dir, "drv")
        res = subprocess.run([cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                              "-I", os.path.dirname(SRC), SRC, drv, "-o", cls.exe],
                             capture_output=True, text=True)
        if res.returncode != 0:
            raise AssertionError(res.stderr)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.dir, True)

    def run_filter(self, w, h, pixels):
        text = f"{w} {h}\n" + " ".join(f"{p:06X}" for p in pixels)
        res = subprocess.run([self.exe], input=text, capture_output=True, text=True)
        self.assertEqual(res.returncode, 0)
        return [int(x, 16) for x in res.stdout.split()]

    def test_dither_checker_is_smoothed(self):
        # the 4x4 Bayer order: a pixel takes the upper value where its threshold is below 8/16
        bayer = [[0, 8, 2, 10], [12, 4, 14, 6], [3, 11, 1, 9], [15, 7, 13, 5]]
        lo, hi = 0x404040, 0x484848
        w = h = 16
        src = [hi if bayer[y % 4][x % 4] < 8 else lo for y in range(h) for x in range(w)]
        out = self.run_filter(w, h, src)

        def spread(px):
            inner = [px[y * w + x] & 0xFF for y in range(2, h - 2) for x in range(2, w - 2)]
            return max(inner) - min(inner)
        self.assertEqual(spread(src), 8)
        self.assertLessEqual(spread(out), 3, "the checker should average out")

    def test_edges_and_flat_areas_are_kept(self):
        w, h = 8, 8
        src = [0x101010 if x < 4 else 0xC0C0C0 for y in range(h) for x in range(w)]
        self.assertEqual(self.run_filter(w, h, src), src)
