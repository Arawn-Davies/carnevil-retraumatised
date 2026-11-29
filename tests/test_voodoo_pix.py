"""The Voodoo's per-pixel pipeline (runtime/hw/voodoo_pix.c, driven through voodoo_fb.c and
the hw_driver "pix"/"pixsetup" commands) against docs/analysis/hardware-usage.md, "The Voodoo
model", "The pixel pipeline".

Each expected value is a plain Python restatement of the rule in the documentation (the same
MAME model the C follows), computed here and never by calling the C. The restatement below is
the reference; the test asserts the C agrees with it.

The pipeline is reached two ways: directly, one pixel at a time, through the "pix" harness
command (the per-stage tests), and through a whole triangle (the sub-pixel adjust and Gouraud
tests, which exercise the iterated set-up as well). For the capture, no triangle needs only
pipeline features (every non-flat triangle is also textured), so these synthetic cases are the
pipeline's test; test_drop_reasons and test_replay_frames check that against feature-census.txt.
"""
import struct
import unittest

from tests.gamedata import requires_file, work_path
from tests.test_hw import HwTestCase, wr
from tests.test_voodoo_fb import (TEX, buffers, fill, pixel, plain565, read_in, reg, setup,
                                  triangle)

M32 = 0xFFFFFFFF
M64 = 0xFFFFFFFFFFFFFFFF

# register byte offsets (register number * 4)
FBZCOLORPATH, FOGMODE, ALPHAMODE, FBZMODE = 0x104, 0x108, 0x10C, 0x110
ZACOLOR, CHROMAKEY, STIPPLE, COLOR0, COLOR1, FOGCOLOR = 0x130, 0x134, 0x140, 0x144, 0x148, 0x12C
FOGTABLE = 0x160
# iterated colour / Z / W start and gradient registers (register number * 4)
STARTR, STARTG, STARTB, STARTZ, STARTA, STARTW = 0x20, 0x24, 0x28, 0x2C, 0x30, 0x3C
DRDX, DGDX, DBDX, DZDX, DADX, DWDX = 0x40, 0x44, 0x48, 0x4C, 0x50, 0x5C
DRDY, DGDY, DBDY, DZDY, DADY, DWDY = 0x60, 0x64, 0x68, 0x6C, 0x70, 0x7C

DITHER4 = [0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5]


# --- the pipeline, restated from hardware-usage.md (the reference the C follows) --------------

def s32(v):
    v &= M32
    return v - (1 << 32) if v & 0x80000000 else v


def clamp8(v):
    return 0 if v < 0 else 255 if v > 255 else v


def argb(a, r, g, b):
    return (a & 0xFF, r & 0xFF, g & 0xFF, b & 0xFF)


def pack(c):
    return (c[0] & 0xFF) << 24 | (c[1] & 0xFF) << 16 | (c[2] & 0xFF) << 8 | (c[3] & 0xFF)


def all4(v):
    return (v, v, v, v)


def clz(v, bits):
    v &= (1 << bits) - 1
    if v == 0:
        return bits
    n = 0
    for i in range(bits - 1, -1, -1):
        if (v >> i) & 1:
            break
        n += 1
    return n


def compute_wfloat(iterw):
    iterw &= M64
    exp = clz(iterw, 64) - 16
    if exp < 0:
        return 0x0000
    if exp >= 16:
        return 0xFFFF
    return ((exp << 12) | ((iterw >> (35 - exp)) ^ 0x1FFF)) + 1


def clamped_z(iterz, fbzcp):
    iterz = s32(iterz)
    if fbzcp & (1 << 28):
        z = iterz >> 12
        return 0 if z < 0 else 0xFFFF if z > 0xFFFF else z
    r = (iterz & M32) >> 12
    if r == 0xFFFFF:
        return 0
    if r == 0x10000:
        return 0xFFFF
    return r & 0xFFFF


def clamped_w(iterw, fbzcp):
    if fbzcp & (1 << 28):
        w = s32(iterw >> 48)
        return 0 if w < 0 else 0xFF if w > 0xFF else w
    r = (iterw & M64) >> 48
    if r == 0xFFFF:
        return 0
    if r == 0x100:
        return 0xFF
    return r & 0xFF


def compute_depthval(fbz, fbzcp, wfloat, iterz, zacolor):
    iterz = s32(iterz)
    if fbz & (1 << 3):
        if not (fbz & (1 << 21)):
            result = wfloat
        elif iterz & 0xF0000000:
            result = 0x0000
        elif (iterz & 0x0FFFF000) == 0:
            result = 0xFFFF
        else:
            exp = clz(iterz & M32, 32) - 4
            return (((exp << 12) | (((iterz & M32) >> (15 - exp)) ^ 0x1FFF)) + 1)
    else:
        result = clamped_z(iterz, fbzcp)
    if fbz & (1 << 16):
        result += struct.unpack("<h", struct.pack("<H", zacolor & 0xFFFF))[0]
        result = 0 if result < 0 else 0xFFFF if result > 0xFFFF else result
    return result


def depth_test(fbz, dest, source):
    func = (fbz >> 5) & 7
    return [False, source < dest, source == dest, source <= dest, source > dest,
            source != dest, source >= dest, True][func]


def alpha_test(alpha, a, ref):
    func = (alpha >> 1) & 7
    return [False, a < ref, a == ref, a <= ref, a > ref, a != ref, a >= ref, True][func]


def chroma_key_test(c, key):
    return ((pack(c) ^ key) & 0xFFFFFF) != 0


def scale_add(inp, scale, other):
    out = []
    for i in range(4):
        out.append(clamp8(((inp[i] * scale[i]) >> 8) + other[i]))
    return tuple(out)


def scale2_add(inp, scale, other, scale2):
    out = []
    for i in range(4):
        out.append(clamp8((inp[i] * scale[i] + other[i] * scale2[i]) >> 8))
    return tuple(out)


def scale_imm(inp, scale):
    return tuple(clamp8((v * scale) >> 8) for v in inp)


def combine_color(cp, fbz, it, texel, iz, iw, color0, color1, key):
    """combine_color, returning (passed, argb) or (False, None) on a chroma/alpha-mask fail."""
    sel = cp & 3
    c_other = [it, texel, color1, (0, 0, 0, 0)][sel]
    c_other = list(c_other)
    if (fbz & 2) and not chroma_key_test(c_other, key):
        return False, None
    asel = (cp >> 2) & 3
    c_other[0] = [it[0], texel[0], color1[0], 0][asel]
    if (fbz & 0x2000) and (c_other[0] & 1) == 0:
        return False, None
    if (cp >> 7) & 1 == 0:
        c_local = list(it if (cp >> 4) & 1 == 0 else color0)
    else:
        c_local = list(it if not (texel[0] & 0x80) else color0)
    casel = (cp >> 5) & 3
    c_local[0] = [it[0], color0[0], clamped_z(iz, cp) >> 8, clamped_w(iw, cp)][casel]
    blend = [0, 0, 0, 0] if (cp & (1 << 8)) else list(c_other)
    blend[0] = 0 if (cp & (1 << 17)) else c_other[0]
    if (cp & (1 << 9)) or (cp & (1 << 18)):
        sub = list(c_local) if (cp & (1 << 9)) else [0, 0, 0, 0]
        sub[0] = c_local[0] if (cp & (1 << 18)) else 0
        blend = [blend[i] - sub[i] for i in range(4)]
    msel = (cp >> 10) & 7
    factor = list({1: c_local, 2: all4(c_other[0]), 3: all4(c_local[0]),
                   4: all4(texel[0]), 5: texel}.get(msel, (0, 0, 0, 0)))
    camsel = (cp >> 19) & 7
    factor[0] = {1: c_local[0], 3: c_local[0], 2: c_other[0], 4: texel[0]}.get(camsel, 0)
    if not (cp & (1 << 13)):
        factor[1] ^= 0xFF; factor[2] ^= 0xFF; factor[3] ^= 0xFF
    if not (cp & (1 << 22)):
        factor[0] ^= 0xFF
    addsel = (cp >> 14) & 3
    add = list({1: c_local, 2: all4(c_local[0])}.get(addsel, (0, 0, 0, 0)))
    add[0] = c_local[0] if ((cp >> 23) & 3) else 0
    factor = [f + 1 for f in factor]
    out = list(scale_add(blend, factor, add))
    if cp & (1 << 25):
        out[0] ^= 0xFF
    if cp & (1 << 16):
        out[1] ^= 0xFF; out[2] ^= 0xFF; out[3] ^= 0xFF
    return True, tuple(out)


def fog_entry(regs, e):
    v = regs.get(0x58 + (e >> 1), 0)
    if e & 1:
        return (v >> 24) & 0xFF, (v >> 16) & 0xFF
    return (v >> 8) & 0xFF, v & 0xFF


def apply_fogging(color, fbz, fog, fbzcp, wfloat, iz, iw, itera, fogcolor, zacolor, fogregs):
    fc = list(fogcolor)
    if fog & (1 << 5):
        if (fog >> 2) & 1 == 0:
            fc = [clamp8(fc[i] + color[i]) for i in range(4)]
    else:
        if fog & (1 << 1):
            fc = [0, 0, 0, 0]
        if not (fog & (1 << 2)):
            fc = [fc[i] - color[i] for i in range(4)]
        zalpha = (fog >> 3) & 3
        if zalpha == 0:
            fog_depth = wfloat
            if fbz & (1 << 16):
                fog_depth += struct.unpack("<h", struct.pack("<H", zacolor & 0xFFFF))[0]
                fog_depth = 0 if fog_depth < 0 else 0xFFFF if fog_depth > 0xFFFF else fog_depth
            blend, delta = fog_entry(fogregs, fog_depth >> 10)
            deltaval = (delta * ((fog_depth >> 2) & 0xFF)) >> 6
            deltaval >>= 4
            fogblend = blend + deltaval
        elif zalpha == 1:
            fogblend = itera
        elif zalpha == 2:
            fogblend = clamped_z(iz, fbzcp) >> 8
        else:
            fogblend = clamped_w(iw, fbzcp)
        fogblend += 1
        fc = list(scale_imm(fc, struct.unpack("<h", struct.pack("<H", fogblend & 0xFFFF))[0]))
        if (fog >> 2) & 1 == 0:
            fc = [clamp8(fc[i] + color[i]) for i in range(4)]
    fc[0] = color[0]
    return tuple(fc)


def expand565(px):
    return (0xFF, (px >> 11) << 3 | (px >> 13),
            ((px >> 5) & 0x3F) << 2 | ((px >> 9) & 3), (px & 0x1F) << 3 | ((px >> 2) & 7))


def blend_factor(code, other, sa, da):
    if code == 1:
        return all4(sa + 1)
    if code == 2:
        return tuple(v + 1 for v in other)
    if code == 3:
        return all4(da + 1)
    if code == 4:
        return all4(256)
    if code == 5:
        return all4(0x100 - sa)
    if code == 6:
        return tuple(0x100 - v for v in other)
    if code == 7:
        return all4(0x100 - da)
    if code == 15:
        ta = 0x100 - da
        return all4((sa if sa < ta else ta) + 1)
    return all4(0)


def alpha_blend(color, fbz, alpha, destpx, destdepth, prefog):
    dst = list(expand565(destpx))
    da, sa = 0xFF, color[0]
    if fbz & (1 << 18):
        da = destdepth & 0xFF
        dst[0] = da
    srccode, dstcode = (alpha >> 8) & 0xF, (alpha >> 12) & 0xF
    src_scale = list(blend_factor(srccode, tuple(dst), sa, da))
    src_scale[0] = 256 if ((alpha >> 16) & 0xF) == 4 else 0
    if dstcode == 15:
        dst_scale = [v + 1 for v in prefog]
    else:
        dst_scale = list(blend_factor(dstcode, color, sa, da))
    dst_scale[0] = 256 if ((alpha >> 20) & 0xF) == 4 else 0
    return scale2_add(color, src_scale, tuple(dst), dst_scale)


def dither565(fbz, x, y, c):
    r, g, b = c[1], c[2], c[3]
    if not (fbz & 0x100):
        return (r >> 3) << 11 | (g >> 2) << 5 | (b >> 3)
    d = DITHER4[(y & 3) * 4 + (x & 3)]   # the board never sets the 2x2 selector (bit 11)
    return ((((r << 1) - (r >> 4) + (r >> 7) + d) >> 4) << 11 |
            (((g << 2) - (g >> 4) + (g >> 6) + d) >> 4) << 5 |
            (((b << 1) - (b >> 4) + (b >> 7) + d) >> 4))


def stipple_test(fbz, stip, x, y, step):
    """Returns (drawn, new_stipple) for the `step`-th pixel of a scanline (0-based)."""
    if (fbz >> 12) & 1 == 0:
        for _ in range(step + 1):
            stip = ((stip >> 1) | (stip << 31)) & M32
        return s32(stip) < 0, stip
    return (stip >> (((y & 3) << 3) | (~x & 7))) & 1 == 1, stip


class Regs(dict):
    pass


def pix_model(r, x, y, color, iz, iw, texel=(0, 0, 0, 0), has_texel=0, destpx=0, destdepth=0,
              stipstep=0):
    """The whole pipeline for one pixel, from the register map `r`: returns (drawn, rgb565 or
    None, depthval or None)."""
    fbz, cp = r.get(0x44, 0), r.get(0x41, 0)
    alpha, fog = r.get(0x43, 0), r.get(0x42, 0)
    if fbz & 4:
        drawn, _ = stipple_test(fbz, r.get(0x50, 0), x, y, stipstep)
        if not drawn:
            return False, None, None
    wfloat = compute_wfloat(iw)
    depthval = compute_depthval(fbz, cp, wfloat, iz, r.get(0x4C, 0))
    if fbz & 0x10:
        source = (r.get(0x4C, 0) & 0xFFFF) if (fbz & (1 << 20)) else depthval
        if not depth_test(fbz, destdepth, source):
            return False, None, None
    ok, col = combine_color(cp, fbz, color, texel, iz, iw, expand_c(r.get(0x51, 0)),
                            expand_c(r.get(0x52, 0)), r.get(0x4D, 0))
    if not ok:
        return False, None, None
    if (alpha & 1) and not alpha_test(alpha, col[0], (alpha >> 24) & 0xFF):
        return False, None, None
    prefog = col
    if fog & 1:
        col = apply_fogging(col, fbz, fog, cp, wfloat, iz, iw, color[0], expand_c(r.get(0x4B, 0)),
                            r.get(0x4C, 0), r)
    if alpha & 0x10:
        col = alpha_blend(col, fbz, alpha, destpx, destdepth, prefog)
    rgb = dither565(fbz, x, y, col) if (fbz & 0x200) else None
    depth = (col[0] if (fbz & (1 << 18)) else depthval) if (fbz & 0x400) else None
    return True, rgb, depth


def expand_c(v):
    return ((v >> 24) & 0xFF, (v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF)


# --- driving the pipeline --------------------------------------------------------------------

def pixcmd(x, y, color, iz, iw, texel=(0, 0, 0, 0), has_texel=0):
    a, rr, g, b = color
    t = texel
    return (f"pix {x & M32:X} {y & M32:X} {rr & M32:X} {g & M32:X} {b & M32:X} {a & M32:X} "
            f"{iz & M32:X} {iw & M64:X} {t[1] & M32:X} {t[2] & M32:X} {t[3] & M32:X} "
            f"{t[0] & M32:X} {has_texel:X}")


class PixTest(HwTestCase):
    """The per-stage pipeline tests, drawing one pixel at a time into the front buffer (draw
    buffer 0) and reading it, or the aux buffer, back. The front buffer is filled first so
    every pixel is known."""

    def base(self, dest=0, depth=0):
        # layout, the front/back/aux buffers filled so reads are defined, draw buffer = front
        return setup() + buffers(dest, 0, depth)

    def drawn(self, out):
        return [int(v[0]) for v in out.all("pix")]

    def one(self, regmap, px, iz=0, iw=0, color=(0, 0, 0, 0), texel=(0, 0, 0, 0), has_texel=0,
            dest=0, depth=0, fbz_read=0):
        """Set the registers, draw one pixel at (px) through the pipeline, and read it (and the
        aux pixel) back; returns (drawn, colour565, depth565)."""
        cmds = self.base(dest, depth)
        for off, v in sorted(regmap.items()):
            cmds.append(reg(off * 4, v))
        cmds += ["pixsetup", pixcmd(px[0], px[1], color, iz, iw, texel, has_texel)]
        cmds += read_in(0, px[0], px[1]) + read_in(2, px[0], px[1])
        out, _ = self.drive(cmds)
        drawn = self.drawn(out)[0]
        got = self.rds(out)
        return drawn, got[0], got[1]

    def test_depth_compare(self):
        """Each of the 8 depth functions, with the depth source from Z (clamped_z) against a
        destination the aux buffer holds; a pass writes colour and the depth, a fail writes
        nothing."""
        dest_depth = 0x4000
        iz = 0x2000 << 12  # clamped_z with no clamp: iz >> 12
        source = clamped_z(iz, 0)
        for func in range(8):
            with self.subTest(func=func):
                r = Regs({0x44: 0x200 | 0x400 | 0x10 | (func << 5),  # rgb+aux mask, depth, func
                          0x41: 0x2, 0x52: 0x00345678})
                drawn, col, dep = self.one(r, (7, 5), iz=iz, depth=dest_depth)
                want = depth_test(r[0x44], dest_depth, source)
                self.assertEqual(bool(drawn), want)
                if want:
                    self.assertEqual(dep, source)

    def test_w_buffer(self):
        """With fbzMode bit 3 (W buffer) the depth value is the W pseudo-float of the iterated
        W, not Z; an always-pass write stores it in the aux buffer."""
        iw = (0x12345 << 2) << 16
        r = Regs({0x44: 0x200 | 0x400 | 0x10 | (7 << 5) | (1 << 3), 0x41: 0x2, 0x52: 0x00FFFFFF})
        drawn, col, dep = self.one(r, (3, 2), iw=iw)
        self.assertEqual(drawn, 1)
        self.assertEqual(dep, compute_wfloat(iw))

    def test_depth_bias(self):
        """fbzMode bit 16 adds the signed low half of zaColor to the depth value, clamped."""
        iz = 0x0100 << 12
        for za in (0x0050, 0xFFF0):  # a positive and a negative (two's complement) bias
            with self.subTest(za=za):
                r = Regs({0x44: 0x200 | 0x400 | 0x10 | (7 << 5) | (1 << 16), 0x41: 0x2,
                          0x4C: za, 0x52: 0x00ABCDEF})
                drawn, col, dep = self.one(r, (4, 4), iz=iz)
                self.assertEqual(dep, compute_depthval(r[0x44], 0x2, 0, iz, za))

    def test_chroma_key(self):
        """A pixel whose c_other RGB equals chromaKey (non-range) is discarded; any other draws.
        c_other here is color1 (rgbselect 2)."""
        key = 0x00123456
        r = Regs({0x44: 0x200 | 0x2, 0x41: 0x2, 0x4D: key})
        for c1, want in ((0x00123456, False), (0x00123457, True)):
            with self.subTest(c1=c1):
                rr = Regs(r); rr[0x52] = c1
                drawn, col, _ = self.one(rr, (6, 6))
                self.assertEqual(bool(drawn), want)
                if want:
                    self.assertEqual(col, plain565(c1))

    def test_stipple(self):
        """The pattern form (fbzMode bit 12): bit ((y&3)<<3 | (~x&7)) of the stipple register
        decides each pixel."""
        stip = 0xA5A5F00F
        r = Regs({0x44: 0x200 | 0x4 | (1 << 12), 0x41: 0x2, 0x50: stip, 0x52: 0x00808080})
        for x, y in ((0, 0), (7, 0), (3, 1), (5, 2), (8, 0)):
            with self.subTest(x=x, y=y):
                drawn, _, _ = self.one(r, (x, y))
                want, _ = stipple_test(r[0x44], stip, x, y, 0)
                self.assertEqual(bool(drawn), want)

    def test_alpha_test(self):
        """Each of the 8 alpha functions against alphaRef, on the combined alpha (here the
        iterated alpha, cc_aselect 0)."""
        ref = 0x80
        for func in range(8):
            for a in (0x40, 0x80, 0xC0):
                with self.subTest(func=func, a=a):
                    r = Regs({0x44: 0x200, 0x41: 0x2, 0x43: 1 | (func << 1) | (ref << 24),
                              0x52: 0x00102030})
                    drawn, _, _ = self.one(r, (2, 2), color=argb(a, 0, 0, 0))
                    self.assertEqual(bool(drawn), alpha_test(r[0x43], a, ref))

    def test_colour_combine(self):
        """A table of fbzColorPath settings against the restated combine: each colour select,
        zero-other, subtract-local, each multiply factor, reverse, add-local and invert."""
        it = argb(0x80, 0x10, 0x20, 0x30)
        color0, color1 = 0x00405060, 0x00708090
        cases = [
            0x00000002,              # select color1, pass through
            0x00000000,              # select iterated RGB
            0x00000102,              # zero other (bit 8)
            0x00000202,              # sub c_local (bit 9), c_local = iterated
            0x00000402,              # mselect 1: c_local
            0x00000802,              # mselect 2: a_other
            0x00000C02,              # mselect 3: a_local
            0x00002002,              # reverse blend (bit 13)
            0x00004002,              # add c_local (bits 14-15 = 1)
            0x00008002,              # add a_local (bits 14-15 = 2)
            0x00010002,              # invert RGB (bit 16)
        ]
        for cp in cases:
            with self.subTest(cp=hex(cp)):
                r = Regs({0x44: 0x200, 0x41: cp, 0x51: color0, 0x52: color1})
                drawn, col, _ = self.one(r, (1, 1), color=it)
                ok, want = combine_color(cp, 0x200, it, (0, 0, 0, 0), 0, 0,
                                         expand_c(color0), expand_c(color1), 0)
                self.assertTrue(ok)
                self.assertEqual((bool(drawn), col), (True, dither565(0x200, 1, 1, want)))

    def test_alpha_blend(self):
        """Each source/destination blend factor the census names, plus the source saturate,
        blended against a known destination pixel."""
        dest_color = 0x00204060           # the front buffer is filled with this (no dither)
        destpx = plain565(dest_color)     # so the destination 5-6-5 pixel is its plain 5-6-5
        src = argb(0x60, 0xA0, 0x40, 0x80)
        factors = [0, 1, 2, 3, 4, 5, 6, 7, 15]
        for sf in factors:
            for df in (0, 1, 2, 3, 4, 5, 6, 7, 15):
                with self.subTest(sf=sf, df=df):
                    alpha = 0x10 | (sf << 8) | (df << 12)
                    r = Regs({0x44: 0x200, 0x41: 0x0, 0x43: alpha})
                    # colorpath 0 selects iterated RGB so the combined colour is `src`
                    drawn, col, _ = self.one(r, (9, 9), color=src, dest=dest_color)
                    ok, combined = combine_color(0x0, 0x200, src, (0, 0, 0, 0), 0, 0,
                                                 (0, 0, 0, 0), (0, 0, 0, 0), 0)
                    want = alpha_blend(combined, 0x200, alpha, destpx, 0, combined)
                    self.assertEqual((bool(drawn), col), (True, dither565(0x200, 9, 9, want)))

    def test_fog_table(self):
        """The fog table: fogTable builds a 64-entry ramp; the fog blend of the iterated W's
        pseudo-float lerps the pixel toward fogColor (fog_mult and fog_add clear)."""
        fogregs = {0x58 + i: (i * 0x01010101) & 0xFFFFFFFF for i in range(32)}
        fogcolor = 0x00204060
        iw = (0x0030 << 2) << 16
        r = Regs({0x44: 0x200, 0x41: 0x0, 0x42: 1, 0x4B: fogcolor})
        r.update(fogregs)
        color = argb(0xFF, 0xC0, 0x80, 0x40)
        drawn, col, _ = self.one(r, (0, 3), color=color)
        ok, combined = combine_color(0x0, 0x200, color, (0, 0, 0, 0), 0, 0,
                                     (0, 0, 0, 0), (0, 0, 0, 0), 0)
        want = apply_fogging(combined, 0x200, 1, 0x0, compute_wfloat(iw), 0, iw, combined[0],
                             expand_c(fogcolor), 0, r)
        self.assertEqual((bool(drawn), col), (True, dither565(0x200, 0, 3, want)))

    def test_write_masks(self):
        """fbzMode bit 9 (RGB) and bit 10 (aux) gate the two writes independently: RGB mask off
        writes only the depth; aux mask off writes only the colour."""
        iz = 0x0321 << 12
        # aux only: colour unchanged (reads the fill 0x00AA55), depth written
        r = Regs({0x44: 0x400 | 0x10 | (7 << 5), 0x41: 0x2, 0x52: 0x00FFFFFF})
        drawn, col, dep = self.one(r, (5, 5), iz=iz, dest=0x00AA55)
        self.assertEqual((bool(drawn), col, dep), (True, plain565(0x00AA55), clamped_z(iz, 0x2)))
        # rgb only: depth unchanged (reads the fill 0x6000), colour written
        r = Regs({0x44: 0x200 | 0x10 | (7 << 5), 0x41: 0x2, 0x52: 0x00345678})
        drawn, col, dep = self.one(r, (5, 6), iz=iz, depth=0x6000)
        self.assertEqual((bool(drawn), col, dep), (True, plain565(0x00345678), 0x6000))


class SetupTest(HwTestCase):
    """The triangle set-up the pipeline consumes: the iterated colour at a pixel and the
    sub-pixel adjustment, driven as whole triangles and read back."""

    def tri_regs(self, cmds):
        return cmds

    def gouraud_cmds(self, verts, starts, grads, cp=0x0, subpixel=False, pixels=()):
        """A Gouraud triangle: colour starts (r,g,b,a at register STARTR..) and gradients
        (dRdX.., dRdY..), colorpath selecting iterated RGB."""
        cp |= (1 << 26) if subpixel else 0
        cmds = setup() + fill(0)
        cmds += [reg(FBZMODE, 0x200), reg(FBZCOLORPATH, cp)]
        (sr, sg, sb, sa) = starts
        (drdx, dgdx, dbdx, dadx, drdy, dgdy, dbdy, dady) = grads
        cmds += [reg(STARTR, sr & M32), reg(STARTG, sg & M32), reg(STARTB, sb & M32),
                 reg(STARTA, sa & M32),
                 reg(DRDX, drdx & M32), reg(DGDX, dgdx & M32), reg(DBDX, dbdx & M32),
                 reg(DADX, dadx & M32), reg(DRDY, drdy & M32), reg(DGDY, dgdy & M32),
                 reg(DBDY, dbdy & M32), reg(DADY, dady & M32)]
        for i, (x, y) in enumerate(verts):
            cmds += [reg(0x008 + 8 * i, x & M32), reg(0x00C + 8 * i, y & M32)]
        cmds += [reg(0x080, 0)]  # triangleCMD
        cmds += [reg(0x114, 0)] + [pixel(x, y) for x, y in pixels]  # lfbMode 0, read front
        return cmds

    def iter_color(self, ax, ay, x, y, starts, grads, cp, subpixel):
        """The clamped iterated colour at (x, y), the Python twin of voodoo_fb.c's set-up."""
        sr, sg, sb, sa = (s32(v << 8) >> 8 for v in starts)  # sext24
        drdx, dgdx, dbdx, dadx, drdy, dgdy, dbdy, dady = (s32(v << 8) >> 8 for v in grads)
        if subpixel:
            dxs, dys = 8 - (ax & 15), 8 - (ay & 15)
            sr = s32(sr + ((dys * drdy + dxs * drdx) >> 4))
            sg = s32(sg + ((dys * dgdy + dxs * dgdx) >> 4))
            sb = s32(sb + ((dys * dbdy + dxs * dbdx) >> 4))
            sa = s32(sa + ((dys * dady + dxs * dadx) >> 4))
        dx, dy = x - (ax >> 4), y - (ay >> 4)

        def comp(start, gx, gy):
            return iter_clamp(s32(s32(start + dy * gy + dx * gx) << 8), cp)
        return (comp(sa, dadx, dady), comp(sr, drdx, drdy), comp(sg, dgdx, dgdy),
                comp(sb, dbdx, dbdy))

    def test_gouraud(self):
        """A Gouraud triangle: the colour at an interior pixel is the iterated start plus the
        gradients, clamped, and dithered (bit 8 off here, so plain 5-6-5)."""
        verts = [(0, 0), (0x400, 0), (0, 0x400)]  # (0,0),(64,0),(0,64) in 12.4
        starts = (0x010000, 0x020000, 0x030000, 0x000000)  # r,g,b start (.12): 16, 32, 48
        grads = (0x001000, 0x002000, 0x000800, 0, 0x000800, 0x001000, 0x000400, 0)
        pts = [(2, 3), (10, 5), (1, 1)]
        cmds = self.gouraud_cmds(verts, starts, grads, cp=0x0, pixels=pts)
        out, _ = self.drive(cmds)
        got = self.rds(out)
        for (x, y), g in zip(pts, got):
            want = self.iter_color(0, 0, x, y, starts, grads, 0x0, False)
            self.assertEqual(g, dither565(0x200, x, y, want), (x, y))

    def test_subpixel_adjust(self):
        """A float triangle whose vertex A sits at x.5, y.25 starts its iterated colour at the
        adjusted value (fbzColorPath bit 26): the starts are shifted by 8-(ax&15), 8-(ay&15)."""
        ax, ay = (5 << 4) | 8, (3 << 4) | 4   # x.5, y.25 in 12.4
        verts = [(ax, ay), (ax + 0x400, ay), (ax, ay + 0x400)]
        starts = (0x010000, 0x018000, 0x020000, 0)  # r 16, g 24, b 32
        # small per-X gradients, large per-Y gradients: on vertex A's own row (dy = 0) nothing
        # clamps, yet the 0.25-pixel Y sub-pixel shift moves each start by 8 (dys * dYgrad >> 4)
        grads = (0x002000, 0x002000, 0x002000, 0, 0x020000, 0x020000, 0x020000, 0)
        pts = [(10, 3), (20, 3)]
        for sub in (True, False):
            with self.subTest(subpixel=sub):
                cmds = self.gouraud_cmds(verts, starts, grads, cp=0x0, subpixel=sub, pixels=pts)
                out, _ = self.drive(cmds)
                got = self.rds(out)
                for (x, y), g in zip(pts, got):
                    want = self.iter_color(ax, ay, x, y, starts, grads, 0x0, sub)
                    self.assertEqual(g, dither565(0x200, x, y, want), (x, y, sub))
        # the two must differ somewhere, or the test proves nothing
        plain = self.rds(self.drive(self.gouraud_cmds(verts, starts, grads, 0x0, False, pts))[0])
        adj = self.rds(self.drive(self.gouraud_cmds(verts, starts, grads, 0x0, True, pts))[0])
        self.assertNotEqual(plain, adj)


def iter_clamp(iter_, fbzcp):
    u = (iter_ & M32) >> 20
    if fbzcp & (1 << 28):
        return 255 if u > 255 else u
    if u == 0xFFF:
        return 0
    if u == 0x100:
        return 0xFF
    return u & 0xFF


# --- the drop reasons and the replay floor, from feature-census.txt ---------------------------

# the DROP_ reasons (hw.h order); the pipeline reasons Task 6 implements and the texture/LFB
# reasons that remain
REASONS = ["subpixel", "gouraud", "color_combine", "chroma", "stipple", "depth", "alpha_mask",
           "aux_write", "alpha_test", "alpha_blend", "fog", "tmus_disabled", "tmu_off",
           "perspective", "trilinear", "mipmap", "bilinear", "tex_format", "tex_combine",
           "lfb_mode", "no_buffer"]
PIPELINE = {"subpixel", "gouraud", "color_combine", "chroma", "stipple", "depth", "alpha_mask",
            "aux_write", "alpha_test", "alpha_blend", "fog"}
# the still-unimplemented bits after Task 6 (texture path + LFB path), by bit number
UNIMPL_BITS = {11, 12, 13, 14, 15, 16, 17, 18,   # tmus_disabled..tex_combine (textures)
               19,                                # lfb_mode
               21, 22, 23, 24, 25}                # the CENSUS_LFB_* bits
BOOT_SETTLED = 522


class DropReasonsTest(HwTestCase):
    """The capability rule now drops only the texture path. A triangle needing a pipeline
    feature (depth, alpha blend, ...) but no texture is drawn, not counted; a textured triangle
    needing an unimplemented texture feature is counted under its reason and flags its
    buffers."""

    RAMP = [(0, 0), (0x240, 0), (0, 0x240)]
    RGB565_LOCAL = 0x08241A00
    TEXMODE, TLOD, TEXBASE = 0x300, 0x304, 0x30C

    def dropcounts(self, cmds):
        out, _ = self.drive(cmds + ["dropped"])
        return [int(n) for n in out.all("dropped")[0]]

    def test_pipeline_features_no_longer_drop(self):
        """A non-textured triangle enabling the chroma key, the alpha mask, the depth test,
        alpha test, fog and alpha blending with an aux write draws; no drop reason is counted
        (the reasons that no longer exist are gone)."""
        before = setup() + buffers(0x204080, 0x408020, 0x5555)
        modes = [reg(ALPHAMODE, 0x10 | 1 | (7 << 1)), reg(FOGMODE, 1), reg(CHROMAKEY, 0),
                 reg(ZACOLOR, 0)]
        fbz = 0x200 | 0x400 | 0x10 | (7 << 5) | 0x2 | 0x2000  # rgb+aux+depth+chroma+alpha mask
        draw = triangle(self.RAMP, 0x808080, fbz=fbz, colorpath=0x2)
        counts = self.dropcounts(before + modes + draw)
        self.assertEqual(counts, [0] * len(REASONS))

    def test_textured_reason_still_drops(self):
        """A textured triangle needing trilinear filtering (textureMode bit 30, the one texture
        feature still unimplemented) is counted under 'trilinear' and flags its buffer; with an
        aux write (fbzMode bit 10) it flags the aux buffer too, so reads of both stop."""
        before = setup() + buffers(0x204080, 0x408020, 0x5555)
        modes = [reg(self.TLOD, 0), reg(self.TEXBASE, 0), wr(4, TEX, 0x22221111),
                 reg(self.TEXMODE, self.RGB565_LOCAL | (1 << 30))]
        draw = triangle(self.RAMP, 0x808080, fbz=0x200 | 0x400, colorpath=0x08000001)
        cmds = before + modes + draw
        counts = self.dropcounts(cmds)
        self.assertEqual(counts[REASONS.index("trilinear")], 1)
        self.assertEqual(sum(counts), 1)
        # draw buffer 0 (front) and the aux buffer (fbzMode bit 10) hold dropped drawing; the
        # back buffer (the other colour buffer) still reads
        self.stops(cmds + read_in(0, 40, 40), "does not render")
        self.stops(cmds + read_in(2, 40, 40), "does not render")
        self.assertEqual(self.rds(self.drive(cmds + read_in(1, 40, 40))[0]),
                         [plain565(0x408020)])

    def test_no_buffer_still_drops(self):
        """A triangle for draw buffer 2 or 3 is counted under 'no_buffer' and writes nothing."""
        before = setup() + buffers(0x204080, 0x408020, 0x5555)
        draw = triangle(self.RAMP, 0x808080, fbz=0x8200, colorpath=0x2)
        counts = self.dropcounts(before + draw)
        self.assertEqual(counts, [int(r == "no_buffer") for r in REASONS])


@requires_file("mame", "m3-facts", "feature-census.txt")
class ReplayFloorTest(HwTestCase):
    """The exact-frame floor after Task 6, computed from feature-census.txt (runtime/main/
    trace.c's per-frame draw masks), never typed in. Every frame that is not fully drawable
    needs a feature Task 6 does not implement (textures or the movie's LFB writes), so the
    pipeline is complete; the floor is the count of frames with no such feature."""

    @staticmethod
    def frames():
        rows = []
        with open(work_path("mame", "m3-facts", "feature-census.txt"), encoding="ascii") as fh:
            for line in fh:
                p = line.split()
                if p and p[0] == "frame":
                    rows.append((int(p[1]), int(p[9], 16), int(p[10], 16)))
        return rows

    def test_every_remaining_drop_is_texture_or_movie(self):
        """No frame is non-drawable because of a pipeline feature alone: every set bit of every
        frame's triangle/LFB mask that Task 6 was meant to implement is accompanied by a
        texture or LFB bit (the mask was captured before Task 6, so the pipeline bits are
        present, but the frame still needs an unimplemented feature)."""
        rows = self.frames()
        self.assertTrue(rows)
        for num, tmask, lmask in rows:
            mask = tmask | lmask
            if mask == 0:
                continue
            self.assertTrue(any((mask >> b) & 1 for b in UNIMPL_BITS),
                            f"frame {num} mask 0x{mask:08X} needs only pipeline features")

    def test_floor_computed_from_census(self):
        """The floor: frames from where the picture settles whose census features are all
        implemented after Task 6 (no texture or LFB bit). Because every non-flat frame is also
        textured, this equals the frames already drawable (mask 0) — the floor does not rise in
        this capture, which is correct (textures are Task 7, the movie Task 8)."""
        rows = self.frames()
        after6 = sum(1 for num, t, l in rows
                     if num >= BOOT_SETTLED and not any(((t | l) >> b) & 1 for b in UNIMPL_BITS))
        already = sum(1 for num, t, l in rows if num >= BOOT_SETTLED and (t | l) == 0)
        self.assertGreater(after6, 0)
        self.assertEqual(after6, already)


if __name__ == "__main__":
    unittest.main()
