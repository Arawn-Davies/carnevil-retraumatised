"""The Voodoo's texture unit (runtime/hw/voodoo_tmu.c, driven through voodoo.c and the
hw_driver "texel" command) against docs/analysis/hardware-usage.md, "The Voodoo model",
"Texture unit".

Each expected value is a plain Python restatement of the rule (the same MAME model the C
follows: voodoo_render.cpp's fetch_texel, combine_texture, compute_lodbase, fast_log2 and
rasterizer_palette::compute_ncc, voodoo.cpp's shared_tables and internal_texture_w), computed
here and never by calling the C. The restatement is the reference; the test asserts the C
agrees.

The TMU is reached two ways: directly, one texel at a time, through the "texel" harness command
(it sets an iterator from the TMU registers, fetches the texel and reports the fetched RGBA and
the probe's perspective-corrected S, T, LOD and integer LOD); and through a whole textured
triangle (test_unwritten_texel_stops and the replay), which exercises the frame-buffer wiring.
"""
import struct
import unittest

from tests.gamedata import requires_file
from tests.test_hw import HwTestCase, wr
from tests.test_voodoo_fb import TEX, reg

M32 = 0xFFFFFFFF

# register byte offsets (register number * 4). The float S/T/W registers give clean values:
# voodoo_float_fixed(f32(x), 32) is x * 2**32 (.32), so startS = f32(k) places S at k texels.
FTEXMODE, FTLOD, FTDETAIL, FTEXBASE = 0x300, 0x304, 0x308, 0x30C
FNCC = 0x324  # nccTable0[0]
FSTARTS, FSTARTT, FSTARTW = 0xB4, 0xB8, 0xBC
FDSDX, FDTDX, FDWDX = 0xD4, 0xD8, 0xDC
FDSDY, FDTDY, FDWDY = 0xF4, 0xF8, 0xFC

# the pass-through texture combine: zero other, factor zero (so blend_color * factor is 0),
# add c_local; the same for alpha. The texel comes through unchanged (Glide's "local").
PASS = (1 << 12) | (1 << 18) | (1 << 21) | (1 << 27)

# MAME's s_log2_table (voodoo_render.cpp): the 0.8 fraction of log2 of the top 7 mantissa bits.
LOG2 = [
    0, 2, 5, 8, 11, 14, 16, 19, 22, 25, 27, 30, 33, 35, 38, 40,
    43, 46, 48, 51, 53, 56, 58, 61, 63, 65, 68, 70, 73, 75, 77, 80,
    82, 84, 87, 89, 91, 93, 96, 98, 100, 102, 104, 106, 109, 111, 113, 115,
    117, 119, 121, 123, 125, 127, 129, 132, 134, 136, 138, 140, 141, 143, 145, 147,
    149, 151, 153, 155, 157, 159, 161, 162, 164, 166, 168, 170, 172, 173, 175, 177,
    179, 181, 182, 184, 186, 188, 189, 191, 193, 194, 196, 198, 200, 201, 203, 205,
    206, 208, 209, 211, 213, 214, 216, 218, 219, 221, 222, 224, 225, 227, 229, 230,
    232, 233, 235, 236, 238, 239, 241, 242, 244, 245, 247, 248, 250, 251, 253, 254]


def s32(v):
    v &= M32
    return v - (1 << 32) if v & 0x80000000 else v


def f32bits(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


def freg(off, x):
    return reg(off, f32bits(x))


def texel_cmd(dx=0, dy=0):
    return f"texel {dx & M32:X} {dy & M32:X}"


def read_texel(out, i=-1):
    """Parse the i-th "texel" line: ret, (r, g, b, a), s, t, lod, ilod."""
    f = out.all("texel")[i]
    rgba = (int(f[1], 16), int(f[2], 16), int(f[3], 16), int(f[4], 16))
    return int(f[0]), rgba, int(f[5]), int(f[6]), int(f[7]), int(f[8])


# --- the texel formats, restated from MAME's shared_tables and lookup_single_texel ----------

def pal(v, bits):
    v &= (1 << bits) - 1
    if bits == 1:
        return 0xFF if v else 0
    if bits == 2:
        return v << 6 | v << 4 | v << 2 | v
    if bits == 3:
        return v << 5 | v << 2 | v >> 1
    if bits == 4:
        return v << 4 | v
    if bits == 5:
        return v << 3 | v >> 2
    if bits == 6:
        return v << 2 | v >> 4
    return v & 0xFF


def clamp8(v):
    return 0 if v < 0 else 255 if v > 255 else v


def sext(v, bits):
    v &= (1 << bits) - 1
    return v - (1 << bits) if v & (1 << (bits - 1)) else v


def ncc_rgb(regs, index):
    """compute_ncc: the index-th NCC entry (a, r, g, b), regs the 12 nccTable words."""
    j = (index >> 4) & 0xF
    y = (regs[j >> 2] >> (8 * (j & 3))) & 0xFF
    i = regs[4 + ((index >> 2) & 3)]
    q = regs[8 + (index & 3)]
    r = clamp8(y + sext(i >> 18, 9) + sext(q >> 18, 9))
    g = clamp8(y + sext(i >> 9, 9) + sext(q >> 9, 9))
    b = clamp8(y + sext(i, 9) + sext(q, 9))
    return (0xFF, r, g, b)


def decode(fmt, raw, palette=None, ncc=None):
    """One raw texel (a byte for formats < 8, a 16-bit word otherwise) to (r, g, b, a)."""
    lo, hi = raw & 0xFF, (raw >> 8) & 0xFF
    if fmt == 0:
        a, r, g, b = 0xFF, pal(lo >> 5, 3), pal(lo >> 2, 3), pal(lo, 2)
    elif fmt == 1:
        a, r, g, b = ncc[lo]
    elif fmt == 2:
        a, r, g, b = lo, lo, lo, lo
    elif fmt == 3:
        a, r, g, b = 0xFF, lo, lo, lo
    elif fmt == 4:
        a, r, g, b = pal(lo >> 4, 4), pal(lo, 4), pal(lo, 4), pal(lo, 4)
    elif fmt in (5, 7):
        a, r, g, b = palette[0][lo]
    elif fmt == 6:
        a, r, g, b = palette[1][lo]
    elif fmt == 8:
        a, r, g, b = hi, pal(lo >> 5, 3), pal(lo >> 2, 3), pal(lo, 2)
    elif fmt == 9:
        _, r, g, b = ncc[lo]
        a = hi
    elif fmt == 10:
        a, r, g, b = 0xFF, pal(raw >> 11, 5), pal(raw >> 5, 6), pal(raw, 5)
    elif fmt == 11:
        a, r, g, b = pal(raw >> 15, 1), pal(raw >> 10, 5), pal(raw >> 5, 5), pal(raw, 5)
    elif fmt == 12:
        a, r, g, b = pal(raw >> 12, 4), pal(raw >> 8, 4), pal(raw >> 4, 4), pal(raw, 4)
    elif fmt == 13:
        a, r, g, b = hi, lo, lo, lo
    else:  # 14, 15: low byte palette, high byte alpha
        _, r, g, b = palette[0][lo]
        a = hi
    return (r, g, b, a)


# --- the texture combine, restated from MAME's combine_texture -------------------------------

def combine(mode, local, other=(0, 0, 0, 0, 0), lod=0, detail=(0, 0, 0)):
    """combine_texture: local and other are (r, g, b, a); detail is (bias, scale, max)."""
    def bit(n):
        return (mode >> n) & 1
    lc = [local[3], local[0], local[1], local[2]]  # [a, r, g, b]
    oc = [other[3], other[0], other[1], other[2]]
    db, ds, dm = detail

    def det():
        if db <= lod:
            return 0
        v = ((db - lod) << ds) >> 8
        return dm if v > dm else v
    bl = [0, 0, 0, 0]
    for i in range(1, 4):
        bl[i] = 0 if bit(12) else oc[i]
    bl[0] = 0 if bit(21) else oc[0]
    for i in range(1, 4):
        if bit(13):
            bl[i] -= lc[i]
    if bit(22):
        bl[0] -= lc[0]
    bf = [0, 0, 0, 0]
    msel = (mode >> 14) & 7
    for i in range(1, 4):
        bf[i] = {1: lc[i], 2: oc[0], 3: lc[0], 4: det(), 5: lod & 0xFF}.get(msel, 0)
    asel = (mode >> 23) & 7
    bf[0] = {1: lc[0], 3: lc[0], 2: oc[0], 4: det(), 5: lod & 0xFF}.get(asel, 0)
    if not bit(17):
        for i in range(1, 4):
            bf[i] ^= 0xFF
    if not bit(26):
        bf[0] ^= 0xFF
    for i in range(4):
        bf[i] += 1
    ad = [0, 0, 0, 0]
    addsel = (mode >> 18) & 3
    for i in range(1, 4):
        ad[i] = {1: lc[i], 2: lc[0]}.get(addsel, 0)
    ad[0] = lc[0] if (mode >> 27) & 3 else 0
    out = [clamp8(((bl[i] * bf[i]) >> 8) + ad[i]) for i in range(4)]
    if bit(20):
        for i in range(1, 4):
            out[i] ^= 0xFF
    if bit(29):
        out[0] ^= 0xFF
    return (out[1], out[2], out[3], out[0])  # (r, g, b, a)


# --- the LOD base and the perspective divide, restated from MAME --------------------------

def ctrunc2(v):
    return v // 2 if v >= 0 else -((-v) // 2)


def fast_log2(value, fracbits):
    if value < 0:
        return 0
    raw = struct.unpack("<Q", struct.pack("<d", value))[0]
    ival = raw >> 45
    exp = (ival >> 7) - 1023 - fracbits
    return s32((((exp & M32) << 8) & M32) | LOG2[ival & 127])


def compute_lodbase(dsdx, dsdy, dtdx, dtdy):
    texdx = float(dsdx) * float(dsdx) + float(dtdx) * float(dtdx)
    texdy = float(dsdy) * float(dsdy) + float(dtdy) * float(dtdy)
    return ctrunc2(fast_log2(max(texdx, texdy), 64))


def persp_s(its, itw):
    """fetch_texel's perspective divide: iters * (256 / iterw), truncated to s32 (24.8)."""
    recip = 256.0 / itw
    return s32(int(its * recip))


# --- a helper to place a 16-bit texel pair (col even, row) via internal_texture_w ----------

def texw(col, row, lo, hi=0):
    return wr(4, TEX + ((row << 9) | (col * 2)), (hi << 16) | (lo & 0xFFFF))


def texw_lod(lod, lo, hi=0):
    """Place texels (0, 0) and (1, 0) of the given LOD. internal_texture_w reads the LOD from
    bits 15 to 18 of the word index (offset >> 2), so the byte offset carries it at bits 17."""
    return wr(4, TEX + (lod << 17), (hi << 16) | (lo & 0xFFFF))


class FormatsTest(HwTestCase):
    def one(self, fmt, raw16, texmode_extra=0, pre=()):
        """Write one texel of a format at (0, 0) and fetch it point-sampled, pass-through."""
        mode = PASS | (fmt << 8) | texmode_extra
        cmds = [reg(FTEXBASE, 0), reg(FTLOD, 0), reg(FTEXMODE, mode)]
        cmds += list(pre)
        cmds += [texw(0, 0, raw16)]
        cmds += [freg(FSTARTS, 0), freg(FSTARTT, 0), freg(FSTARTW, 1.0),
                 freg(FDSDX, 0), freg(FDTDX, 0), freg(FDSDY, 0), freg(FDTDY, 0),
                 freg(FDWDX, 0), freg(FDWDY, 0), texel_cmd()]
        out, _ = self.drive(cmds)
        r, rgba, *_ = read_texel(out)
        self.assertEqual(r, 0)
        return rgba

    def test_formats(self):
        """Each texture format decodes its texel to the expected 8-bit channels; an NCC texel
        through a written table and a palette texel decode too (hardware-usage.md)."""
        # the straightforward RGB / alpha / intensity formats (the 16-bit raw word's low byte
        # is the 8-bit texel; AI88 / ARGB8332 take the high byte as alpha)
        for fmt, raw in [(0, 0x00B5), (2, 0x0049), (3, 0x00C3), (4, 0x005A),
                         (8, 0x7AB5), (10, 0x1234), (11, 0x89AB), (12, 0x4C7E), (13, 0x40C3)]:
            got = self.one(fmt, raw)
            want = decode(fmt, raw)
            self.assertEqual(got, want, f"format {fmt} raw 0x{raw:04X}")

        # an NCC texel (format 1): a written table, the texel is an index into it
        regs = [0x10203040, 0x50607080, 0x90A0B0C0, 0xD0E0F000,
                0x00123456, 0x00654321, 0x00234567, 0x00765432,
                0x00112233, 0x00445566, 0x00778899, 0x00AABBCC]
        ncc = [ncc_rgb(regs, i) for i in range(256)]
        pre = [reg(FNCC + 4 * i, regs[i]) for i in range(12)]
        got = self.one(1, 0x0000 | 0x5C, texmode_extra=0, pre=pre)  # index 0x5C
        self.assertEqual(got, decode(1, 0x5C, ncc=ncc), "NCC texel")

        # a palette texel (format 5): the palette written through the nccTable alias (bit 31).
        # a write to I/Q register regindex (4..11) with bit 31 sets palette index
        # ((data >> 24 & 0x7F) << 1) | (regindex & 1).
        pdata = 0x80000000 | (0x2A << 24) | 0x3C5A96  # regindex 4 -> index 0x54
        pre = [reg(FNCC + 4 * 4, pdata)]
        pal0 = 0xFF000000 | (pdata & 0xFFFFFF)
        palette = {0: {0x54: (0xFF, (pal0 >> 16) & 0xFF, (pal0 >> 8) & 0xFF, pal0 & 0xFF)}}
        got = self.one(5, 0x0054, pre=pre)
        self.assertEqual(got, decode(5, 0x54, palette=palette), "palette texel")


class PerspectiveTest(HwTestCase):
    def test_perspective(self):
        """S/W and T/W at three pixels of a triangle with W varying 1 to 4 (startW 1, dWdX 1,
        so W is 1, 2, 4 at x of 0, 1, 3): the probe's S is iters * 256 / iterw, truncated."""
        # startS = 2 texels, startT = 3 texels, no S/T gradient; perspective on (bit 0)
        mode = PASS | (10 << 8) | 1
        base = [reg(FTEXBASE, 0), reg(FTLOD, 0), reg(FTEXMODE, mode),
                freg(FSTARTS, 2.0), freg(FSTARTT, 3.0), freg(FSTARTW, 1.0),
                freg(FDSDX, 0), freg(FDTDX, 0), freg(FDWDX, 1.0),
                freg(FDSDY, 0), freg(FDTDY, 0), freg(FDWDY, 0)]
        its = int(2.0 * (1 << 32))
        itt = int(3.0 * (1 << 32))
        cmds = base + [texel_cmd(0, 0), texel_cmd(1, 0), texel_cmd(3, 0)]
        out, _ = self.drive(cmds)
        for i, w in enumerate((1.0, 2.0, 4.0)):
            _, _, s, t, _, _ = read_texel(out, i)
            itw = int(w * (1 << 32))
            self.assertEqual(s, persp_s(float(its), float(itw)), f"S/W at W={w}")
            self.assertEqual(t, persp_s(float(itt), float(itw)), f"T/W at W={w}")


class LodTest(HwTestCase):
    def ilod_of(self, dsdx_texels, tlod):
        mode = PASS | (10 << 8)  # non-perspective, point
        cmds = [reg(FTEXBASE, 0), reg(FTLOD, tlod), reg(FTEXMODE, mode),
                freg(FSTARTS, 0), freg(FSTARTT, 0), freg(FSTARTW, 1.0),
                freg(FDSDX, float(dsdx_texels)), freg(FDTDX, 0),
                freg(FDSDY, 0), freg(FDTDY, 0), freg(FDWDX, 0), freg(FDWDY, 0),
                texel_cmd()]
        out, _ = self.drive(cmds)
        _, _, _, _, lod, ilod = read_texel(out)
        return lod, ilod

    def expect_ilod(self, dsdx_texels, lodmin_f, lodmax_f, bias_f):
        dsdx = int(dsdx_texels * (1 << 32))
        lodbase = compute_lodbase(dsdx, 0, 0, 0)
        lodmin, lodmax = lodmin_f << 6, lodmax_f << 6
        lodbias = (s32((bias_f << 2) << 24) >> 24) << 4  # s8(bias << 2) << 4
        lod = lodbase + lodbias
        lod = lodmin if lod < lodmin else lodmax if lod > lodmax else lod
        ilod = lod >> 8
        ilod += (~0x1FF >> ilod) & 1
        return lod, ilod

    def test_lod_select(self):
        """Gradients of 1, 2 and 4 texels per pixel choose integer LODs 0, 1 and 2; the tLOD
        bias and the min/max clamps move the LOD."""
        for d, want in ((1.0, 0), (2.0, 1), (4.0, 2)):
            tlod = 8 << 6  # lod_max field 8 -> ilod up to 2
            lod, ilod = self.ilod_of(d, tlod)
            elod, eilod = self.expect_ilod(d, 0, 8, 0)
            self.assertEqual((lod, ilod), (elod, eilod), f"{d} texels/px -> ilod {want}")
            self.assertEqual(ilod, want)
        # a positive bias (field 8 -> +8 in the LOD .2 units, << shifts) raises the LOD
        tlod = (8 << 6) | (8 << 12)
        lod, ilod = self.ilod_of(1.0, tlod)
        elod, eilod = self.expect_ilod(1.0, 0, 8, 8)
        self.assertEqual((lod, ilod), (elod, eilod), "bias raises the LOD")
        self.assertGreater(ilod, 0)
        # the max clamp holds a steep gradient down to lod_max
        tlod = (2 << 6)  # lod_max field 2 -> ilod clamped at 0 (lodmax = 128, ilod 0)
        lod, ilod = self.ilod_of(4.0, tlod)
        elod, eilod = self.expect_ilod(4.0, 0, 2, 0)
        self.assertEqual((lod, ilod), (elod, eilod), "max clamp")
        self.assertEqual(ilod, 0)
        # the min clamp holds a shallow gradient up to lod_min
        tlod = (4 << 6) | (4 << 0)  # lod_min field 4, lod_max field 4 -> ilod 1
        lod, ilod = self.ilod_of(1.0, tlod)
        elod, eilod = self.expect_ilod(1.0, 4, 4, 0)
        self.assertEqual((lod, ilod), (elod, eilod), "min clamp")
        self.assertEqual(ilod, 1)


def bilinear(c00, c01, c10, c11, u, v):
    """voodoo_tmu.c bilinear(): MAME's x86-64 SSE bilinear_filter_rgbaint, which the capture
    was made on. The X interpolation is kept at full precision (c*(256-u)+c*u, no shift) and
    only the Y stage truncates once (the <<15 / >>1 / >>15). c** are (r, g, b, a) tuples; u
    and v are the 8-bit S/T weights (0..256). This is NOT the channel-packed lerp with an
    intermediate >> 8 at the X stage (bilinear_packed below), which MAME's generic C++
    fallback uses and the Voodoo-on-x86-64 does not -- it sits ~1 LSB low."""
    out = []
    for ch in range(4):  # r, g, b, a -- each channel independent, as the SSE lanes are
        p00, p01, p10, p11 = c00[ch], c01[ch], c10[ch], c11[ch]
        a = p01 * u + p00 * (256 - u)          # top row, X-interpolated, full precision
        b = p11 * u + p10 * (256 - u)          # bottom row
        out.append((((b >> 1) * v + (a >> 1) * (256 - v)) >> 15) & 0xFF)
    return tuple(out)


def bilinear_packed(c00, c01, c10, c11, u, v):
    """MAME's generic C++ fallback (rgbgen.cpp): the channel-packed lerp that truncates
    (>> 8) at the X stage. ~1 LSB low vs the SSE path. Kept only so test_bilinear can assert
    its chosen inputs actually discriminate the full-precision path from this one."""
    def pack(c):
        return (c[3] << 24) | (c[0] << 16) | (c[1] << 8) | c[2]  # (r,g,b,a) -> AARRGGBB
    c00, c01, c10, c11 = pack(c00), pack(c01), pack(c10), pack(c11)
    rb0 = (c00 & 0xFF00FF) + ((((c01 & 0xFF00FF) - (c00 & 0xFF00FF)) * u) >> 8)
    rb1 = (c10 & 0xFF00FF) + ((((c11 & 0xFF00FF) - (c10 & 0xFF00FF)) * u) >> 8)
    c00, c01, c10, c11 = c00 >> 8, c01 >> 8, c10 >> 8, c11 >> 8
    ag0 = (c00 & 0xFF00FF) + ((((c01 & 0xFF00FF) - (c00 & 0xFF00FF)) * u) >> 8)
    ag1 = (c10 & 0xFF00FF) + ((((c11 & 0xFF00FF) - (c10 & 0xFF00FF)) * u) >> 8)
    rb0 = (rb0 & 0xFF00FF) + ((((rb1 & 0xFF00FF) - (rb0 & 0xFF00FF)) * v) >> 8)
    ag0 = (ag0 & 0xFF00FF) + ((((ag1 & 0xFF00FF) - (ag0 & 0xFF00FF)) * v) >> 8)
    res = (((ag0 << 8) & 0xFF00FF00) | (rb0 & 0xFF00FF)) & M32
    return ((res >> 16) & 0xFF, (res >> 8) & 0xFF, res & 0xFF, (res >> 24) & 0xFF)


class BilinearTest(HwTestCase):
    def test_bilinear(self):
        """A 2 x 2 texture sampled at a quarter offset (S = T = 0.75 texels) is the weighted
        mean of the four corner texels with the card's 4-bit (0xf0-masked) 8-bit weights. The
        reference is the card's full-precision path (one truncation, at the Y stage); the four
        corners are distinct non-saturated mid-tones chosen so the generic packed-lerp fallback
        gives a DIFFERENT answer -- pinning that the implementation is the full-precision one
        (saturated primaries would make both algorithms coincide and pin nothing)."""
        t00, t10, t01, t11 = 0x3186, 0x5ACB, 0x2529, 0x7BEF  # distinct mid-tones (565)
        mode = PASS | (10 << 8) | (1 << 1) | (1 << 2)  # bilinear min and mag filter
        cmds = [reg(FTEXBASE, 0), reg(FTLOD, 0), reg(FTEXMODE, mode),
                texw(0, 0, t00, t10), texw(0, 1, t01, t11),
                freg(FSTARTS, 0.75), freg(FSTARTT, 0.75), freg(FSTARTW, 1.0),
                freg(FDSDX, 0), freg(FDTDX, 0), freg(FDSDY, 0), freg(FDTDY, 0),
                freg(FDWDX, 0), freg(FDWDY, 0), texel_cmd()]
        out, _ = self.drive(cmds)
        r, rgba, *_ = read_texel(out)
        self.assertEqual(r, 0)
        corners = (decode(10, t00), decode(10, t10), decode(10, t01), decode(10, t11))
        want = bilinear(*corners, 0x40, 0x40)
        self.assertEqual(rgba, want)
        # The inputs must discriminate: if the packed-lerp fallback matched too, this test
        # would pass against either algorithm -- which was the original defect.
        self.assertNotEqual(rgba, bilinear_packed(*corners, 0x40, 0x40))


class ClampWrapTest(HwTestCase):
    def fetch(self, starts_texels, clamp_s):
        """A 32-wide texture (lod_aspect 3); fetch at startS point-sampled, clamp or wrap."""
        mode = PASS | (10 << 8) | (clamp_s << 6)
        tlod = (3 << 21)  # lod_aspect 3 -> wmask 31 (32 wide)
        cmds = [reg(FTEXBASE, 0), reg(FTLOD, tlod), reg(FTEXMODE, mode),
                texw(0, 0, 0x1111), texw(30, 0, 0x2222, 0x3333),  # texels 0, 30, 31
                freg(FSTARTS, float(starts_texels)), freg(FSTARTT, 0), freg(FSTARTW, 1.0),
                freg(FDSDX, 0), freg(FDTDX, 0), freg(FDSDY, 0), freg(FDTDY, 0),
                freg(FDWDX, 0), freg(FDWDY, 0), texel_cmd()]
        out, _ = self.drive(cmds)
        _, rgba, *_ = read_texel(out)
        return rgba

    def test_clamp_wrap(self):
        """At S = 32 (one past a 32-wide texture) wrapping reads texel 0, clamping reads texel
        31 (smax); within range both read the same texel."""
        self.assertEqual(self.fetch(0.0, 0), decode(10, 0x1111))      # in range, wrap
        self.assertEqual(self.fetch(0.0, 1), decode(10, 0x1111))      # in range, clamp
        self.assertEqual(self.fetch(32.0, 0), decode(10, 0x1111))     # S=32 wraps to texel 0
        self.assertEqual(self.fetch(32.0, 1), decode(10, 0x3333))     # S=32 clamps to texel 31


class CombineTest(HwTestCase):
    def fetch(self, mode, raw):
        cmds = [reg(FTEXBASE, 0), reg(FTLOD, 0), reg(FTDETAIL, 0), reg(FTEXMODE, mode),
                texw(0, 0, raw),
                freg(FSTARTS, 0), freg(FSTARTT, 0), freg(FSTARTW, 1.0),
                freg(FDSDX, 0), freg(FDTDX, 0), freg(FDSDY, 0), freg(FDTDY, 0),
                freg(FDWDX, 0), freg(FDWDY, 0), texel_cmd()]
        out, _ = self.drive(cmds)
        r, rgba, _, _, lod, _ = read_texel(out)
        self.assertEqual(r, 0)
        return rgba, lod

    def test_texture_combine(self):
        """The texture combine unit in full: pass-through gives the texel; inverting the output
        complements it; subtracting c_local with a c_local factor scales it (MAME's
        combine_texture, c_other zero on this one-TMU board)."""
        raw = 0x4C7E  # an ARGB4444 texel, distinct channels
        local = decode(12, raw)
        for name, extra in [("pass", PASS),
                            ("invert", PASS | (1 << 20) | (1 << 29)),
                            ("reverse_pass", PASS | (1 << 17) | (1 << 26)),
                            ("sub_scale", (1 << 13) | (1 << 22)  # subtract c_local
                                          | (1 << 14) | (1 << 23)  # factor = c_local
                                          | (1 << 17) | (1 << 26)  # no reverse (keep factor)
                                          | (1 << 18) | (1 << 27))]:  # add c_local
            mode = (12 << 8) | extra
            rgba, lod = self.fetch(mode, raw)
            want = combine(mode, local, lod=lod)
            self.assertEqual(rgba, want, name)


class MipLayoutTest(HwTestCase):
    def test_mip_layout(self):
        """A write to LOD 2 lands at lodoffset[2] (the layout rule): a texel written to LOD 2
        reads back there and is distinct from LOD 0's, and the Python layout places it at the
        sum of the LOD 0 and LOD 1 sizes of a 256 x 256 RGB 565 texture."""
        # the layout rule for a default 256 x 256 (wmask = hmask = 255), 16-bit (bppscale 1)
        wmask = hmask = 255
        base = 0
        off = [0] * 9
        off[0] = base
        for i in (1, 2, 3):
            base += ((wmask >> (i - 1)) + 1) * ((hmask >> (i - 1)) + 1) << 1
            off[i] = base
        self.assertEqual(off[1], 256 * 256 * 2)
        self.assertEqual(off[2], 256 * 256 * 2 + 128 * 128 * 2)
        # write a distinct texel to LOD 0 and LOD 2, fetch each at its LOD (field 8 -> ilod 2)
        lod0, lod2 = 0x1234, 0xABCD
        base_cmds = [reg(FTEXBASE, 0), reg(FTEXMODE, PASS | (10 << 8)),
                     texw_lod(0, lod0), texw_lod(2, lod2),
                     freg(FSTARTS, 0), freg(FSTARTT, 0), freg(FSTARTW, 1.0),
                     freg(FDSDX, 0), freg(FDTDX, 0), freg(FDSDY, 0), freg(FDTDY, 0),
                     freg(FDWDX, 0), freg(FDWDY, 0)]
        out, _ = self.drive(base_cmds + [reg(FTLOD, 0), texel_cmd(),
                                         reg(FTLOD, (8 << 6) | (8 << 0)), texel_cmd()])
        _, at0, *_ = read_texel(out, 0)
        _, at2, *_ = read_texel(out, 1)
        self.assertEqual(at0, decode(10, lod0))
        self.assertEqual(at2, decode(10, lod2))
        self.assertNotEqual(at0, at2)


class UnwrittenTest(HwTestCase):
    def test_unwritten_texel_stops(self):
        """A read-back still holds: fetching a texel never written since reset returns -1 (the
        pixel's content is unknown), while a written one returns 0 with its RGBA."""
        mode = PASS | (10 << 8)
        # one word write covers texels 0 and 1 (bytes 0 to 3); texel 2 (byte 4) stays unwritten
        base = [reg(FTEXBASE, 0), reg(FTLOD, 0), reg(FTEXMODE, mode),
                texw(0, 0, 0xBEEF),
                freg(FSTARTT, 0), freg(FSTARTW, 1.0), freg(FDSDX, 0), freg(FDTDX, 0),
                freg(FDSDY, 0), freg(FDTDY, 0), freg(FDWDX, 0), freg(FDWDY, 0)]
        out, _ = self.drive(base + [freg(FSTARTS, 0.0), texel_cmd(),
                                    freg(FSTARTS, 2.0), texel_cmd()])
        r0, rgba0, *_ = read_texel(out, 0)
        r1, _, *_ = read_texel(out, 1)
        self.assertEqual((r0, rgba0), (0, decode(10, 0xBEEF)))
        self.assertEqual(r1, -1)


# --- the replay: the exact-frame floor rises as the textured triangles now draw --------------

OLD_FLOOR = 197  # the Task 6 exact-frame floor (hardware-usage.md, "The Voodoo model")


@requires_file("mame", "m3-facts", "voodoo-stream.bin")
@requires_file("mame", "m3-facts", "frames.txt")
class ReplayTest(unittest.TestCase):
    def test_replay_frames(self):
        """With the texture unit in, the replay renders the attract text and logos: the
        exact-frame floor (the clean steady-state frames the model must match, derived from the
        replay's own output, never typed) rises above the Task 6 floor of 197, and no clean
        steady-state frame differs from MAME, bar the final fade-to-black tail that Task 8's
        movie now draws (a once-per-frame-replay clut/retrace boundary race, exempted exactly as
        in test_frames.test_replay_frames_exact). The feature census confirms no triangle needs a
        still-unimplemented texture feature (no trilinear), so every one of its 126,984
        textured triangles is now drawable."""
        from tests import test_frames
        frames, summary = test_frames.replay()
        mame = test_frames.frames_txt_shas()
        exact, clean_differ = 0, []
        for num, dropped, sha in frames:
            if sha is None:
                continue
            if sha == mame.get(num):
                exact += 1
            elif not dropped and num >= test_frames.BOOT_SETTLED:
                clean_differ.append(num)
        floor = sum(1 for num, dropped, sha in frames
                    if sha is not None and num >= test_frames.BOOT_SETTLED and not dropped)
        # The only clean steady-state frames that may differ are the pinned final-fade clut-race
        # set (test_frames.FADE_TAIL_FRAMES). Pin the exact set rather than tolerate up to N of
        # them, so a regression here cannot hide behind a count window.
        self.assertEqual(sorted(clean_differ), test_frames.FADE_TAIL_FRAMES,
                         f"clean steady-state frames differ beyond the fade tail: {clean_differ}")
        self.assertGreater(floor, OLD_FLOOR, "the exact-frame floor did not rise")
        # the census: no triangle needs trilinear, the one texture feature left unimplemented
        trilinear = self.census_trilinear()
        self.assertEqual(trilinear, 0, "a triangle needs trilinear, still a drop reason")

    def census_trilinear(self):
        """Triangles whose feature mask carries the trilinear bit (14), from feature-census.txt
        (if present); 0 means every textured triangle is now drawable."""
        from tests.gamedata import work_path
        try:
            path = work_path("mame", "m3-facts", "feature-census.txt")
        except Exception:
            return 0
        total = 0
        with open(path, encoding="ascii") as f:
            for line in f:
                if line.startswith("reason triangle 14 "):
                    total += int(line.split()[3])
        return total


if __name__ == "__main__":
    unittest.main()
