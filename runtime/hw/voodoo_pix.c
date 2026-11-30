/* voodoo_pix.c: the Voodoo's per-pixel pipeline. One iterated pixel (a colour, a Z, a W and,
 * for a textured triangle, a texel) goes in; stipple, the depth value and test, the colour and
 * alpha combine of fbzColorPath, the alpha test, fog, alpha blending, dither and the masked
 * writes decide what, if anything, lands in the frame and aux buffers.
 *
 * docs/analysis/hardware-usage.md, "The Voodoo model", "The pixel pipeline", is the reference;
 * each rule is from MAME 0.276's model (voodoo_render.cpp: the `rasterizer` scanline loop and
 * its helpers compute_wfloat, compute_depthval, clamped_argb/z/w, stipple_test, depth_test,
 * combine_color, alpha_test, chroma_key_test, apply_fogging, alpha_blend, write_pixel;
 * voodoo_regs.h for the register field layout; voodoo.cpp's float_to_int32/64 for the fixed
 * formats and rgbgen.cpp for the saturating 8.8 arithmetic). The code is written fresh; MAME
 * is cited, never copied. The runtime is the Voodoo Graphics (voodoo_1), so the Voodoo 2 fields
 * (chroma range, fog dither and zones, the W colour-combine local and W-mode fog) are modelled
 * as the manual gives them but are never set by this board.
 *
 * The register values come from voodoo.c (voodoo_reg); the frame-buffer memory from
 * voodoo_fb.c (vfb_peek, vfb_poke, vfb_dither). vfb_triangle prepares each pix_in and consumes
 * pix_draw (hw.h).
 *
 * The same pipeline also draws for the shadow renderer (voodoo_hd.c, pix_draw_hd), from a
 * draw event's mode words and target instead of the live registers. Every stage therefore
 * reads its state through a draw context (struct pctx): the card's own (`p`, the registers
 * and the card's memory) or a shadow draw's (an event's struct pix_modes and the shadow's
 * samples), so the two share every rule and the shadow touches nothing of the card's.
 */
#include "hw.h"

/* register numbers (offset / 4) */
#define R_FBZCOLORPATH 0x41u
#define R_FOGMODE 0x42u
#define R_ALPHAMODE 0x43u
#define R_FBZMODE 0x44u
#define R_ZACOLOR 0x4Cu
#define R_CHROMAKEY 0x4Du
#define R_STIPPLE 0x50u
#define R_COLOR0 0x51u
#define R_COLOR1 0x52u
#define R_FOGCOLOR 0x4Bu
#define R_FOGTABLE 0x58u /* to 0x77: 32 registers, 2 fog entries each */

/* --- a four-lane signed colour, as MAME's rgbaint_t (a, r, g, b), with the subset of its
 * operations the pipeline uses ------------------------------------------------------------ */

struct crgba {
    int32_t a, r, g, b;
};

static struct crgba cfrom(uint32_t argb)
{
    struct crgba c = {(int32_t)((argb >> 24) & 0xFFu), (int32_t)((argb >> 16) & 0xFFu),
                      (int32_t)((argb >> 8) & 0xFFu), (int32_t)(argb & 0xFFu)};
    return c;
}

static uint32_t cto_rgba(struct crgba c)
{
    return (uint32_t)(c.a & 0xFF) << 24 | (uint32_t)(c.r & 0xFF) << 16 |
           (uint32_t)(c.g & 0xFF) << 8 | (uint32_t)(c.b & 0xFF);
}

static struct crgba call(int32_t v)
{
    struct crgba c = {v, v, v, v};
    return c;
}

static int32_t clamp8(int32_t v)
{
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

static void cclamp(struct crgba *c)
{
    c->a = clamp8(c->a), c->r = clamp8(c->r), c->g = clamp8(c->g), c->b = clamp8(c->b);
}

/* rgbgen.cpp's scale_add_and_clamp: (this * scale) >> 8 + other, clamped per lane. For the
 * pipeline's value range (lanes -255..255, scale 0..256) this matches both MAME back-ends. */
static struct crgba cscale_add(struct crgba in, struct crgba scale, struct crgba other)
{
    struct crgba c;
    c.a = ((in.a * scale.a) >> 8) + other.a;
    c.r = ((in.r * scale.r) >> 8) + other.r;
    c.g = ((in.g * scale.g) >> 8) + other.g;
    c.b = ((in.b * scale.b) >> 8) + other.b;
    cclamp(&c);
    return c;
}

/* rgbgen.cpp's scale2_add_and_clamp: (this * scale + other * scale2) >> 8, clamped. */
static struct crgba cscale2_add(struct crgba in, struct crgba scale, struct crgba other,
                                struct crgba scale2)
{
    struct crgba c;
    c.a = (in.a * scale.a + other.a * scale2.a) >> 8;
    c.r = (in.r * scale.r + other.r * scale2.r) >> 8;
    c.g = (in.g * scale.g + other.g * scale2.g) >> 8;
    c.b = (in.b * scale.b + other.b * scale2.b) >> 8;
    cclamp(&c);
    return c;
}

/* rgbgen.cpp's scale_imm_and_clamp: (this * scale) >> 8, clamped. */
static struct crgba cscale_imm(struct crgba in, int32_t scale)
{
    struct crgba c;
    c.a = (in.a * scale) >> 8;
    c.r = (in.r * scale) >> 8;
    c.g = (in.g * scale) >> 8;
    c.b = (in.b * scale) >> 8;
    cclamp(&c);
    return c;
}

/* --- register field helpers ------------------------------------------------------------- */

static uint32_t rbit(uint32_t v, int lo, int bits)
{
    return (v >> lo) & ((1u << bits) - 1u);
}

/* --- the draw context ------------------------------------------------------------------- */

/* What one pixel is drawn with: the target, the stipple, the stop reason, and where the mode
 * words and the destination come from. m NULL is the card's own draw (the live registers, the
 * card's memory, dithered writes); otherwise a shadow draw's (m's words, sample hd_sub of
 * hd_n a pixel in hd_mem, 24-bit and undithered). */
struct pctx {
    uint32_t rgb_base, aux_base, rowpixels;
    uint32_t stipple;
    const char *stop;
    const struct pix_modes *m;
    uint32_t hd_n, hd_sub;
    uint32_t *hd_mem;
};

/* A mode register as the draw sees it. */
static uint32_t reg(const struct pctx *c, uint32_t n)
{
    const struct pix_modes *m = c->m;
    if (!m)
        return voodoo_reg(n);
    switch (n) {
    case R_FBZMODE: return m->fbz;
    case R_FBZCOLORPATH: return m->cp;
    case R_ALPHAMODE: return m->alpha;
    case R_FOGMODE: return m->fog;
    case R_ZACOLOR: return m->zacolor;
    case R_COLOR0: return m->color0;
    case R_COLOR1: return m->color1;
    case R_CHROMAKEY: return m->chromakey;
    case R_FOGCOLOR: return m->fogcolor;
    case R_STIPPLE: return m->stipple;
    default: return 0; /* the fog table is read through fog_entry */
    }
}

/* MAME's count_leading_zeros for the W pseudo-floats (0 counts as all-zero). */
static int clz64(uint64_t v)
{
    int n = 0;
    if (!v)
        return 64;
    for (int i = 63; i >= 0 && !((v >> i) & 1u); i--)
        n++;
    return n;
}

static int clz32(uint32_t v)
{
    int n = 0;
    if (!v)
        return 32;
    for (int i = 31; i >= 0 && !((v >> i) & 1u); i--)
        n++;
    return n;
}

/* compute_wfloat: the 16-bit pseudo-float of the iterated W (16.48 << 16), used for depth and
 * fog (voodoo_render.cpp). */
static int32_t compute_wfloat(int64_t iterw)
{
    int exp = clz64((uint64_t)iterw) - 16;
    if (exp < 0)
        return 0x0000;
    if (exp >= 16)
        return 0xFFFF;
    return (int32_t)(((exp << 12) | ((int32_t)((uint64_t)iterw >> (35 - exp)) ^ 0x1FFF)) + 1);
}

/* clamped_z: the iterated Z (20.12) to a 16-bit depth, clamped or pseudo-clamped by
 * fbzColorPath bit 28 (voodoo_render.cpp). */
static int32_t clamped_z(int32_t iterz, uint32_t fbzcp)
{
    if (fbzcp & (1u << 28)) {
        int32_t z = iterz >> 12;
        return z < 0 ? 0 : z > 0xFFFF ? 0xFFFF : z;
    }
    uint32_t r = (uint32_t)iterz >> 12;
    if (r == 0xFFFFFu)
        return 0;
    if (r == 0x10000u)
        return 0xFFFF;
    return (int32_t)(r & 0xFFFFu);
}

/* clamped_w: the iterated W (16.48 << 16) to an 8-bit value (Voodoo 2 fields). */
static int32_t clamped_w(int64_t iterw, uint32_t fbzcp)
{
    if (fbzcp & (1u << 28)) {
        int32_t w = (int32_t)(iterw >> 48);
        return w < 0 ? 0 : w > 0xFF ? 0xFF : w;
    }
    uint32_t r = (uint32_t)((uint64_t)iterw >> 48);
    if (r == 0xFFFFu)
        return 0;
    if (r == 0x100u)
        return 0xFF;
    return (int32_t)(r & 0xFFu);
}

/* compute_depthval: the depth value, Z or the W pseudo-float, with the Z pseudo-float of
 * fbzMode bit 21 and the depth bias of bit 16 (voodoo_render.cpp). */
static int32_t compute_depthval(uint32_t fbz, uint32_t fbzcp, int32_t wfloat, int32_t iterz,
                                uint32_t zacolor)
{
    int32_t result;
    if (fbz & (1u << 3)) { /* wbuffer_select */
        if (!(fbz & (1u << 21))) /* depth_float_select */
            result = wfloat;
        else if (iterz & (int32_t)0xF0000000u)
            result = 0x0000;
        else if ((iterz & 0x0FFFF000) == 0)
            result = 0xFFFF;
        else {
            int exp = clz32((uint32_t)iterz) - 4;
            return (int32_t)(((exp << 12) | ((iterz >> (15 - exp)) ^ 0x1FFF)) + 1);
        }
    } else {
        result = clamped_z(iterz, fbzcp);
    }
    if (fbz & (1u << 16)) { /* enable_depth_bias */
        result += (int16_t)(uint16_t)zacolor;
        result = result < 0 ? 0 : result > 0xFFFF ? 0xFFFF : result;
    }
    return result;
}

/* depth_test: the 8 depth functions (fbzMode bits 5 to 7). */
static int depth_test(uint32_t fbz, int32_t dest, int32_t source)
{
    switch (rbit(fbz, 5, 3)) {
    case 0: return 0;               /* never */
    case 1: return source < dest;   /* less than */
    case 2: return source == dest;  /* equal */
    case 3: return source <= dest;  /* less than or equal */
    case 4: return source > dest;   /* greater than */
    case 5: return source != dest;  /* not equal */
    case 6: return source >= dest;  /* greater than or equal */
    default: return 1;              /* always */
    }
}

/* alpha_test: the 8 alpha functions (alphaMode bits 1 to 3) against alphaRef. */
static int alpha_test(uint32_t alpha, int32_t a, int32_t ref)
{
    switch (rbit(alpha, 1, 3)) {
    case 0: return 0;
    case 1: return a < ref;
    case 2: return a == ref;
    case 3: return a <= ref;
    case 4: return a > ref;
    case 5: return a != ref;
    case 6: return a >= ref;
    default: return 1;
    }
}

/* chroma_key_test: a pixel whose RGB equals chromaKey fails (the non-range form; the card has
 * no chroma range). */
static int chroma_key_test(const struct pctx *ctx, struct crgba c)
{
    uint32_t key = reg(ctx, R_CHROMAKEY);
    return ((cto_rgba(c) ^ key) & 0xFFFFFFu) != 0;
}

/* --- the colour and alpha combine of fbzColorPath (combine_color) ------------------------ */

static int32_t combine_color(const struct pctx *ctx, const struct pix_in *in, struct crgba iter,
                             struct crgba texel, struct crgba *out)
{
    uint32_t cp = reg(ctx, R_FBZCOLORPATH), fbz = reg(ctx, R_FBZMODE);
    struct crgba c_other, c_local, blend, factor, add;
    struct crgba color0 = cfrom(reg(ctx, R_COLOR0)), color1 = cfrom(reg(ctx, R_COLOR1));

    /* c_other: RGB from cc_rgbselect */
    switch (rbit(cp, 0, 2)) {
    case 0: c_other = iter; break;
    case 1: c_other = texel; break;
    case 2: c_other = color1; break;
    default: c_other = call(0); break;
    }
    /* chroma key tests c_other, before the alpha select (MAME) */
    if ((fbz & 0x2u) && !chroma_key_test(ctx, c_other))
        return 0;
    /* a_other: alpha from cc_aselect */
    switch (rbit(cp, 2, 2)) {
    case 0: c_other.a = iter.a; break;
    case 1: c_other.a = texel.a; break;
    case 2: c_other.a = color1.a; break;
    default: c_other.a = 0; break;
    }
    /* the alpha mask tests c_other's alpha */
    if ((fbz & 0x2000u) && (c_other.a & 1) == 0)
        return 0;
    /* c_local: RGB from cc_localselect, overridden by the texel's alpha bit 7 */
    if (rbit(cp, 7, 1) == 0)
        c_local = rbit(cp, 4, 1) == 0 ? iter : color0;
    else
        c_local = (texel.a & 0x80) ? color0 : iter;
    /* a_local: alpha from cca_localselect */
    switch (rbit(cp, 5, 2)) {
    case 1: c_local.a = color0.a; break;
    case 2: c_local.a = clamped_z(in->z, cp) >> 8; break;
    case 3: c_local.a = clamped_w(in->w, cp); break;
    default: c_local.a = iter.a; break;
    }
    /* select zero or c_other, per RGB and alpha */
    blend = (cp & (1u << 8)) ? call(0) : c_other;       /* cc_zero_other */
    blend.a = (cp & (1u << 17)) ? 0 : c_other.a;        /* cca_zero_other */
    /* subtract c_local, per RGB and alpha */
    if ((cp & (1u << 9)) || (cp & (1u << 18))) {
        struct crgba sub = call(0);
        if (cp & (1u << 9)) /* cc_sub_clocal */
            sub = c_local;
        sub.a = (cp & (1u << 18)) ? c_local.a : 0; /* cca_sub_clocal */
        blend.a -= sub.a, blend.r -= sub.r, blend.g -= sub.g, blend.b -= sub.b;
    }
    /* the RGB blend factor, cc_mselect */
    switch (rbit(cp, 10, 3)) {
    case 1: factor = c_local; break;
    case 2: factor = call(c_other.a); break;
    case 3: factor = call(c_local.a); break;
    case 4: factor = call(texel.a); break;
    case 5: factor = texel; break;
    default: factor = call(0); break;
    }
    /* the alpha blend factor, cca_mselect */
    switch (rbit(cp, 19, 3)) {
    case 1: case 3: factor.a = c_local.a; break;
    case 2: factor.a = c_other.a; break;
    case 4: factor.a = texel.a; break;
    default: factor.a = 0; break;
    }
    /* reverse: the factor is inverted unless reverse_blend is set, per RGB (bit 13) and alpha
     * (bit 22) */
    if (!(cp & (1u << 13)))
        factor.r ^= 0xFF, factor.g ^= 0xFF, factor.b ^= 0xFF;
    if (!(cp & (1u << 22)))
        factor.a ^= 0xFF;
    /* add c_local or a_local, cc_add_aclocal (bits 14-15) and cca_add_aclocal (bits 23-24) */
    switch (rbit(cp, 14, 2)) {
    case 1: add = c_local; break;
    case 2: add = call(c_local.a); break;
    default: add = call(0); break;
    }
    add.a = rbit(cp, 23, 2) ? c_local.a : 0;
    /* scale by (factor + 1) >> 8, add, clamp */
    factor.a += 1, factor.r += 1, factor.g += 1, factor.b += 1;
    blend = cscale_add(blend, factor, add);
    /* invert the output, per RGB (bit 16) and alpha (bit 25) */
    if (cp & (1u << 25))
        blend.a ^= 0xFF;
    if (cp & (1u << 16))
        blend.r ^= 0xFF, blend.g ^= 0xFF, blend.b ^= 0xFF;
    *out = blend;
    return 1;
}

/* --- fog (apply_fogging) ----------------------------------------------------------------- */

/* The fog table entry e (0 to 63): its blend base and delta, from the 32 fogTable registers,
 * two entries each (voodoo_render.h's write_fog). */
static void fog_entry_live(int e, int *blend, int *delta)
{
    uint32_t v = voodoo_reg(R_FOGTABLE + (uint32_t)(e >> 1));
    if (e & 1)
        *delta = (int)((v >> 16) & 0xFFu), *blend = (int)((v >> 24) & 0xFFu);
    else
        *delta = (int)(v & 0xFFu), *blend = (int)((v >> 8) & 0xFFu);
}

static void fog_entry(const struct pctx *ctx, int e, int *blend, int *delta)
{
    if (!ctx->m) {
        fog_entry_live(e, blend, delta);
        return;
    }
    *blend = ctx->m->fogtable[e][0];
    *delta = ctx->m->fogtable[e][1];
}

void pix_modes_live(struct pix_modes *m)
{
    m->fbz = voodoo_reg(R_FBZMODE), m->cp = voodoo_reg(R_FBZCOLORPATH);
    m->alpha = voodoo_reg(R_ALPHAMODE), m->fog = voodoo_reg(R_FOGMODE);
    m->zacolor = voodoo_reg(R_ZACOLOR), m->color0 = voodoo_reg(R_COLOR0);
    m->color1 = voodoo_reg(R_COLOR1), m->chromakey = voodoo_reg(R_CHROMAKEY);
    m->fogcolor = voodoo_reg(R_FOGCOLOR), m->stipple = voodoo_reg(R_STIPPLE);
    for (int e = 0; e < 65; e++) {
        int blend, delta;
        fog_entry_live(e, &blend, &delta);
        m->fogtable[e][0] = (uint8_t)blend, m->fogtable[e][1] = (uint8_t)delta;
    }
}

static struct crgba apply_fogging(const struct pctx *ctx, struct crgba color, uint32_t fbz,
                                  uint32_t fog, uint32_t fbzcp, int32_t x, int32_t y,
                                  int32_t wfloat, int32_t iterz, int64_t iterw, int32_t itera)
{
    struct crgba fc = cfrom(reg(ctx, R_FOGCOLOR));
    uint32_t zacolor = reg(ctx, R_ZACOLOR);
    (void)x, (void)y; /* only fog_dither (Voodoo 2) would use the pixel position */
    if (fog & (1u << 5)) { /* fog_constant */
        if (rbit(fog, 2, 1) == 0) { /* fog_mult: add the fog colour to the pixel */
            fc.a += color.a, fc.r += color.r, fc.g += color.g, fc.b += color.b;
            cclamp(&fc);
        }
    } else {
        int32_t fogblend = 0;
        if (fog & (1u << 1)) /* fog_add: start from zero, not the fog colour */
            fc = call(0);
        if (!(fog & (1u << 2))) { /* fog_mult off: subtract the incoming colour */
            fc.a -= color.a, fc.r -= color.r, fc.g -= color.g, fc.b -= color.b;
        }
        switch (rbit(fog, 3, 2)) { /* fog_zalpha */
        case 0: { /* the fog table */
            int32_t fog_depth = wfloat;
            int blend, delta;
            int32_t deltaval;
            if (fbz & (1u << 16)) { /* enable_depth_bias */
                fog_depth += (int16_t)(uint16_t)zacolor;
                fog_depth = fog_depth < 0 ? 0 : fog_depth > 0xFFFF ? 0xFFFF : fog_depth;
            }
            fog_entry(ctx, fog_depth >> 10, &blend, &delta);
            deltaval = delta * ((fog_depth >> 2) & 0xFF); /* fogdelta_mask is 0xFF (Voodoo 1) */
            /* fog_zones (bit 7) and fog_dither (bit 6) are Voodoo 2 fields the board never
             * sets, so the deltaval is neither negated nor dithered */
            deltaval >>= 6;
            deltaval >>= 4;
            fogblend = blend + deltaval;
            break;
        }
        case 1: fogblend = itera; break;                      /* iterated alpha */
        case 2: fogblend = clamped_z(iterz, fbzcp) >> 8; break; /* iterated Z */
        default: fogblend = clamped_w(iterw, fbzcp); break;   /* iterated W (Voodoo 2) */
        }
        fogblend++;
        fc = cscale_imm(fc, (int16_t)fogblend);
        if (rbit(fog, 2, 1) == 0) { /* fog_mult off: add the original colour back */
            fc.a += color.a, fc.r += color.r, fc.g += color.g, fc.b += color.b;
            cclamp(&fc);
        }
    }
    fc.a = color.a; /* fog does not touch alpha */
    return fc;
}

/* --- alpha blending (alpha_blend) -------------------------------------------------------- */

/* MAME's s_dither_matrix_4x4 and _2x2 (voodoo_render.cpp), for the alpha-blend subtractive
 * dither (dither_helper::subtract). The frame-buffer colour dither (voodoo_fb.c) uses the same
 * matrices; they are duplicated here because that dither lives in voodoo_fb.c. */
static const uint8_t ADITHER4[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};
static const uint8_t ADITHER2[16] = {8, 10, 8, 10, 11, 9, 11, 9, 8, 10, 8, 10, 11, 9, 11, 9};

/* dither_helper::subtract: the subtractive dither added to the destination before an alpha
 * blend, when fbzMode's alpha_dither_subtract (bit 19) is set. It is (15 - raw) >> 1 of the
 * active dither matrix (4x4 or 2x2 per the dither type), or 0 when dithering is off; y is the
 * pixel's frame-buffer row and x its column (MAME indexes the matrix by (y, x)). */
static int32_t alpha_dither(uint32_t fbz, int32_t x, int32_t y)
{
    const uint8_t *m;
    if (!(fbz & 0x100u)) /* enable_dithering off: the helper's matrix pointer is null */
        return 0;
    m = (fbz & 0x800u) ? ADITHER2 : ADITHER4; /* dither_type (bit 11) */
    return (15 - (int32_t)m[(y & 3) * 4 + (x & 3)]) >> 1;
}

/* The 565 destination pixel expanded to 8-bit RGB by bit replication (MAME's m_rgb565). */
static struct crgba expand565(uint16_t px)
{
    struct crgba c;
    c.a = 0xFF;
    c.r = (int32_t)((px >> 11) << 3 | (px >> 13));
    c.g = (int32_t)(((px >> 5) & 0x3Fu) << 2 | ((px >> 9) & 3u));
    c.b = (int32_t)((px & 0x1Fu) << 3 | ((px >> 2) & 7u));
    return c;
}

/* The source or destination blend factor of a factor code (alphaMode), as a four-lane scale.
 * `other` is the colour the A_COLOR / AOM_COLOR factors scale by (the destination pixel for a
 * source factor, the source colour for a destination factor); sa and da are the source and
 * destination alphas. The Voodoo 1 source factor 15 is saturate; destination 15
 * (colour-before-fog) is handled by the caller. */
static struct crgba blend_factor(int code, struct crgba other, int sa, int da)
{
    switch (code) {
    case 1: return call(sa + 1);                 /* src alpha */
    case 2: { struct crgba c = other; c.a += 1, c.r += 1, c.g += 1, c.b += 1; return c; } /* colour */
    case 3: return call(da + 1);                 /* dst alpha */
    case 4: return call(256);                    /* one */
    case 5: return call(0x100 - sa);             /* 1 - src alpha */
    case 6: { struct crgba c = call(0x100); c.a -= other.a, c.r -= other.r, c.g -= other.g,
                  c.b -= other.b; return c; }    /* 1 - colour */
    case 7: return call(0x100 - da);             /* 1 - dst alpha */
    case 15: {                                   /* src saturate: min(sa, 1 - da) */
        int ta = 0x100 - da;
        if (sa < ta)
            ta = sa;
        return call(ta + 1);
    }
    default: return call(0);                      /* zero */
    }
}

/* dst is the destination pixel's colour (the 565 pixel expanded, or the shadow's 24-bit
 * sample); `dithered` says the destination carries the card's dither, which the subtractive
 * dither compensates (the shadow's never does). */
static struct crgba alpha_blend(struct crgba color, uint32_t fbz, uint32_t alpha, int32_t x,
                                int32_t y, struct crgba dst, int dithered, int32_t destdepth,
                                struct crgba prefog)
{
    struct crgba src_scale, dst_scale;
    int da = 0xFF, sa = color.a;
    if (fbz & (1u << 18)) /* enable_alpha_planes: the aux buffer is the destination alpha */
        dst.a = da = destdepth;
    if (dithered && (fbz & (1u << 19))) { /* alpha_dither_subtract: undo the dest's dither */
        int32_t dith = alpha_dither(fbz, x, y);
        dst.r += dith, dst.g += dith >> 1, dst.b += dith; /* MAME's add_imm_rgba(0, d, d>>1, d) */
    }
    src_scale = blend_factor((int)rbit(alpha, 8, 4), dst, sa, da);
    src_scale.a = (rbit(alpha, 16, 4) == 4) ? 256 : 0;
    if ((int)rbit(alpha, 12, 4) == 15) /* dst colour-before-fog */
        dst_scale = (struct crgba){prefog.a + 1, prefog.r + 1, prefog.g + 1, prefog.b + 1};
    else
        dst_scale = blend_factor((int)rbit(alpha, 12, 4), color, sa, da);
    dst_scale.a = (rbit(alpha, 20, 4) == 4) ? 256 : 0;
    return cscale2_add(color, src_scale, dst, dst_scale);
}

/* --- the frame-buffer writes (write_pixel) and the module's draw state ------------------- */

static struct pctx p; /* the card's own draw */

void pix_target(uint32_t rgb_base, uint32_t aux_base, uint32_t rowpixels)
{
    p.rgb_base = rgb_base, p.aux_base = aux_base, p.rowpixels = rowpixels;
    p.stipple = voodoo_reg(R_STIPPLE);
    p.stop = NULL;
}

void pix_scanline(void)
{
    p.stipple = voodoo_reg(R_STIPPLE);
}

const char *pix_stop(void)
{
    return p.stop;
}

/* stipple_test: the rotate form (a 1 in the top bit draws) or the pattern form indexed by
 * (y & 3, ~x & 7) (voodoo_render.cpp). */
static int stipple_test(struct pctx *c, uint32_t fbz, int32_t x, int32_t y)
{
    if (rbit(fbz, 12, 1) == 0) { /* rotate */
        c->stipple = (c->stipple >> 1) | (c->stipple << 31);
        return (int32_t)c->stipple < 0;
    }
    return (c->stipple >> (((y & 3) << 3) | (~x & 7))) & 1u;
}

/* The pixel offset of (x, y) in a buffer at `base`, or -1 outside the memory. */
static int64_t offset(const struct pctx *c, uint32_t base, int32_t x, int32_t y)
{
    int64_t o = (int64_t)base + (int64_t)y * (int64_t)c->rowpixels + x;
    return o >= 0 && o < (int64_t)VFB_PIXELS ? o : -1;
}

/* The shadow sample of pixel index o (a shadow draw). */
static uint32_t *hd_at(const struct pctx *c, int64_t o)
{
    return &c->hd_mem[(size_t)o * c->hd_n + c->hd_sub];
}

static struct crgba crgb888(uint32_t c)
{
    struct crgba v = {0xFF, (int32_t)(c >> 16) & 0xFF, (int32_t)(c >> 8) & 0xFF,
                      (int32_t)c & 0xFF};
    return v;
}

static int draw(struct pctx *c, const struct pix_in *in, const struct tmu_taps *taps);

int pix_draw(const struct pix_in *in)
{
    return draw(&p, in, NULL);
}

/* A shadow draw has a context of its own, so it never stops the run, never moves the card's
 * rotating stipple and reads nothing live: everything comes from t. */
int pix_draw_hd_taps(const struct pix_hd *t, const struct pix_in *in, int sub,
                     const struct tmu_taps *taps)
{
    struct pctx c;
    if (!t->mem || !t->n)
        return 0;
    c.rgb_base = t->rgb_base, c.aux_base = t->aux_base, c.rowpixels = t->rowpixels;
    c.stipple = t->m->stipple;
    c.stop = NULL;
    c.m = t->m;
    c.hd_n = t->n;
    c.hd_sub = (uint32_t)sub;
    c.hd_mem = t->mem;
    return draw(&c, in, taps && taps->n ? taps : NULL);
}

int pix_draw_hd(const struct pix_hd *t, const struct pix_in *in, int sub)
{
    return pix_draw_hd_taps(t, in, sub, NULL);
}

/* The smooth texture filter's key-aware bilinear (a shadow draw only, pix_draw_hd_taps): each
 * tap through combine_color (which holds the chroma key and the alpha mask) and the alpha test,
 * exactly as the card would take that texel point-sampled; a tap they discard gives nothing.
 * The card's discard is all or nothing for the colour, the depth and the aux write alike, so it
 * stays so here: the sample is drawn when the kept taps weigh at least half (the filtered
 * coverage thresholded at 0.5 per sample, at the shadow's S x S samples a pixel), which moves
 * the keyed edge from the texel grid to where the filtered texture crosses half. Its colour is
 * the kept taps' mean by weight, the RGB weighted by the tap's alpha too when the blend scales
 * the source by its alpha (source factor 1 or 15: premultiplied, so a near-transparent tap's
 * RGB does not tint the edge), the alpha by weight alone. Integer, rounded to nearest: the
 * shader's combine_taps (runtime/ui/gpu/shaders.c) is the same arithmetic. 0 for a discard. */
static int combine_taps(const struct pctx *c, const struct pix_in *in, struct crgba iter,
                        uint32_t alpha, const struct tmu_taps *tp, struct crgba *out)
{
    struct crgba col[4];
    int ok[4];
    int32_t cov = 0, wsum = 0, r = 0, g = 0, b = 0, a = 0;
    uint32_t sf = rbit(alpha, 8, 4);
    int pm = (alpha & 0x10u) && (sf == 1 || sf == 15);
    for (int i = 0; i < 4; i++) {
        struct crgba tx = {tp->c[i][3], tp->c[i][0], tp->c[i][1], tp->c[i][2]};
        ok[i] = combine_color(c, in, iter, tx, &col[i]) &&
                (!(alpha & 1u) || alpha_test(alpha, col[i].a, (int32_t)rbit(alpha, 24, 8)));
        if (ok[i])
            cov += tp->w[i];
    }
    if (cov < 128)
        return 0;
    for (int i = 0; i < 4; i++)
        if (ok[i] && pm)
            wsum += tp->w[i] * col[i].a;
    if (!wsum) /* not premultiplied, or every kept tap of alpha 0 */
        pm = 0;
    for (int i = 0; i < 4; i++) {
        int32_t wc;
        if (!ok[i])
            continue;
        wc = pm ? tp->w[i] * col[i].a : tp->w[i];
        if (!pm)
            wsum += wc;
        r += wc * col[i].r, g += wc * col[i].g, b += wc * col[i].b;
        a += tp->w[i] * col[i].a;
    }
    out->r = (r + wsum / 2) / wsum, out->g = (g + wsum / 2) / wsum;
    out->b = (b + wsum / 2) / wsum, out->a = (a + cov / 2) / cov;
    return 1;
}

static int draw(struct pctx *c, const struct pix_in *in, const struct tmu_taps *taps)
{
    uint32_t fbz = reg(c, R_FBZMODE), fbzcp = reg(c, R_FBZCOLORPATH);
    uint32_t alpha = reg(c, R_ALPHAMODE), fog = reg(c, R_FOGMODE);
    int hd = c->m != NULL;
    struct crgba iter = {in->a, in->r, in->g, in->b};
    struct crgba texel = {in->texel[3], in->texel[0], in->texel[1], in->texel[2]};
    struct crgba color, prefog;
    int32_t wfloat, depthval, destdepth = 0;
    int64_t prgb, paux = -1;

    /* stipple (the shadow takes the pattern form only: the rotate form is the card's own
     * per-pixel state, which the shadow must not move) */
    if ((fbz & 0x4u) && !(hd && rbit(fbz, 12, 1) == 0) && !stipple_test(c, fbz, in->x, in->y))
        return 0;
    /* the depth value (Z or W) and the depth test */
    wfloat = compute_wfloat(in->w);
    depthval = compute_depthval(fbz, fbzcp, wfloat, in->z, reg(c, R_ZACOLOR));
    if (c->aux_base != VFB_NO_BUFFER)
        paux = offset(c, c->aux_base, in->x, in->y);
    if (paux >= 0)
        destdepth = hd ? (int32_t)(*hd_at(c, paux) & 0xFFFFu) : vfb_peek((uint32_t)paux);
    if (fbz & 0x10u) { /* enable_depthbuf */
        int32_t source = (fbz & (1u << 20)) ? (int32_t)(reg(c, R_ZACOLOR) & 0xFFFFu)
                                            : depthval;
        if (!depth_test(fbz, destdepth, source))
            return 0;
    }
    if (taps) { /* the smooth texture filter's taps: the combine and the tests per tap */
        if (!combine_taps(c, in, iter, alpha, taps, &color))
            return 0;
    } else {
        /* the colour and alpha combine (with chroma key and the alpha mask inside it) */
        if (!combine_color(c, in, iter, texel, &color))
            return 0;
        /* the alpha test */
        if ((alpha & 1u) && !alpha_test(alpha, color.a, (int32_t)rbit(alpha, 24, 8)))
            return 0;
    }
    /* fog */
    prefog = color;
    if (fog & 1u)
        color = apply_fogging(c, color, fbz, fog, fbzcp, in->x, in->y, wfloat, in->z, in->w,
                              iter.a);
    /* alpha blending */
    if (alpha & 0x10u) {
        struct crgba dst = expand565(0);
        prgb = offset(c, c->rgb_base, in->x, in->y);
        if (prgb >= 0)
            dst = hd ? crgb888(*hd_at(c, prgb)) : expand565(vfb_peek((uint32_t)prgb));
        color = alpha_blend(color, fbz, alpha, in->x, in->y, dst, !hd, destdepth, prefog);
    }
    /* the RGB, depth and alpha writes with their masks */
    if (fbz & 0x200u) { /* rgb_buffer_mask */
        uint8_t rgb[3] = {(uint8_t)color.r, (uint8_t)color.g, (uint8_t)color.b};
        prgb = offset(c, c->rgb_base, in->x, in->y);
        if (prgb < 0) {
            if (!hd)
                c->stop = "a triangle pixel outside the frame-buffer memory, which MAME's model "
                          "does not define";
            return 0;
        }
        if (hd)
            *hd_at(c, prgb) = (uint32_t)rgb[0] << 16 | (uint32_t)rgb[1] << 8 | rgb[2];
        else
            vfb_poke((uint32_t)prgb, vfb_dither(fbz, in->x, in->y, rgb));
    }
    if (fbz & 0x400u) { /* aux_buffer_mask */
        if (c->aux_base == VFB_NO_BUFFER || paux < 0) {
            if (c->aux_base != VFB_NO_BUFFER && !hd)
                c->stop = "a triangle aux pixel outside the frame-buffer memory, which MAME's "
                          "model does not define";
            return 0;
        }
        if (hd)
            *hd_at(c, paux) = (fbz & (1u << 18)) ? (uint16_t)color.a : (uint16_t)depthval;
        else
            vfb_poke((uint32_t)paux,
                     (fbz & (1u << 18)) ? (uint16_t)color.a : (uint16_t)depthval);
    }
    return 1;
}
