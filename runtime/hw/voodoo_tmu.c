/* voodoo_tmu.c: the Voodoo's texture unit (TMU0, the board's only one): its registers, its
 * 4 MB of texture memory, the texture formats (the 8-bit ones through the NCC tables and the
 * palette, the 16-bit ones), perspective correction by W, the level of detail from the
 * gradients, the mip-map levels and their layout, point and bilinear filtering, clamp and wrap
 * per axis, the texture combine unit and tDetail, and the texel the triangle fill
 * (voodoo_fb.c) asks it for.
 *
 * docs/analysis/hardware-usage.md, "The Voodoo model", "Texture unit". Every rule is from
 * MAME 0.276's model (voodoo.cpp: reg_starts_w and the other S/T/W writers, internal_texture_w,
 * shared_tables, tmu_state::ncc_w; voodoo_regs.h for the field layout; voodoo_render.cpp:
 * rasterizer_texture::recompute, lookup_single_texel, fetch_texel, combine_texture,
 * rasterizer_palette::compute_ncc, fast_log2, compute_lodbase; rgbgen.cpp for the bilinear
 * filter), checked against the capture where it has data: the start-up TMU check
 * (`voodoo-ramp.txt`, 6.567 s) and the attract-mode textured triangles (feature-census.txt,
 * which name format 13 and format 10, mip-mapping, bilinear, perspective and a reverse-blend
 * texture combine). The code is written fresh; MAME is cited, never copied. The runtime is the
 * Voodoo Graphics (voodoo_1): the bilinear resolution is 4-bit (bilinear_mask 0xf0), not the
 * Voodoo 2's 8-bit. Trilinear filtering (textureMode bit 30) is the one texture feature left
 * unimplemented; no triangle of the capture enables it, so it stays a drop reason that never
 * fires.
 *
 * The state the texel path reads is kept as a struct tmu_snapshot (t.live), so a draw event
 * (vdraw.h) carries a plain copy of it, and the texel functions take a snapshot and a texture
 * memory: the card's own draw passes the live ones, the shadow renderer a draw's copy and its
 * own memory, sharing every rule. Every texture-memory write bumps a generation and is sent
 * as a VD_TEX_WRITE event, so consumers can keep a copy of the memory and know when it moved.
 * For the shadow renderer's smooth texture filter (display only, tmu_texel_taps) a texel the
 * card would point-sample is fetched by the bilinear path and handed back as its four combined
 * taps; the card's own draw never takes that path.
 */
#include <math.h>
#include <string.h>

#include "hw.h"
#include "vdraw.h"

/* Texture memory: set_tmumem(4, 0) in MAME's seattle.cpp (one TMU, 4 MB). */
#define TEX_BYTES TMU_TEX_BYTES
#define TEX_MASK (TEX_BYTES - 1u)
/* texBaseAddr is in units of 8 bytes, 20 bits (MAME's tmu_state: basemask 0xFFFFF, shift 3) */
#define BASE_MASK 0xFFFFFu
#define BASE_SHIFT 3
/* What the TMU sends as its texel under trexInit1 bit 18: MAME's tmu_config for one TMU,
 * 0x11 in blue (voodoo.cpp, device_start); the check's pixels, 0x0002 and 0x0003 under the
 * 4 x 4 dither, follow from it and from no other blue of 0x10 to 0x12 (measured). */
#define TMU_CONFIG_WORD 0x11u

/* Voodoo 1's bilinear fraction resolution (MAME's m_bilinear_mask, 0xf0 for Voodoo 1). */
#define BILINEAR_MASK 0xF0u

/* register numbers (offset / 4) */
#define R_STARTS 0x0Du
#define R_STARTT 0x0Eu
#define R_STARTW 0x0Fu
#define R_DSDX 0x15u
#define R_DTDX 0x16u
#define R_DWDX 0x17u
#define R_DSDY 0x1Du
#define R_DTDY 0x1Eu
#define R_DWDY 0x1Fu
#define R_FSTARTS 0x2Du
#define R_FSTARTT 0x2Eu
#define R_FSTARTW 0x2Fu
#define R_FDSDX 0x35u
#define R_FDTDX 0x36u
#define R_FDWDX 0x37u
#define R_FDSDY 0x3Du
#define R_FDTDY 0x3Eu
#define R_FDWDY 0x3Fu
#define R_TEXMODE 0xC0u
#define R_TLOD 0xC1u
#define R_TDETAIL 0xC2u
#define R_TEXBASE 0xC3u /* to 0xC6: texBaseAddr, _1, _2, _3_8 */
#define R_TREXINIT1 0xC8u
#define R_NCCTABLE 0xC9u /* nccTable0[0]; nccTable0 is 0xC9 to 0xD4, nccTable1 0xD5 to 0xE0 */

#define TREXINIT1_SEND_CONFIG (1u << 18)

static struct {
    uint32_t reg[NREGS_VOODOO];
    /* What the texel path reads (hw.h's struct tmu_snapshot): the texture registers; S and T
     * in 32.32, W in 16.32 (MAME: 14.18 << 14, 2.30 << 2, floats to .32); this triangle's
     * sub-pixel shift (MAME's per-triangle copy); the two palettes the NCC table registers
     * alias when their top bit is set (MAME's tmu_state::ncc_w: [0] the RGB palette, [1] the
     * ARGB one); and the texture-memory generation. */
    struct tmu_snapshot live;
    uint8_t mem[TEX_BYTES];
    uint8_t known[TEX_BYTES / 8]; /* bytes written since reset */
} t;

/* A texel source: the state and the memory a fetch reads. */
struct src {
    const struct tmu_snapshot *s;
    const uint8_t *mem, *known;
};

void tmu_reset(void)
{
    memset(&t, 0, sizeof t);
}

const uint8_t *tmu_memory(const uint8_t **known)
{
    *known = t.known;
    return t.mem;
}

uint32_t tmu_tex_generation(void)
{
    return t.live.tex_gen;
}

void tmu_snapshot(struct tmu_snapshot *out)
{
    *out = t.live;
}

/* A raw IEEE single to a fixed-point value with `bits` fraction bits, as MAME's
 * float_to_int64 does: the mantissa shifted by the exponent, 0 below range, the maximum
 * above, then the sign. */
int64_t voodoo_float_fixed(uint32_t data, int bits)
{
    int exponent = (int)((data >> 23) & 0xFFu) - 127 - 23 + bits;
    uint64_t m = (data & 0x7FFFFFu) | 0x800000u;
    if (exponent < 0)
        m = exponent > -64 ? m >> -exponent : 0;
    else
        m = exponent < 64 ? m << exponent : 0x7FFFFFFFFFFFFFFFu;
    return (data & 0x80000000u) ? (int64_t)(0 - m) : (int64_t)m;
}

static int64_t shifted(uint32_t value, int by)
{
    return (int64_t)((uint64_t)(int64_t)(int32_t)value << by);
}

/* --- the NCC table and palette writes (MAME's tmu_state::ncc_w) --------------------------- */

/* A write to one of the 24 nccTable registers (0xC9 to 0xE0): an I/Q entry of table 0 whose
 * top bit is set addresses the palette instead; otherwise the register stores its value. */
static void ncc_write(uint32_t n, uint32_t value)
{
    uint32_t regindex = n - R_NCCTABLE;
    if ((value & 0x80000000u) && regindex >= 4 && regindex < 12) {
        int index = (int)(((value >> 24) & 0x7Fu) << 1 | (regindex & 1u));
        uint32_t r = (value >> 18) & 0x3Fu, g = (value >> 12) & 0x3Fu, b = (value >> 6) & 0x3Fu;
        uint32_t a = value & 0x3Fu;
        uint32_t ex6 = (r << 2 | r >> 4) << 16 | (g << 2 | g >> 4) << 8 | (b << 2 | b >> 4);
        t.live.palette[0][index] = 0xFF000000u | (value & 0xFFFFFFu);
        t.live.palette[1][index] = (a << 2 | a >> 4) << 24 | ex6;
        return;
    }
    t.reg[n] = value;
    t.live.ncc[regindex] = value;
}

void tmu_reg_write(uint32_t n, uint32_t value)
{
    struct tmu_snapshot *l = &t.live;
    switch (n) {
    case R_STARTS: l->starts = shifted(value, 14); return;
    case R_STARTT: l->startt = shifted(value, 14); return;
    case R_DSDX: l->dsdx = shifted(value, 14); return;
    case R_DTDX: l->dtdx = shifted(value, 14); return;
    case R_DSDY: l->dsdy = shifted(value, 14); return;
    case R_DTDY: l->dtdy = shifted(value, 14); return;
    case R_STARTW: l->startw = shifted(value, 2); return;
    case R_DWDX: l->dwdx = shifted(value, 2); return;
    case R_DWDY: l->dwdy = shifted(value, 2); return;
    case R_FSTARTS: l->starts = voodoo_float_fixed(value, 32); return;
    case R_FSTARTT: l->startt = voodoo_float_fixed(value, 32); return;
    case R_FDSDX: l->dsdx = voodoo_float_fixed(value, 32); return;
    case R_FDTDX: l->dtdx = voodoo_float_fixed(value, 32); return;
    case R_FDSDY: l->dsdy = voodoo_float_fixed(value, 32); return;
    case R_FDTDY: l->dtdy = voodoo_float_fixed(value, 32); return;
    case R_FSTARTW: l->startw = voodoo_float_fixed(value, 32); return;
    case R_FDWDX: l->dwdx = voodoo_float_fixed(value, 32); return;
    case R_FDWDY: l->dwdy = voodoo_float_fixed(value, 32); return;
    default:
        if (n >= R_NCCTABLE && n <= R_NCCTABLE + 23u) {
            ncc_write(n, value);
            return;
        }
        if (n >= NREGS_VOODOO)
            return;
        t.reg[n] = value;
        /* the texel path's registers, kept in the snapshot form too */
        if (n == R_TEXMODE)
            l->texmode = value;
        else if (n == R_TLOD)
            l->tlod = value;
        else if (n == R_TDETAIL)
            l->tdetail = value;
        else if (n >= R_TEXBASE && n <= R_TEXBASE + 3u)
            l->texbase[n - R_TEXBASE] = value;
        else if (n == R_TREXINIT1)
            l->trexinit1 = value;
    }
}

/* --- the texture layout (MAME's rasterizer_texture::recompute) --------------------------- */

struct layout {
    uint32_t lodoffset[9];
    uint32_t lodmask, wmask, hmask;
    int32_t lodmin, lodmax, lodbias;
    int32_t detailmax, detailbias, detailscale;
};

static uint32_t field(uint32_t v, int lo, int bits)
{
    return (v >> lo) & ((1u << bits) - 1u);
}

static void layout(const struct tmu_snapshot *s, struct layout *l)
{
    uint32_t lod = s->tlod, mode = s->texmode, det = s->tdetail;
    uint32_t bppscale = field(mode, 8, 4) >> 3, base;
    l->lodmin = (int32_t)(field(lod, 0, 6) << 6);
    l->lodmax = (int32_t)(field(lod, 6, 6) << 6);
    l->lodbias = (int32_t)(int8_t)(field(lod, 12, 6) << 2) << 4;
    l->lodmask = 0x1FFu;
    if (field(lod, 19, 1)) /* lod_tsplit: odd or even LODs only */
        l->lodmask = field(lod, 18, 1) ? 0x0AAu : 0x155u;
    l->wmask = l->hmask = 0xFFu;
    if (field(lod, 20, 1)) /* lod_s_is_wider */
        l->hmask >>= field(lod, 21, 2);
    else
        l->wmask >>= field(lod, 21, 2);
    base = (s->texbase[0] & BASE_MASK) << BASE_SHIFT;
    l->lodoffset[0] = base & TEX_MASK;
    if (field(lod, 24, 1) && field(lod, 28, 4) == 0) { /* tmultibaseaddr */
        for (int i = 1; i <= 3; i++)
            l->lodoffset[i] = ((s->texbase[i] & BASE_MASK) << BASE_SHIFT) & TEX_MASK;
        base = (s->texbase[3] & BASE_MASK) << BASE_SHIFT;
    } else {
        for (int i = 1; i <= 3; i++) {
            if (l->lodmask & (1u << (i - 1)))
                base += (((l->wmask >> (i - 1)) + 1) * ((l->hmask >> (i - 1)) + 1)) << bppscale;
            l->lodoffset[i] = base & TEX_MASK;
        }
    }
    for (int i = 4; i <= 8; i++) {
        if (l->lodmask & (1u << (i - 1))) {
            uint32_t size = ((l->wmask >> (i - 1)) + 1) * ((l->hmask >> (i - 1)) + 1);
            base += (size < 4 ? 4 : size) << bppscale;
        }
        l->lodoffset[i] = base & TEX_MASK;
    }
    l->detailmax = (int32_t)field(det, 0, 8);
    l->detailbias = (int32_t)(int8_t)(field(det, 8, 6) << 2) << 6;
    l->detailscale = (int32_t)field(det, 14, 3);
}

/* --- texture memory writes (MAME's internal_texture_w) ------------------------------------ */

const char *tmu_tex_write(uint32_t off, uint32_t value)
{
    struct layout l;
    uint32_t w = off >> 2, lod = field(w, 15, 4), tt = field(w, 7, 8), mode = t.reg[R_TEXMODE];
    uint32_t tlod = t.reg[R_TLOD], bpt = field(mode, 8, 4) < 8 ? 1 : 2, ts, addr;
    if (field(w, 19, 2) != 0)
        return NULL; /* TMU1 or TMU2, which the board does not have: MAME drops it */
    if (field(tlod, 27, 1))
        return "a texture write under tLOD bit 27 (direct write), which MAME's model does "
               "not handle";
    ts = (w << ((field(mode, 31, 1) && bpt == 1) ? 2 : 1)) & 0xFFu;
    if (lod > 8)
        return NULL; /* MAME ignores it */
    if (field(tlod, 25, 1)) /* tdata_swizzle */
        value = (value >> 24) | ((value >> 8) & 0xFF00u) | ((value << 8) & 0xFF0000u) |
                (value << 24);
    if (field(tlod, 26, 1)) /* tdata_swap */
        value = (value >> 16) | (value << 16);
    layout(&t.live, &l);
    addr = (l.lodoffset[lod] + ((bpt * (tt * ((l.wmask >> lod) + 1) + ts)) & ~3u)) & TEX_MASK;
    for (uint32_t i = 0; i < 4; i++) {
        t.mem[addr + i] = (uint8_t)(value >> (8 * i));
        t.known[(addr + i) / 8] |= (uint8_t)(1u << ((addr + i) % 8));
    }
    t.live.tex_gen++;
    if (vdraw_on()) { /* the four bytes as placed, for a consumer's copy of the memory */
        struct vdraw_event e;
        e.kind = VD_TEX_WRITE;
        e.u.tex.addr = addr;
        for (uint32_t i = 0; i < 4; i++)
            e.u.tex.bytes[i] = t.mem[addr + i];
        e.u.tex.tex_gen = t.live.tex_gen;
        vdraw_emit(&e);
    }
    return NULL;
}

/* --- what a triangle may ask for ------------------------------------------------------------ */

int tmu_config_send(void)
{
    return (t.reg[R_TREXINIT1] & TREXINIT1_SEND_CONFIG) != 0;
}

/* The first feature the TMU modes enable that the model does not implement, or VFB_DRAWABLE.
 * Every texture feature of the capture is now modelled; only trilinear filtering (textureMode
 * bit 30) is left, and it is on no triangle of the capture. Called only when the colour path
 * uses the texel. */
int tmu_capability(void)
{
    uint32_t mode = t.reg[R_TEXMODE], lod = t.reg[R_TLOD];
    if (field(lod, 0, 6) >= 32)
        return DROP_TMU_OFF; /* lod_min >= 32: MAME runs no TMU and the texel is 0 */
    if (tmu_config_send())
        return VFB_DRAWABLE;
    if (field(mode, 30, 1))
        return DROP_TRILINEAR;
    return VFB_DRAWABLE;
}

/* The census (voodoo_fb.c): every feature tmu_capability checks that the TMU modes enable and
 * the model does not implement, as bits (1 << DROP_*); and the three mode registers. With the
 * TMU off (lod_min of 32 or more) the others do not matter. */
uint32_t tmu_census(uint32_t modes[3])
{
    uint32_t mode = t.reg[R_TEXMODE], lod = t.reg[R_TLOD], m = 0;
    modes[0] = mode, modes[1] = lod, modes[2] = t.reg[R_TDETAIL];
    if (field(lod, 0, 6) >= 32)
        return 1u << DROP_TMU_OFF;
    if (tmu_config_send())
        return 0;
    if (field(mode, 30, 1))
        m |= 1u << DROP_TRILINEAR;
    return m;
}

/* --- the LOD base and the fast log2 (MAME's fast_log2, compute_lodbase) ------------------- */

/* The fractional part of log2 for the top 7 mantissa bits, a 0.8 value (MAME's s_log2_table). */
static const uint8_t LOG2_TABLE[128] = {
    0,   2,   5,   8,   11,  14,  16,  19,  22,  25,  27,  30,  33,  35,  38,  40,
    43,  46,  48,  51,  53,  56,  58,  61,  63,  65,  68,  70,  73,  75,  77,  80,
    82,  84,  87,  89,  91,  93,  96,  98,  100, 102, 104, 106, 109, 111, 113, 115,
    117, 119, 121, 123, 125, 127, 129, 132, 134, 136, 138, 140, 141, 143, 145, 147,
    149, 151, 153, 155, 157, 159, 161, 162, 164, 166, 168, 170, 172, 173, 175, 177,
    179, 181, 182, 184, 186, 188, 189, 191, 193, 194, 196, 198, 200, 201, 203, 205,
    206, 208, 209, 211, 213, 214, 216, 218, 219, 221, 222, 224, 225, 227, 229, 230,
    232, 233, 235, 236, 238, 239, 241, 242, 244, 245, 247, 248, 250, 251, 253, 254};

/* log2 of a double as a 24.8 value; fracbits is the number of fraction bits the double was
 * made from (MAME reads the raw exponent and the top 7 mantissa bits). */
static int32_t fast_log2(double value, int fracbits)
{
    uint64_t raw;
    uint32_t ival;
    int32_t exp;
    if (value < 0)
        return 0;
    memcpy(&raw, &value, sizeof raw);
    ival = (uint32_t)(raw >> 45);
    exp = (int32_t)(ival >> 7) - 1023 - fracbits;
    return (int32_t)(((uint32_t)exp << 8) | LOG2_TABLE[ival & 127u]);
}

/* The per-triangle base LOD from the S/T gradients (.32 each), the log2 of the larger of the
 * squared X and Y steps, halved. */
static int32_t compute_lodbase(const struct tmu_snapshot *s)
{
    double fdsdx = (double)s->dsdx, fdsdy = (double)s->dsdy;
    double fdtdx = (double)s->dtdx, fdtdy = (double)s->dtdy;
    double texdx = fdsdx * fdsdx + fdtdx * fdtdx;
    double texdy = fdsdy * fdsdy + fdtdy * fdtdy;
    double maxval = texdx > texdy ? texdx : texdy;
    return fast_log2(maxval, 64) / 2;
}

/* --- iteration (MAME's render_triangle set-up, per TMU) ----------------------------------- */

void tmu_iter_start(struct tmu_iter *it, int32_t dx, int32_t dy)
{
    const struct tmu_snapshot *l = &t.live;
    it->s = (double)(int64_t)((uint64_t)l->starts + (uint64_t)l->subs +
                              (uint64_t)dy * (uint64_t)l->dsdy + (uint64_t)dx * (uint64_t)l->dsdx);
    it->t = (double)(int64_t)((uint64_t)l->startt + (uint64_t)l->subt +
                              (uint64_t)dy * (uint64_t)l->dtdy + (uint64_t)dx * (uint64_t)l->dtdx);
    it->w = (double)(int64_t)((uint64_t)l->startw + (uint64_t)l->subw +
                              (uint64_t)dy * (uint64_t)l->dwdy + (uint64_t)dx * (uint64_t)l->dwdx);
    it->ds = (double)l->dsdx;
    it->dt = (double)l->dtdx;
    it->dw = (double)l->dwdx;
    it->lodbase = compute_lodbase(l);
}

/* The shadow renderer's start (voodoo_hd.c), on a draw's snapshot: S, T and W at a fractional
 * offset from vertex A, in double throughout (no 64-bit wrap: these are display-only samples),
 * the X step a 1/scale of a pixel's, and the base LOD log2(scale) finer (24.8: 256 a
 * doubling), so a texture is sampled from the mipmap level that matches the finer grid. */
void tmu_iter_start_hd(struct tmu_iter *it, const struct tmu_snapshot *s, double dx, double dy,
                       int scale)
{
    int32_t shift = 0;
    for (int k = scale; k > 1; k >>= 1)
        shift += 256;
    it->s = (double)(s->starts + s->subs) + dy * (double)s->dsdy + dx * (double)s->dsdx;
    it->t = (double)(s->startt + s->subt) + dy * (double)s->dtdy + dx * (double)s->dtdx;
    it->w = (double)(s->startw + s->subw) + dy * (double)s->dwdy + dx * (double)s->dwdx;
    it->ds = (double)s->dsdx / scale;
    it->dt = (double)s->dtdx / scale;
    it->dw = (double)s->dwdx / scale;
    it->lodbase = compute_lodbase(s) - shift;
}

/* The sub-pixel adjustment (fbzColorPath bit 26), as MAME's triangle() applies it to every
 * iterated parameter: a shift from vertex A's integer position to its sampled centre along the
 * gradients. dxs and dys are 8 - (Ax & 15) and 8 - (Ay & 15), or 0 with no sub-pixel adjust.
 * The shift is held as a per-triangle offset (not folded into the stored S/T/W starts, which
 * MAME never mutates), so a triangle that reuses the registers is not shifted twice.
 * vfb_triangle calls this once per textured triangle, before the scanlines. */
void tmu_subpixel(int32_t dxs, int32_t dys)
{
    struct tmu_snapshot *l = &t.live;
    l->subs = ((int64_t)dys * l->dsdy + (int64_t)dxs * l->dsdx) >> 4;
    l->subt = ((int64_t)dys * l->dtdy + (int64_t)dxs * l->dtdx) >> 4;
    l->subw = ((int64_t)dys * l->dwdy + (int64_t)dxs * l->dwdx) >> 4;
}

void tmu_iter_step(struct tmu_iter *it)
{
    it->s += it->ds;
    it->t += it->dt;
    it->w += it->dw;
}

/* --- the texel at a pixel (MAME's fetch_texel) ------------------------------------------- */

/* A double to s32 as the x86-64 build of MAME converts it: truncation, and 0x80000000 for a
 * value out of range or not a number. */
static int32_t to_s32(double v)
{
    if (!(v > -2147483649.0 && v < 2147483648.0))
        return INT32_MIN;
    return (int32_t)v;
}

static int tex_known(const struct src *src, uint32_t addr)
{
    return src->known[addr / 8] >> (addr % 8) & 1u;
}

static int32_t sclamp(int32_t v, int32_t lo, int32_t hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

/* --- texel format decode (MAME's shared_tables and lookup_single_texel) ------------------ */

static uint8_t pal(uint32_t v, int bits)
{
    switch (bits) {
    case 1: return (v & 1u) ? 0xFFu : 0x00u;
    case 2: v &= 3u; return (uint8_t)(v << 6 | v << 4 | v << 2 | v);
    case 3: v &= 7u; return (uint8_t)(v << 5 | v << 2 | v >> 1);
    case 4: v &= 15u; return (uint8_t)(v << 4 | v);
    case 5: v &= 31u; return (uint8_t)(v << 3 | v >> 2);
    case 6: v &= 63u; return (uint8_t)(v << 2 | v >> 4);
    default: return (uint8_t)v;
    }
}

static uint32_t argb(uint32_t a, uint32_t r, uint32_t g, uint32_t b)
{
    return (a & 0xFFu) << 24 | (r & 0xFFu) << 16 | (g & 0xFFu) << 8 | (b & 0xFFu);
}

/* Sign-extend the low 9 bits of a value (MAME's util::sext(v, 9)). */
static int32_t sext9(uint32_t v)
{
    return (int32_t)((uint32_t)v << 23) >> 23;
}

/* The index-th entry of the selected NCC table (MAME's rasterizer_palette::compute_ncc): the
 * intensity from the 16 Y bytes, offset by the I and Q colourings. */
static uint32_t ncc_texel(const struct tmu_snapshot *s, uint32_t index)
{
    uint32_t base = 12u * field(s->texmode, 5, 1); /* table 0 or 1, as nccTable indices */
    uint32_t j = (index >> 4) & 0xFu; /* the Y byte, over the four Y registers, little-endian */
    int32_t y = (int32_t)((s->ncc[base + (j >> 2)] >> (8u * (j & 3u))) & 0xFFu);
    uint32_t i = s->ncc[base + 4u + ((index >> 2) & 3u)];
    uint32_t q = s->ncc[base + 8u + (index & 3u)];
    int32_t r = sclamp(y + sext9(i >> 18) + sext9(q >> 18), 0, 255);
    int32_t g = sclamp(y + sext9(i >> 9) + sext9(q >> 9), 0, 255);
    int32_t b = sclamp(y + sext9(i) + sext9(q), 0, 255);
    return argb(0xFF, (uint32_t)r, (uint32_t)g, (uint32_t)b);
}

/* Decode one raw texel (a byte for the 8-bit formats, a 16-bit word for the rest) to ARGB. For
 * the formats whose high byte is a straight alpha (8, 9, 13, 14, 15) the low byte is looked up
 * and the high byte replaces the alpha, as MAME's lookup_single_texel does. */
static uint32_t decode(const struct tmu_snapshot *st, uint32_t format, uint32_t raw)
{
    uint32_t lo = raw & 0xFFu, hi = (raw >> 8) & 0xFFu;
    switch (format) {
    case 0: return argb(0xFF, pal(lo >> 5, 3), pal(lo >> 2, 3), pal(lo, 2));
    case 1: return ncc_texel(st, lo);
    case 2: return argb(lo, lo, lo, lo);
    case 3: return argb(0xFF, lo, lo, lo);
    case 4: return argb(pal(lo >> 4, 4), pal(lo, 4), pal(lo, 4), pal(lo, 4));
    case 5: return st->palette[0][lo];
    case 6: return st->palette[1][lo];
    case 7: return st->palette[0][lo];
    case 8: return argb(hi, pal(lo >> 5, 3), pal(lo >> 2, 3), pal(lo, 2));
    case 9: return (ncc_texel(st, lo) & 0xFFFFFFu) | hi << 24;
    case 10: return argb(0xFF, pal(raw >> 11, 5), pal(raw >> 5, 6), pal(raw, 5));
    case 11: return argb(pal(raw >> 15, 1), pal(raw >> 10, 5), pal(raw >> 5, 5), pal(raw, 5));
    case 12: return argb(pal(raw >> 12, 4), pal(raw >> 8, 4), pal(raw >> 4, 4), pal(raw, 4));
    case 13: return argb(hi, lo, lo, lo);
    case 14: return (st->palette[0][lo] & 0xFFFFFFu) | hi << 24;
    default: return (st->palette[0][lo] & 0xFFFFFFu) | hi << 24;
    }
}

/* Fetch and decode the texel at integer (s, t) of the given LOD base; marks *known clear if
 * either byte of the texel was never written since reset. */
static uint32_t lookup_texel(const struct src *src, uint32_t format, uint32_t texbase, int32_t s,
                             int32_t tc, int *known)
{
    uint32_t a;
    if (format < 8) {
        a = (texbase + (uint32_t)(tc + s)) & TEX_MASK;
        if (!tex_known(src, a))
            *known = 0;
        return decode(src->s, format, src->mem[a]);
    }
    a = (texbase + 2u * (uint32_t)(tc + s)) & TEX_MASK;
    if (!tex_known(src, a) || !tex_known(src, (a + 1u) & TEX_MASK))
        *known = 0;
    return decode(src->s, format,
                  (uint32_t)src->mem[a] | (uint32_t)src->mem[(a + 1u) & TEX_MASK] << 8);
}

/* An upscaled texel (tmu_up's [r, g, b, a] level, display only) as ARGB, at column s of the row
 * starting at texel tc (tc already times the level's width, as lookup_texel's). */
static uint32_t up_texel(const uint8_t *lv, int32_t s, int32_t tc)
{
    const uint8_t *p = lv + 4u * ((size_t)(uint32_t)tc + (size_t)(uint32_t)s);
    return argb(p[3], p[0], p[1], p[2]);
}

/* rgbaint_t::bilinear_filter_rgbaint (MAME's x86-64 SSE build, rgbsse.h): the 2 x 2 weighted
 * mean per channel, with 8-bit weights u and v. The capture was made on x86-64, so this
 * reproduces that path's exact fixed-point rounding, which a channel-packed lerp with an
 * intermediate >> 8 does not: the X interpolation is kept at full precision (c*(256-u)+c*u, no
 * shift) and only the Y stage's <<15 / >>1 / >>15 (a single >> 16, with the low bit of each X
 * result dropped by the >>1) rounds the result. Both weights run over 0 to 256. */
static uint32_t bilinear(uint32_t c00, uint32_t c01, uint32_t c10, uint32_t c11, uint32_t u,
                         uint32_t v)
{
    uint32_t out = 0;
    for (int sh = 0; sh < 32; sh += 8) {
        uint32_t p00 = (c00 >> sh) & 0xFFu, p01 = (c01 >> sh) & 0xFFu;
        uint32_t p10 = (c10 >> sh) & 0xFFu, p11 = (c11 >> sh) & 0xFFu;
        uint32_t a = p01 * u + p00 * (256u - u); /* top row, X-interpolated, full precision */
        uint32_t b = p11 * u + p10 * (256u - u); /* bottom row */
        uint32_t r = ((b >> 1) * v + (a >> 1) * (256u - v)) >> 15; /* Y stage, one truncation */
        out |= (r & 0xFFu) << sh;
    }
    return out;
}

/* MAME's s_dither_matrix_4x4 (voodoo_render.cpp), for the LOD dither: fetch_texel adds
 * raw_4x4(x) << 4 to the LOD when enable_lod_dither is set. It is the same 4x4 matrix the
 * frame-buffer colour dither uses (voodoo_fb.c's DITHER4), but the LOD dither is always the
 * 4x4 form (MAME's raw_4x4, never the 2x2), indexed by the pixel's (y, x) low two bits. */
static const uint8_t LOD_DITHER[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};

/* The S, T, LOD and texture base of a pixel, before the texel fetch: the perspective divide
 * and the LOD from the W, the bias, the per-pixel LOD dither and the min/max clamps (MAME's
 * fetch_texel, first half). x and y are the pixel's screen column and frame-buffer row, for
 * the LOD dither (they reach the dither through the same (y, x) the colour dither uses). */
static void texel_setup(const struct tmu_snapshot *st, const struct tmu_iter *it,
                        const struct layout *l, int32_t x, int32_t y, int32_t *so, int32_t *to,
                        int32_t *lodo, int32_t *ilodo, int *pointo, int32_t *rawo)
{
    uint32_t mode = st->texmode;
    int32_t s, tc, lod = it->lodbase, ilod;
    if (field(mode, 0, 1)) { /* enable_perspective */
        double recip = 256.0 / it->w;
        s = to_s32(it->s * recip);
        tc = to_s32(it->t * recip);
        lod -= fast_log2(it->w, 32);
    } else {
        s = to_s32(it->s * (1.0 / (1 << 24)));
        tc = to_s32(it->t * (1.0 / (1 << 24)));
    }
    if (field(mode, 3, 1) && it->w < 0) /* clamp_neg_w */
        s = tc = 0;
    lod += l->lodbias;
    if (field(mode, 4, 1)) /* enable_lod_dither: the per-pixel 4x4 LOD dither */
        lod += (int32_t)LOD_DITHER[((y & 3) << 2) | (x & 3)] << 4;
    *rawo = lod; /* before the clamps: how far past the finest level a magnified sample is */
    lod = sclamp(lod, l->lodmin, l->lodmax);
    ilod = lod >> 8;
    ilod += (int32_t)((~l->lodmask >> ilod) & 1u);
    *so = s, *to = tc, *lodo = lod, *ilodo = ilod;
    /* point sampled if the magnification (one LOD) or minification (more) filter is off */
    *pointo = (lod == l->lodmin && !field(mode, 2, 1)) ||
              (lod != l->lodmin && !field(mode, 1, 1));
}

/* The LOD-fraction / detail blend factor of the texture combine (MAME's combine_texture). */
static int32_t detail_factor(const struct layout *l, int32_t lod)
{
    int32_t v;
    if (l->detailbias <= lod)
        return 0;
    v = ((l->detailbias - lod) << l->detailscale) >> 8;
    return v > l->detailmax ? l->detailmax : v;
}

/* The texture combine unit in full (MAME's combine_texture): c_local is the fetched texel,
 * c_other the downstream TMU's texel, which is zero on this one-TMU board. */
static uint32_t combine_texture(uint32_t mode, uint32_t c_local, uint32_t c_other,
                                const struct layout *l, int32_t lod)
{
    int32_t lc[4], oc[4], bl[4], bf[4], ad[4];
    for (int i = 0; i < 4; i++) {
        lc[i] = (int32_t)((c_local >> (8 * (3 - i))) & 0xFFu); /* [a, r, g, b] */
        oc[i] = (int32_t)((c_other >> (8 * (3 - i))) & 0xFFu);
    }
    /* zero/other, per RGB (bit 12) and alpha (bit 21) */
    for (int i = 1; i < 4; i++)
        bl[i] = field(mode, 12, 1) ? 0 : oc[i];
    bl[0] = field(mode, 21, 1) ? 0 : oc[0];
    /* subtract c_local, per RGB (bit 13) and alpha (bit 22) */
    for (int i = 1; i < 4; i++)
        if (field(mode, 13, 1))
            bl[i] -= lc[i];
    if (field(mode, 22, 1))
        bl[0] -= lc[0];
    /* the RGB blend factor (bits 14 to 16) */
    switch (field(mode, 14, 3)) {
    case 1: for (int i = 1; i < 4; i++) bf[i] = lc[i]; break;
    case 2: for (int i = 1; i < 4; i++) bf[i] = oc[0]; break;
    case 3: for (int i = 1; i < 4; i++) bf[i] = lc[0]; break;
    case 4: for (int i = 1; i < 4; i++) bf[i] = detail_factor(l, lod); break;
    case 5: for (int i = 1; i < 4; i++) bf[i] = lod & 0xFF; break;
    default: for (int i = 1; i < 4; i++) bf[i] = 0; break;
    }
    /* the alpha blend factor (bits 23 to 25) */
    switch (field(mode, 23, 3)) {
    case 1: case 3: bf[0] = lc[0]; break;
    case 2: bf[0] = oc[0]; break;
    case 4: bf[0] = detail_factor(l, lod); break;
    case 5: bf[0] = lod & 0xFF; break;
    default: bf[0] = 0; break;
    }
    /* reverse the blend, per RGB (bit 17) and alpha (bit 26), then + 1 */
    if (!field(mode, 17, 1))
        for (int i = 1; i < 4; i++) bf[i] ^= 0xFF;
    if (!field(mode, 26, 1))
        bf[0] ^= 0xFF;
    for (int i = 0; i < 4; i++)
        bf[i] += 1;
    /* add c_local or a_local, per RGB (bits 18, 19) and alpha (bits 27, 28) */
    switch (field(mode, 18, 2)) {
    case 1: for (int i = 1; i < 4; i++) ad[i] = lc[i]; break;
    case 2: for (int i = 1; i < 4; i++) ad[i] = lc[0]; break;
    default: for (int i = 1; i < 4; i++) ad[i] = 0; break;
    }
    ad[0] = field(mode, 27, 2) ? lc[0] : 0;
    /* scale, add and clamp; then invert per RGB (bit 20) and alpha (bit 29) */
    for (int i = 0; i < 4; i++) {
        int32_t v = ((bl[i] * bf[i]) >> 8) + ad[i];
        bl[i] = v < 0 ? 0 : v > 255 ? 255 : v;
    }
    if (field(mode, 20, 1))
        for (int i = 1; i < 4; i++) bl[i] ^= 0xFF;
    if (field(mode, 29, 1))
        bl[0] ^= 0xFF;
    return argb((uint32_t)bl[0], (uint32_t)bl[1], (uint32_t)bl[2], (uint32_t)bl[3]);
}

static void put_rgba(uint8_t rgba[4], uint32_t argb_value)
{
    rgba[0] = (uint8_t)(argb_value >> 16); /* r */
    rgba[1] = (uint8_t)(argb_value >> 8);  /* g */
    rgba[2] = (uint8_t)argb_value;         /* b */
    rgba[3] = (uint8_t)(argb_value >> 24); /* a */
}

/* The texel the triangle fill asks for: fetched and decoded per the format, point or bilinear
 * filtered, and run through the texture combine. Returns -1 when a texel it needs was never
 * written since reset (the pixel's content is then unknown). rgba is [r, g, b, a]. x and y are
 * the pixel's screen column and frame-buffer row, for the per-pixel LOD dither. With taps (the
 * smooth texture filter, display only: tmu_texel_taps), a texel the card would point-sample is
 * fetched by the bilinear path and returned as its four combined taps and their weights. With
 * up (the texture upscale, display only: tmu_texel_up), a sample magnifying the upscaled level
 * reads the upscaled texels instead, by the same paths on coordinates scaled to them. */
static int texel(const struct src *src, const struct tmu_iter *it, uint8_t rgba[4], int32_t x,
                 int32_t y, struct tmu_taps *taps, const struct tmu_up *up)
{
    struct layout l;
    uint32_t mode = src->s->texmode, texbase, raw;
    int32_t s, tc, lod, ilod, smax, tmax, lodraw;
    int point, known = 1, smooth = 0;
    const uint8_t *lv = NULL; /* the upscaled level read, if any */
    if (taps)
        taps->n = 0;
    if (src->s->trexinit1 & TREXINIT1_SEND_CONFIG) { /* tmu_config_send */
        rgba[0] = rgba[1] = rgba[3] = 0;
        rgba[2] = TMU_CONFIG_WORD;
        return 0;
    }
    layout(src->s, &l);
    texel_setup(src->s, it, &l, x, y, &s, &tc, &lod, &ilod, &point, &lodraw);
    if (point && taps) /* the renderer's copy of the filter bits, never the card's */
        point = 0, smooth = 1;
    texbase = l.lodoffset[ilod];
    smax = (int32_t)(l.wmask >> ilod);
    tmax = (int32_t)(l.hmask >> ilod);
    s >>= ilod; /* S and T in 1/256 texel of the level */
    tc >>= ilod;
    if (up && ilod == up->lod && lodraw <= ilod * 256 && smax + 1 == up->w && tmax + 1 == up->h) {
        /* the upscaled level of factor 2^e: e the magnification's whole doublings plus one, so
         * at least one upscaled texel a sample, as the card's own level choice keeps; S and T
         * first brought into one period (wrap) or just past the edges (clamp), which every
         * decision below keeps, so their scaling cannot overflow */
        int32_t e = ((ilod * 256 - lodraw) >> 8) + 1;
        e = e > up->k ? up->k : e;
        if (field(mode, 6, 1))
            s = sclamp(s, -512, (smax + 2) * 256);
        else
            s &= (smax + 1) * 256 - 1;
        if (field(mode, 7, 1))
            tc = sclamp(tc, -512, (tmax + 2) * 256);
        else
            tc &= (tmax + 1) * 256 - 1;
        s *= 1 << e;
        tc *= 1 << e;
        smax = (smax + 1) * (1 << e) - 1;
        tmax = (tmax + 1) * (1 << e) - 1;
        lv = up->lvl[up->k - e];
    }
    if (point) {
        s >>= 8;
        tc >>= 8;
        if (field(mode, 6, 1))
            s = sclamp(s, 0, smax);
        if (field(mode, 7, 1))
            tc = sclamp(tc, 0, tmax);
        s &= smax;
        tc &= tmax;
        tc *= smax + 1;
        raw = lv ? up_texel(lv, s, tc) : lookup_texel(src, field(mode, 8, 4), texbase, s, tc,
                                                      &known);
    } else {
        int32_t s1, t1;
        uint32_t sfrac, tfrac, c0, c1, c2, c3;
        s -= 0x80;
        tc -= 0x80;
        sfrac = (uint32_t)s & BILINEAR_MASK;
        tfrac = (uint32_t)tc & BILINEAR_MASK;
        s >>= 8;
        tc >>= 8;
        s1 = s + 1;
        t1 = tc + 1;
        if (field(mode, 6, 1)) {
            if (s < 0)
                s = s1 = 0;
            else if (s >= smax)
                s = s1 = smax;
        }
        s &= smax;
        s1 &= smax;
        if (field(mode, 7, 1)) {
            if (tc < 0)
                tc = t1 = 0;
            else if (tc >= tmax)
                tc = t1 = tmax;
        }
        tc &= tmax;
        t1 &= tmax;
        tc *= smax + 1;
        t1 *= smax + 1;
        if (smooth) {
            /* the four taps, each combined; weights from the 4-bit fractions, so they sum to
             * 256; the nearest tap (the texel point sampling takes) decides whether the
             * sample is known */
            uint32_t u = sfrac >> 4, v = tfrac >> 4, c[4];
            int k[4] = {1, 1, 1, 1}, near = (v >= 8 ? 2 : 0) + (u >= 8 ? 1 : 0);
#define FETCH(a, b, kn)                                                                        \
    (lv ? up_texel(lv, (a), (b)) : lookup_texel(src, field(mode, 8, 4), texbase, (a), (b), (kn)))
            c[0] = FETCH(s, tc, &k[0]);
            c[1] = FETCH(s1, tc, &k[1]);
            c[2] = FETCH(s, t1, &k[2]);
            c[3] = FETCH(s1, t1, &k[3]);
            if (!k[near])
                return -1;
            taps->w[0] = (uint16_t)((16u - u) * (16u - v));
            taps->w[1] = (uint16_t)(u * (16u - v));
            taps->w[2] = (uint16_t)((16u - u) * v);
            taps->w[3] = (uint16_t)(u * v);
            for (int i = 0; i < 4; i++)
                put_rgba(taps->c[i], combine_texture(mode, c[i], 0, &l, lod));
            taps->n = 4;
            memcpy(rgba, taps->c[near], 4);
            return 0;
        }
        c0 = FETCH(s, tc, &known);
        c1 = FETCH(s1, tc, &known);
        c2 = FETCH(s, t1, &known);
        c3 = FETCH(s1, t1, &known);
#undef FETCH
        raw = bilinear(c0, c1, c2, c3, sfrac, tfrac);
    }
    if (!known)
        return -1;
    put_rgba(rgba, combine_texture(mode, raw, 0, &l, lod));
    return 0;
}

int tmu_texel(const struct tmu_iter *it, uint8_t rgba[4], int32_t x, int32_t y)
{
    struct src src = {&t.live, t.mem, t.known};
    return texel(&src, it, rgba, x, y, NULL, NULL);
}

int tmu_texel_hd(const struct tmu_snapshot *s, const uint8_t *mem, const uint8_t *known,
                 const struct tmu_iter *it, uint8_t rgba[4], int32_t x, int32_t y)
{
    struct src src = {s, mem, known};
    return texel(&src, it, rgba, x, y, NULL, NULL);
}

int tmu_texel_taps(const struct tmu_snapshot *s, const uint8_t *mem, const uint8_t *known,
                   const struct tmu_iter *it, uint8_t rgba[4], int32_t x, int32_t y,
                   struct tmu_taps *taps)
{
    struct src src = {s, mem, known};
    return texel(&src, it, rgba, x, y, taps, NULL);
}

int tmu_texel_up(const struct tmu_snapshot *s, const uint8_t *mem, const uint8_t *known,
                 const struct tmu_iter *it, uint8_t rgba[4], int32_t x, int32_t y,
                 struct tmu_taps *taps, const struct tmu_up *up)
{
    struct src src = {s, mem, known};
    return texel(&src, it, rgba, x, y, taps, up);
}

/* A whole mip level of the texture a snapshot describes, point-fetched texel by texel by the
 * card's own addressing (lookup_texel) from the texture memory given (a consumer's copy: it
 * touches no live state), for a consumer that uploads textures whole (the GPU renderer's
 * cache). */
int tmu_decode_level(const struct tmu_snapshot *s, const uint8_t *tex, const uint8_t *known,
                     int lod, uint8_t *rgba, int *w, int *h, uint32_t range[2])
{
    struct src src = {s, tex, known};
    struct layout l;
    int32_t smax, tmax, unknown = 0;
    if (lod < 0 || lod > 8 || (s->trexinit1 & TREXINIT1_SEND_CONFIG))
        return -1;
    layout(s, &l);
    smax = (int32_t)(l.wmask >> lod);
    tmax = (int32_t)(l.hmask >> lod);
    *w = smax + 1;
    *h = tmax + 1;
    if (range) { /* the bytes the level's texels are read from (from the start, mod 4 MB) */
        range[0] = l.lodoffset[lod];
        range[1] = (uint32_t)(*w * *h) * (field(s->texmode, 8, 4) < 8 ? 1u : 2u);
    }
    for (int32_t tc = 0; tc <= tmax; tc++)
        for (int32_t sc = 0; sc <= smax; sc++) {
            int known = 1;
            uint32_t c = lookup_texel(&src, field(s->texmode, 8, 4), l.lodoffset[lod], sc,
                                      tc * (smax + 1), &known);
            uint8_t *o = rgba + 4 * ((size_t)tc * (size_t)(smax + 1) + (size_t)sc);
            unknown += !known;
            o[0] = (uint8_t)(c >> 16), o[1] = (uint8_t)(c >> 8), o[2] = (uint8_t)c;
            o[3] = (uint8_t)(c >> 24);
        }
    return unknown;
}

/* A test hook (tests/harness/hw_driver.c): the perspective-corrected S and T (24.8), the final
 * LOD and the integer LOD of a pixel, without the fetch. x and y are the pixel's screen column
 * and frame-buffer row, for the LOD dither (0 with no sub-pixel dither). */
void tmu_probe(const struct tmu_iter *it, int32_t out[4], int32_t x, int32_t y)
{
    struct layout l;
    int point;
    int32_t raw;
    layout(&t.live, &l);
    texel_setup(&t.live, it, &l, x, y, &out[0], &out[1], &out[2], &out[3], &point, &raw);
}
