/* voodoo_fb.c: the Voodoo's frame-buffer memory and what writes it: LFB reads and writes,
 * fastfillCMD, the triangle fill (triangleCMD and ftriangleCMD) and the buffer swap.
 *
 * docs/analysis/hardware-usage.md, "The Voodoo model", is the reference; each rule there is
 * marked measured or from MAME's model (MAME 0.276: voodoo.cpp, voodoo_render.cpp/.h,
 * poly.h). The memory is host memory, 2 MB of 16-bit pixels (set_fbmem(2) in MAME's
 * seattle.cpp). The register values come from voodoo.c (voodoo_reg).
 *
 * A triangle is drawn only if every pipeline feature its mode registers enable is one the
 * model implements (vfb_capability: flat colour1 or a TMU texel passed through, dither,
 * clipping, the y origin; nothing else). Any other triangle is counted under the first
 * feature missing and dropped, and its buffer is flagged (decision 2: one flag per buffer,
 * front, back and aux by their place in memory); so is an LFB write in a mode the model does
 * not implement. An LFB read of a flagged buffer, or of a pixel never written since reset
 * (the power-on content is not measured), returns an error for the caller to stop on. A
 * buffer's flag clears only when a fastfill overwrites the whole buffer (full_fill).
 */
#include <math.h>
#include <string.h>

#include "hw.h"

#define FB_BYTES (2u << 20)
#define FB_PIXELS (FB_BYTES / 2)
#define LFB_STRIDE 10 /* x is the low 10 bits of an LFB pixel index (MAME: m_lfb_stride) */
#define TRIANGLE_SETUP_CLOCKS 100u /* MAME's voodoo.h */
#define NO_BUFFER 0xFFFFFFFFu

/* register numbers (offset / 4) */
#define R_VERTEX 0x02u /* to 0x07: Ax, Ay, Bx, By, Cx, Cy */
/* The iterated colour, Z and W start values and their d/dX, d/dY gradients. voodoo.c stores
 * the colours in MAME's 24-bit fixed form (sign-extended, 12 fractional bits), Z raw and W as
 * the raw register; the setup below converts W to MAME's internal 16.48 as voodoo.cpp does. */
#define R_STARTR 0x08u
#define R_STARTG 0x09u
#define R_STARTB 0x0Au
#define R_STARTZ 0x0Bu
#define R_STARTA 0x0Cu
#define R_STARTW 0x0Fu
#define R_DRDX 0x10u
#define R_DGDX 0x11u
#define R_DBDX 0x12u
#define R_DZDX 0x13u
#define R_DADX 0x14u
#define R_DWDX 0x17u
#define R_DRDY 0x18u
#define R_DGDY 0x19u
#define R_DBDY 0x1Au
#define R_DZDY 0x1Bu
#define R_DADY 0x1Cu
#define R_DWDY 0x1Fu
#define R_FBZCOLORPATH 0x41u
#define R_FOGMODE 0x42u
#define R_ALPHAMODE 0x43u
#define R_FBZMODE 0x44u
#define R_LFBMODE 0x45u
#define R_CLIPLR 0x46u
#define R_CLIPTB 0x47u
#define R_ZACOLOR 0x4Cu
#define R_COLOR1 0x52u
#define R_FBIINIT3 0x87u

/* The 4 x 4 and (MAME's) 2 x 2 dither matrices, by (y & 3) * 4 + (x & 3): a fact about the
 * card, reproduced as MAME's model gives it (voodoo_render.cpp, s_dither_matrix_4x4 and
 * _2x2). */
static const uint8_t DITHER4[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};
static const uint8_t DITHER2[16] = {8, 10, 8, 10, 11, 9, 11, 9, 8, 10, 8, 10, 11, 9, 11, 9};

static const char *const DROP_NAMES[DROP_COUNT] = {
    [DROP_SUBPIXEL] = "subpixel adjust",
    [DROP_GOURAUD] = "iterated (Gouraud) colour",
    [DROP_COLOR_COMBINE] = "colour combine",
    [DROP_CHROMA] = "chroma key",
    [DROP_STIPPLE] = "stipple",
    [DROP_DEPTH] = "depth test",
    [DROP_ALPHA_MASK] = "alpha mask",
    [DROP_AUX_WRITE] = "depth or alpha buffer write",
    [DROP_ALPHA_TEST] = "alpha test",
    [DROP_ALPHA_BLEND] = "alpha blending",
    [DROP_FOG] = "fog",
    [DROP_TMUS_DISABLED] = "TMUs disabled (fbiInit3 bit 6)",
    [DROP_TMU_OFF] = "TMU0 off (lod_min of 32 or more)",
    [DROP_PERSPECTIVE] = "perspective-corrected texturing",
    [DROP_TRILINEAR] = "trilinear filtering",
    [DROP_MIPMAP] = "more than one LOD (mipmapping)",
    [DROP_BILINEAR] = "bilinear filtering",
    [DROP_TEX_FORMAT] = "a texture format other than RGB 565",
    [DROP_TEX_COMBINE] = "a texture combine other than the TMU's own texel",
    [DROP_LFB_MODE] = "an LFB write mode other than raw RGB 565 or depth",
    [DROP_NO_BUFFER] = "draw buffer 2 or 3 (none: nothing is written)",
};

static struct {
    uint16_t px[FB_PIXELS];
    uint8_t known[FB_PIXELS / 8];   /* written by a modelled operation since reset */
    uint32_t rgboffs[3], auxoffs;   /* pixel offsets, NO_BUFFER for none */
    uint32_t bufpixels;             /* a buffer's size: fbiInit2's pages */
    uint32_t rowpixels;
    int flag[4];                    /* colour buffers 0 to 2 and aux (3): drawing dropped */
    int front, back;
    int shown;                      /* the buffer the output stage displays: the front as it
                                     * was at the last frame boundary, before that retrace's
                                     * swap (MAME shows a frame from before its vblank swap, so
                                     * a swap first appears on the next frame) */
    uint32_t drops[DROP_COUNT];
} f;

const char *vfb_drop_name(int reason)
{
    return reason >= 0 && reason < DROP_COUNT ? DROP_NAMES[reason] : "?";
}

uint32_t vfb_dropped(int reason)
{
    return reason >= 0 && reason < DROP_COUNT ? f.drops[reason] : 0;
}

/* The layout at power-on, before any fbiInit1 or fbiInit2 write (MAME's device_start): every
 * colour buffer at 0, no aux buffer, 0 pixels per row, front 0, back 1. */
void vfb_reset(void)
{
    memset(&f, 0, sizeof f);
    f.auxoffs = NO_BUFFER;
    f.back = 1;
}

/* recompute_video_memory: fbiInit1 bits 4 to 7 are the row in 64-pixel tiles; fbiInit2 bits
 * 11 to 19 the size of a colour buffer in 4 KB pages; fbiInit2 bit 4 three colour buffers
 * and no aux, else two and an aux buffer after them; offsets past the memory are clamped to
 * its last byte. */
void vfb_layout(uint32_t fbiinit1, uint32_t fbiinit2)
{
    uint32_t pages = (fbiinit2 >> 11) & 0x1FFu, bytes[4];
    int triple = (fbiinit2 >> 4) & 1;
    bytes[0] = 0;
    bytes[1] = pages * 0x1000u;
    bytes[2] = triple ? 2 * pages * 0x1000u : NO_BUFFER;
    bytes[3] = triple ? NO_BUFFER : 2 * pages * 0x1000u;
    for (int i = 0; i < 4; i++) {
        if (bytes[i] != NO_BUFFER && bytes[i] > FB_BYTES - 1)
            bytes[i] = FB_BYTES - 1;
        if (i < 3)
            f.rgboffs[i] = bytes[i] == NO_BUFFER ? NO_BUFFER : bytes[i] / 2;
    }
    f.auxoffs = bytes[3] == NO_BUFFER ? NO_BUFFER : bytes[3] / 2;
    f.bufpixels = pages * 0x1000u / 2;
    /* a flagged buffer's memory may belong to another buffer now: all are flagged */
    if (f.flag[0] || f.flag[1] || f.flag[2] || f.flag[3])
        f.flag[0] = f.flag[1] = f.flag[2] = f.flag[3] = 1;
    if (!triple) {
        if (f.front == 2)
            f.front = 0;
        if (f.back == 2)
            f.back = 0;
    }
    f.rowpixels = ((fbiinit1 >> 4) & 0xFu) * 64;
}

void vfb_swap(void)
{
    int buffers = f.rgboffs[2] == NO_BUFFER ? 2 : 3;
    f.front = (f.front + 1) % buffers;
    f.back = (f.front + 1) % buffers;
}

int vfb_front(void)
{
    return f.front;
}

/* Latch the displayed buffer to the current front, at a frame boundary before that retrace's
 * swap (voodoo.c's card_advance). A swap at a retrace changes the front but is not seen until
 * the next frame, as on the card (MAME captures a frame before its vblank swap). */
void vfb_latch_shown(void)
{
    f.shown = f.front;
}

/* The displayed buffer, for the output stage (voodoo_screen.c): MAME's update_common reads
 * the front buffer's memory from its base at the row pitch, so a row past the buffer's own
 * size reads on into the next buffer's memory; npix is what remains to the end of the 2 MB. */
const uint16_t *vfb_front_pixels(uint32_t *rowpixels, uint32_t *npix)
{
    uint32_t base = f.rgboffs[f.shown];
    *rowpixels = f.rowpixels;
    if (base == NO_BUFFER) {
        *npix = 0;
        return NULL;
    }
    *npix = FB_PIXELS - base;
    return f.px + base;
}

uint32_t vfb_front_base(uint32_t *rowpixels)
{
    *rowpixels = f.rowpixels;
    return f.rgboffs[f.shown];
}

void vfb_aux_range(uint32_t *lo, uint32_t *hi)
{
    *lo = *hi = 0;
    if (f.auxoffs != NO_BUFFER) {
        *lo = f.auxoffs;
        *hi = f.auxoffs + f.bufpixels > FB_PIXELS ? FB_PIXELS : f.auxoffs + f.bufpixels;
    }
}

int vfb_front_dropped(void)
{
    return f.flag[f.shown];
}

/* --- pixels ------------------------------------------------------------------------------ */

static int bit(const uint8_t *map, uint32_t p)
{
    return map[p / 8] >> (p % 8) & 1;
}

static void put(uint32_t p, uint16_t v)
{
    f.px[p] = v;
    f.known[p / 8] |= (uint8_t)(1u << (p % 8));
}

/* a pixel whose content the model cannot give (drawn from a texel never written) */
static void unknown(uint32_t p)
{
    f.known[p / 8] &= (uint8_t)~(1u << (p % 8));
}

/* The frame-buffer memory, for the pixel pipeline (voodoo_pix.c). vfb_poke marks the pixel a
 * known (modelled) write, as put does. */
uint16_t vfb_peek(uint32_t p)
{
    return p < FB_PIXELS ? f.px[p] : 0;
}

void vfb_poke(uint32_t p, uint16_t v)
{
    if (p < FB_PIXELS)
        put(p, v);
}

/* draw_buffer_indirect / lfb_buffer_indirect: 0 front, 1 back, 2 the aux buffer (LFB reads
 * only), NO_BUFFER otherwise */
static uint32_t buffer(uint32_t select, int aux)
{
    if (select == 0)
        return f.rgboffs[f.front];
    if (select == 1)
        return f.rgboffs[f.back];
    if (select == 2 && aux)
        return f.auxoffs;
    return NO_BUFFER;
}

/* The buffer a select names as an index into flag[]: 0 to 2 the colour buffer the front or
 * back is, 3 the aux buffer (reads only), -1 for none. */
static int index_of(uint32_t select, int aux)
{
    if (select == 0)
        return f.front;
    if (select == 1)
        return f.back;
    if (select == 2 && aux && f.auxoffs != NO_BUFFER)
        return 3;
    return -1;
}

static uint32_t base_of(int i)
{
    return i < 3 ? f.rgboffs[i] : f.auxoffs;
}

/* Sets or clears buffer i's flag, and that of every buffer at the same place (at power-on
 * all colour buffers are at 0). */
static void set_flag(int i, int on)
{
    if (i < 0 || base_of(i) == NO_BUFFER)
        return;
    for (int j = 0; j < 4; j++)
        if (base_of(j) == base_of(i))
            f.flag[j] = on;
}

/* A read of pixel p through buffer i meets dropped drawing: i is flagged, or p lies in a
 * flagged buffer's memory (an LFB row past a buffer's end reads the next one). */
static int flagged(int i, uint32_t p)
{
    if (f.flag[i])
        return 1;
    for (int j = 0; j < 4; j++)
        if (f.flag[j] && base_of(j) != NO_BUFFER && p >= base_of(j) &&
            p - base_of(j) < f.bufpixels)
            return 1;
    return 0;
}

/* The pixel index of (x, row) in the buffer at base, or -1 outside the memory. */
static int64_t at(uint32_t base, int64_t row, int64_t x)
{
    int64_t p = (int64_t)base + row * (int64_t)f.rowpixels + x;
    return p >= 0 && p < (int64_t)FB_PIXELS ? p : -1;
}

/* The card's dither (MAME's dither_helper, "hardware-verified"): 8-bit red and blue to 5
 * bits as (2v - v/16 + v/128 + d) / 16, green to 6 bits as (4v - v/16 + v/64 + d) / 16,
 * with d from the matrix fbzMode bit 11 selects; without dither (fbzMode bit 8 clear) the
 * top bits. */
uint16_t vfb_dither(uint32_t fbzmode, int64_t x, int64_t y, const uint8_t rgb[3])
{
    uint32_t r = rgb[0], g = rgb[1], b = rgb[2], d;
    if (!(fbzmode & 0x100u))
        return (uint16_t)((r >> 3) << 11 | (g >> 2) << 5 | (b >> 3));
    d = ((fbzmode >> 11) & 1 ? DITHER2 : DITHER4)[(y & 3) * 4 + (x & 3)];
    r = ((r << 1) - (r >> 4) + (r >> 7) + d) >> 4;
    g = ((g << 2) - (g >> 4) + (g >> 6) + d) >> 4;
    b = ((b << 1) - (b >> 4) + (b >> 7) + d) >> 4;
    return (uint16_t)(r << 11 | g << 5 | b);
}

static void color1(uint8_t rgb[3])
{
    uint32_t c = voodoo_reg(R_COLOR1);
    rgb[0] = (uint8_t)(c >> 16), rgb[1] = (uint8_t)(c >> 8), rgb[2] = (uint8_t)c;
}

static int32_t yorigin(void)
{
    return (int32_t)(voodoo_reg(R_FBIINIT3) >> 22);
}

/* --- the feature census (hw.h; off unless vfb_census_enable(1)) ------------------------- */

#define CENSUS_COMBOS 512
#define CENSUS_MODES 2048
#define REG_TEXMODE 0xC0u /* TMU0's, from tmu_census */
#define REG_TLOD 0xC1u
#define REG_TDETAIL 0xC2u

/* The features in the order of MAME's pixel pipeline, which is the order vfb_capability and
 * tmu_capability check them in; then the LFB write's own. */
static const int8_t CENSUS_ORDER[] = {
    DROP_SUBPIXEL, DROP_GOURAUD, DROP_COLOR_COMBINE, DROP_CHROMA, DROP_STIPPLE, DROP_DEPTH,
    DROP_ALPHA_MASK, DROP_ALPHA_TEST, DROP_FOG, DROP_ALPHA_BLEND, DROP_AUX_WRITE,
    DROP_TMUS_DISABLED, DROP_TMU_OFF, DROP_PERSPECTIVE, DROP_TRILINEAR, DROP_MIPMAP,
    DROP_BILINEAR, DROP_TEX_FORMAT, DROP_TEX_COMBINE, DROP_NO_BUFFER, CENSUS_LFB_FORMAT,
    CENSUS_LFB_PIPELINE, CENSUS_LFB_LANES, CENSUS_LFB_WORD_SWAP, CENSUS_LFB_BYTE_SWAP};

static const char *const CENSUS_LFB_NAMES[CENSUS_BITS - DROP_COUNT] = {
    "an LFB write format other than RGB 565 (0) or depth (15)",
    "the pixel pipeline for LFB writes (lfbMode bit 8)",
    "RGBA lanes other than ARGB (lfbMode bits 9 and 10)",
    "LFB word swap on writes (lfbMode bit 11)",
    "LFB byte swizzle on writes (lfbMode bit 12)",
};

struct census_combo {
    int kind;
    uint32_t mask;
    uint64_t n;
};
struct census_mode {
    int kind;
    uint32_t reg, value;
    uint64_t n;
};

static struct {
    int on;
    uint64_t total[CENSUS_KINDS], drawable[CENSUS_KINDS];
    uint64_t reason[CENSUS_KINDS][CENSUS_BITS];
    struct vfb_census_frame frame;
    struct census_combo combo[CENSUS_COMBOS];
    int ncombo, last_combo;
    struct census_mode mode[CENSUS_MODES];
    int nmode, last_mode;
    uint64_t disagree, overflow;
} cen;

void vfb_census_enable(int on)
{
    cen.on = on;
}

const char *vfb_census_name(int bit)
{
    if (bit >= 0 && bit < DROP_COUNT)
        return DROP_NAMES[bit];
    if (bit >= DROP_COUNT && bit < CENSUS_BITS)
        return CENSUS_LFB_NAMES[bit - DROP_COUNT];
    return "?";
}

int vfb_census_bit(int i)
{
    return i >= 0 && i < (int)sizeof CENSUS_ORDER ? CENSUS_ORDER[i] : -1;
}

static void census_note(int kind, uint32_t reg, uint32_t value)
{
    int i = cen.last_mode;
    if (i < cen.nmode && cen.mode[i].kind == kind && cen.mode[i].reg == reg &&
        cen.mode[i].value == value) {
        cen.mode[i].n++;
        return;
    }
    for (i = 0; i < cen.nmode; i++)
        if (cen.mode[i].kind == kind && cen.mode[i].reg == reg && cen.mode[i].value == value)
            break;
    if (i == cen.nmode) {
        if (i == CENSUS_MODES) {
            cen.overflow++;
            return;
        }
        cen.mode[cen.nmode++] = (struct census_mode){kind, reg, value, 0};
    }
    cen.mode[i].n++;
    cen.last_mode = i;
}

static void census_draw(int kind, uint32_t mask)
{
    int i = cen.last_combo;
    cen.total[kind]++;
    cen.frame.draws[kind]++;
    cen.frame.mask[kind] |= mask;
    if (!mask) {
        cen.drawable[kind]++;
        cen.frame.drawable[kind]++;
    }
    for (int b = 0; b < CENSUS_BITS; b++)
        if (mask >> b & 1u)
            cen.reason[kind][b]++;
    if (!(i < cen.ncombo && cen.combo[i].kind == kind && cen.combo[i].mask == mask)) {
        for (i = 0; i < cen.ncombo; i++)
            if (cen.combo[i].kind == kind && cen.combo[i].mask == mask)
                break;
        if (i == cen.ncombo) {
            if (i == CENSUS_COMBOS) {
                cen.overflow++;
                return;
            }
            cen.combo[cen.ncombo++] = (struct census_combo){kind, mask, 0};
        }
        cen.last_combo = i;
    }
    cen.combo[i].n++;
}

/* A triangle: the features its modes need that the model does not implement, now the texture
 * path alone (the pixel pipeline is modelled: voodoo_pix.c). cap is vfb_capability's answer,
 * which must be the first feature of the mask in pipeline order. */
static void census_triangle(int cap, int no_buffer)
{
    uint32_t cp = voodoo_reg(R_FBZCOLORPATH), fbz = voodoo_reg(R_FBZMODE);
    uint32_t alpha = voodoo_reg(R_ALPHAMODE), fog = voodoo_reg(R_FOGMODE), m = 0;
    uint32_t rgbselect = cp & 3u, modes[3];
    int first = VFB_DRAWABLE;
    census_note(CENSUS_TRIANGLE, R_FBZCOLORPATH, cp);
    census_note(CENSUS_TRIANGLE, R_FOGMODE, fog);
    census_note(CENSUS_TRIANGLE, R_ALPHAMODE, alpha);
    census_note(CENSUS_TRIANGLE, R_FBZMODE, fbz);
    if (no_buffer) {
        census_draw(CENSUS_TRIANGLE, 1u << DROP_NO_BUFFER);
        return;
    }
    if (rgbselect == 1) {
        if (voodoo_reg(R_FBIINIT3) & 0x40u) {
            m |= 1u << DROP_TMUS_DISABLED;
        } else {
            m |= tmu_census(modes);
            census_note(CENSUS_TRIANGLE, REG_TEXMODE, modes[0]);
            census_note(CENSUS_TRIANGLE, REG_TLOD, modes[1]);
            census_note(CENSUS_TRIANGLE, REG_TDETAIL, modes[2]);
        }
    }
    for (int i = 0; m && first == VFB_DRAWABLE &&
                    i < (int)(sizeof CENSUS_ORDER / sizeof CENSUS_ORDER[0]);
         i++)
        if (m >> CENSUS_ORDER[i] & 1u)
            first = CENSUS_ORDER[i];
    if (first != cap)
        cen.disagree++;
    census_draw(CENSUS_TRIANGLE, m);
}

/* An LFB write: every lfbMode write format, the RGBA lanes, the word and byte swaps and the
 * pixel pipeline (lfbMode bit 8) are drawn now (Task 8), so no lfbMode feature is a drop
 * reason any more; the mask is 0 (drawable). The mode registers are still noted for the
 * report, and the pipelined path notes fbzMode as a triangle does. The CENSUS_LFB_* bits and
 * their names are kept (hw.h) so an older census file still reads, but none is ever set. */
static void census_lfb(uint32_t lfb, uint32_t fbz)
{
    census_note(CENSUS_LFB, R_LFBMODE, lfb);
    if (lfb & 0x100u)
        census_note(CENSUS_LFB, R_FBZMODE, fbz);
    census_draw(CENSUS_LFB, 0);
}

void vfb_census_take(struct vfb_census_frame *fr)
{
    *fr = cen.frame;
    memset(&cen.frame, 0, sizeof cen.frame);
}

uint64_t vfb_census_total(int kind, int drawable)
{
    if (kind < 0 || kind >= CENSUS_KINDS)
        return 0;
    return drawable ? cen.drawable[kind] : cen.total[kind];
}

uint64_t vfb_census_reason(int kind, int bit)
{
    return kind >= 0 && kind < CENSUS_KINDS && bit >= 0 && bit < CENSUS_BITS
               ? cen.reason[kind][bit]
               : 0;
}

int vfb_census_combo(int kind, int i, uint32_t *mask, uint64_t *n)
{
    for (int j = 0, k = 0; j < cen.ncombo; j++)
        if (cen.combo[j].kind == kind && k++ == i) {
            *mask = cen.combo[j].mask, *n = cen.combo[j].n;
            return 1;
        }
    return 0;
}

int vfb_census_mode(int i, int *kind, uint32_t *reg, uint32_t *value, uint64_t *n)
{
    if (i < 0 || i >= cen.nmode)
        return 0;
    *kind = cen.mode[i].kind, *reg = cen.mode[i].reg, *value = cen.mode[i].value;
    *n = cen.mode[i].n;
    return 1;
}

uint64_t vfb_census_errors(void)
{
    return cen.disagree + cen.overflow;
}

/* --- LFB ---------------------------------------------------------------------------------- */

/* internal_lfb_r: the word offset doubled is the pixel index (x the low 10 bits, y the rest,
 * & 0x3FF), lfbMode bit 13 flips y about the y origin, bits 6 and 7 select the buffer; the
 * pair at (x, x + 1) is read, and 0xFFFFFFFF if the pair's second pixel is at or past the
 * end of the memory or there is no buffer; bits 15 and 16 swap the words and bytes. A
 * halfword access returns the half that address bit 1 selects (little-endian). */
int vfb_lfb_read(uint32_t off, int size, uint32_t *value, const char **why)
{
    uint32_t lfb = voodoo_reg(R_LFBMODE), pix = (off >> 2) << 1, base, data, used;
    int64_t x = pix & ((1u << LFB_STRIDE) - 1), y = (pix >> LFB_STRIDE) & 0x3FFu, p;
    int lane = (off >> 1) & 1, ws = (lfb >> 15) & 1, bs = (lfb >> 16) & 1;
    int index = index_of((lfb >> 6) & 3u, 1);
    if (lfb & 0x2000u)
        y = yorigin() - y;
    base = buffer((lfb >> 6) & 3u, 1);
    p = base == NO_BUFFER ? -1 : (int64_t)base + y * (int64_t)f.rowpixels + x;
    if (p < 0 && base != NO_BUFFER) {
        *why = "an LFB read below the frame-buffer memory (the y origin flip gave a negative "
               "row), which MAME's model does not define";
        return -1;
    }
    if (base == NO_BUFFER || p + 1 >= (int64_t)FB_PIXELS) {
        data = 0xFFFFFFFFu;
    } else {
        for (int k = 0; k < 2; k++) {
            used = (uint32_t)p + (uint32_t)(size == 4 ? k : (lane ^ ws ^ bs));
            if (flagged(index, used)) {
                *why = "an LFB read of a buffer that holds drawing the model does not render "
                       "(a triangle or LFB write it counted and dropped since a fastfill last "
                       "covered the whole buffer)";
                return -1;
            }
            if (!bit(f.known, used)) {
                *why = "an LFB read of a pixel whose content is not known: not written since "
                       "reset (the frame buffer's power-on content is not measured), or drawn "
                       "from a texel not written since reset";
                return -1;
            }
            if (size != 4)
                break;
        }
        data = f.px[p] | (uint32_t)f.px[p + 1] << 16;
    }
    if (ws)
        data = (data << 16) | (data >> 16);
    if (bs)
        data = (data >> 24) | ((data >> 8) & 0xFF00u) | ((data << 8) & 0xFF0000u) | (data << 24);
    *value = size == 4 ? data : (data >> (16 * lane)) & 0xFFFFu;
    return 0;
}

/* 5, 6 and 4-bit channels to 8 by bit replication (MAME's expansion of an LFB source word). */
static uint8_t ex5(uint32_t v) { return (uint8_t)((v & 0x1Fu) << 3 | ((v >> 2) & 7u)); }
static uint8_t ex6(uint32_t v) { return (uint8_t)((v & 0x3Fu) << 2 | ((v >> 4) & 3u)); }
static uint8_t ex4(uint32_t v) { return (uint8_t)((v & 0xFu) << 4 | (v & 0xFu)); }

/* One decoded LFB source pixel: 8-bit colour, 8-bit alpha, a 16-bit depth and whether the
 * format carries each. */
struct lfb_pix {
    uint8_t rgb[3], a;
    uint16_t depth;
    int has_color, has_alpha, has_depth;
};

/* internal_lfb_w's write-format decode (from MAME's model). A unit is one source value of the
 * format's pixel width: the 16-bit formats (0 RGB 565, 1 RGB x555, 2 ARGB 1555, 3 ARGB 4444,
 * 15 depth) take a 16-bit unit, the 32-bit ones (4 RGB x888, 5 ARGB 8888, and the
 * depth-and-colour pairs 12 RGB 565, 13 RGB x555, 14 ARGB 1555 with a 16-bit depth in the top
 * half) a 32-bit unit. The reserved formats 6 to 11 carry nothing. */
static struct lfb_pix lfb_decode(uint32_t fmt, uint32_t v)
{
    struct lfb_pix p = {{0, 0, 0}, 0xFF, 0, 0, 0, 0};
    switch (fmt) {
    case 0: /* RGB 565 */
        p.rgb[0] = ex5(v >> 11), p.rgb[1] = ex6(v >> 5), p.rgb[2] = ex5(v), p.has_color = 1;
        break;
    case 1: /* RGB x555 */
        p.rgb[0] = ex5(v >> 10), p.rgb[1] = ex5(v >> 5), p.rgb[2] = ex5(v), p.has_color = 1;
        break;
    case 2: /* ARGB 1555 */
        p.rgb[0] = ex5(v >> 10), p.rgb[1] = ex5(v >> 5), p.rgb[2] = ex5(v);
        p.a = (v & 0x8000u) ? 0xFF : 0, p.has_color = p.has_alpha = 1;
        break;
    case 3: /* ARGB 4444 */
        p.rgb[0] = ex4(v >> 8), p.rgb[1] = ex4(v >> 4), p.rgb[2] = ex4(v);
        p.a = ex4(v >> 12), p.has_color = p.has_alpha = 1;
        break;
    case 4: /* RGB x888 */
        p.rgb[0] = (uint8_t)(v >> 16), p.rgb[1] = (uint8_t)(v >> 8), p.rgb[2] = (uint8_t)v;
        p.has_color = 1;
        break;
    case 5: /* ARGB 8888 */
        p.rgb[0] = (uint8_t)(v >> 16), p.rgb[1] = (uint8_t)(v >> 8), p.rgb[2] = (uint8_t)v;
        p.a = (uint8_t)(v >> 24), p.has_color = p.has_alpha = 1;
        break;
    case 12: /* 16-bit depth, RGB 565 */
        p.rgb[0] = ex5(v >> 11), p.rgb[1] = ex6(v >> 5), p.rgb[2] = ex5(v);
        p.depth = (uint16_t)(v >> 16), p.has_color = p.has_depth = 1;
        break;
    case 13: /* 16-bit depth, RGB x555 (the attract movie) */
        p.rgb[0] = ex5(v >> 10), p.rgb[1] = ex5(v >> 5), p.rgb[2] = ex5(v);
        p.depth = (uint16_t)(v >> 16), p.has_color = p.has_depth = 1;
        break;
    case 14: /* 16-bit depth, ARGB 1555 */
        p.rgb[0] = ex5(v >> 10), p.rgb[1] = ex5(v >> 5), p.rgb[2] = ex5(v);
        p.a = (v & 0x8000u) ? 0xFF : 0, p.depth = (uint16_t)(v >> 16);
        p.has_color = p.has_alpha = p.has_depth = 1;
        break;
    case 15: /* 16-bit depth */
        p.depth = (uint16_t)v, p.has_depth = 1;
        break;
    default: /* 6 to 11: reserved, nothing */
        break;
    }
    return p;
}

/* The 32-bit formats carry one pixel per source word, the 16-bit ones two (or one per
 * halfword access). */
static int lfb_is_32bit(uint32_t fmt)
{
    return fmt == 4 || fmt == 5 || (fmt >= 12 && fmt <= 14);
}

/* The raw write of one decoded pixel at LFB (x, y): the colour (dithered as fbzMode says) to
 * the write-select buffer, the depth to the aux buffer (nothing under fbzMode bit 18, and only
 * where there is an aux buffer), each where the format carries it; a pixel past the end of the
 * memory is not written, one below it (a y-origin flip past 0) is undefined and stops. */
static const char *lfb_raw(uint32_t base, uint32_t fbz, int64_t x, int64_t y,
                           const struct lfb_pix *px)
{
    if (px->has_color) {
        int64_t p = (int64_t)base + y * (int64_t)f.rowpixels + x;
        if (p < 0)
            return "an LFB write below the frame-buffer memory (the y origin flip gave a "
                   "negative row), which MAME's model does not define";
        if (p < (int64_t)FB_PIXELS) {
            put((uint32_t)p, vfb_dither(fbz, x, y, px->rgb));
            if (vhd_scale())
                vhd_put_rgb((uint32_t)p, px->rgb); /* the shadow: undithered */
        }
    }
    if (px->has_depth && f.auxoffs != NO_BUFFER && !(fbz & 0x40000u)) {
        int64_t p = (int64_t)f.auxoffs + y * (int64_t)f.rowpixels + x;
        if (p < 0)
            return "an LFB depth write below the frame-buffer memory, which MAME's model does "
                   "not define";
        if (p < (int64_t)FB_PIXELS) {
            put((uint32_t)p, px->depth);
            if (vhd_scale())
                vhd_put_raw((uint32_t)p, px->depth);
        }
    }
    return NULL;
}

/* internal_lfb_w for every write format (from MAME's model). The write format (lfbMode bits 0
 * to 3) decodes the source word (lfb_decode); a 32-bit format is one pixel a word, a 16-bit
 * one two (or one per halfword, the lane by address bit 1). lfbMode bit 12 swizzles the bytes
 * and bit 11 swaps the halfwords of a 32-bit source word before decoding; bits 9 and 10 (RGBA
 * lanes) reorder a 32-bit colour's channels (the capture uses lane 0, ARGB). With lfbMode bit 8
 * the pixel goes through the pixel pipeline (pix_draw) with the constant depth and alpha of
 * zaColor; otherwise it is written raw. x is the low 10 bits of the pixel index, y the rest,
 * flipped about the y origin under bit 13; write buffer 2 or 3 writes nothing. Every format is
 * modelled, so no LFB write is dropped. */
const char *vfb_lfb_write(uint32_t off, int size, uint32_t value)
{
    uint32_t lfb = voodoo_reg(R_LFBMODE), fbz = voodoo_reg(R_FBZMODE), fmt = lfb & 0xFu;
    uint32_t base = buffer((lfb >> 4) & 3u, 0), zacolor = voodoo_reg(R_ZACOLOR);
    int is32 = lfb_is_32bit(fmt), pipeline = (lfb & 0x100u) != 0;
    uint32_t pix = is32 ? (off >> 2) : (off >> 2) << 1;
    int64_t x0 = pix & ((1u << LFB_STRIDE) - 1), y = (pix >> LFB_STRIDE) & 0x3FFu;
    int first, last;
    if (lfb & 0x2000u)
        y = yorigin() - y;
    if (cen.on) {
        if (base == NO_BUFFER)
            census_draw(CENSUS_LFB, 1u << DROP_NO_BUFFER);
        else
            census_lfb(lfb, fbz);
    }
    if (base == NO_BUFFER)
        return NULL;
    if (pipeline)
        pix_target(base, f.auxoffs, f.rowpixels);
    first = is32 ? 0 : (size == 4 ? 0 : (int)((off >> 1) & 1));
    last = is32 ? 0 : (size == 4 ? 1 : first);
    for (int k = first; k <= last; k++) {
        uint32_t unit;
        int64_t x = x0 + (is32 ? 0 : k);
        struct lfb_pix px;
        if (is32) {
            unit = value;
            if (lfb & 0x1000u) /* byte swizzle */
                unit = (unit >> 24) | ((unit >> 8) & 0xFF00u) | ((unit << 8) & 0xFF0000u) |
                       (unit << 24);
            if (lfb & 0x800u) /* word swap */
                unit = (unit << 16) | (unit >> 16);
        } else {
            unit = size == 4 ? (value >> (16 * k)) & 0xFFFFu : value & 0xFFFFu;
        }
        px = lfb_decode(fmt, unit);
        if (is32 && px.has_color && (lfb & 0x600u)) { /* RGBA lanes (untested by the capture) */
            uint8_t r = px.rgb[0], g = px.rgb[1], b = px.rgb[2], a = px.a;
            switch ((lfb >> 9) & 3u) {
            case 1: px.rgb[0] = a, px.rgb[1] = b, px.rgb[2] = g, px.a = r; break;
            case 2: px.rgb[0] = g, px.rgb[1] = b, px.rgb[2] = a, px.a = r; break;
            case 3: px.rgb[0] = b, px.rgb[1] = g, px.rgb[2] = r, px.a = a; break;
            default: break;
            }
        }
        if (!px.has_color && !px.has_depth)
            continue;
        if (pipeline) {
            struct pix_in in = {0};
            in.x = (int)x, in.y = (int)y;
            in.r = px.rgb[0], in.g = px.rgb[1], in.b = px.rgb[2];
            in.a = px.has_alpha ? px.a : (int32_t)(zacolor >> 24);
            in.z = (int32_t)(zacolor & 0xFFFFu) << 12; /* the constant Z of zaColor */
            pix_draw(&in);
            if (pix_stop())
                return pix_stop();
            for (int k = 0; k < vhd_scale() * vhd_scale(); k++)
                pix_draw_hd(&in, k); /* the shadow: every sample of the pixel, undithered */
        } else {
            const char *why = lfb_raw(base, fbz, x, y, &px);
            if (why)
                return why;
        }
    }
    return NULL;
}

/* --- fastfillCMD ---------------------------------------------------------------------------- */

/* A fill is full, and clears a buffer's flag, when its rectangle covers the buffer's visible
 * area as the model lays it out: columns 0 to the row's width (fbiInit1) and every row the
 * buffer's size (fbiInit2's pages) holds, a partial last row included, after the y-origin
 * flip. */
static int full_fill(int64_t left, int64_t right, int64_t top, int64_t bottom, int flip)
{
    int64_t rows, lo, hi;
    if (!f.rowpixels || !f.bufpixels || left > 0 || right < (int64_t)f.rowpixels)
        return 0;
    rows = ((int64_t)f.bufpixels + f.rowpixels - 1) / f.rowpixels;
    lo = flip ? yorigin() - (bottom - 1) : top;
    hi = flip ? yorigin() - top : bottom - 1;
    return lo <= 0 && hi >= rows - 1;
}

/* reg_fastfill_w: the rectangle [clipLeft, clipRight) x [clipLowY, clipHighY) of the draw
 * buffer (fbzMode bits 14 and 15; 2 and 3 fill nothing), its RGB with color1 dithered by the
 * unflipped y if fbzMode bit 9, its aux pixels with zaColor's low half if bit 10 and there
 * is an aux buffer; rows flipped about the y origin under fbzMode bit 17. Nothing, in no
 * time, if neither bit is set. Returns the clocks: 2 pixels per clock. */
uint32_t vfb_fastfill(const char **why)
{
    uint32_t fbz = voodoo_reg(R_FBZMODE), lr = voodoo_reg(R_CLIPLR), tb = voodoo_reg(R_CLIPTB);
    int64_t left = (lr >> 16) & 0x3FFu, right = lr & 0x3FFu;
    int64_t top = (tb >> 16) & 0x3FFu, bottom = tb & 0x3FFu;
    uint32_t base = buffer((fbz >> 14) & 3u, 0), za = voodoo_reg(R_ZACOLOR) & 0xFFFFu, pixels;
    uint8_t rgb[3];
    if (cen.on) {
        census_note(CENSUS_FASTFILL, R_FBZMODE, fbz);
        census_draw(CENSUS_FASTFILL, base == NO_BUFFER ? 1u << DROP_NO_BUFFER : 0);
    }
    if (base == NO_BUFFER || !(fbz & 0x600u))
        return 0;
    /* render_tile sorts the corners by y, then gives up when the first corner's x is
     * greater than the second's */
    if (bottom < top) {
        int64_t swap = top;
        top = bottom, bottom = swap;
        if (right > left)
            return 0;
        swap = left, left = right, right = swap;
    } else if (left > right) {
        return 0;
    }
    color1(rgb);
    for (int64_t y = top; y < bottom; y++) {
        int64_t row = (fbz & 0x20000u) ? yorigin() - y : y;
        for (int64_t x = left; x < right; x++) {
            if (fbz & 0x200u) {
                int64_t p = at(base, row, x);
                if (p < 0) {
                    *why = "a fastfill pixel outside the frame-buffer memory, which MAME's "
                           "model does not define";
                    return 0;
                }
                put((uint32_t)p, vfb_dither(fbz, x, y, rgb));
                if (vhd_scale())
                    vhd_put_rgb((uint32_t)p, rgb);
            }
            if ((fbz & 0x400u) && f.auxoffs != NO_BUFFER) {
                int64_t p = at(f.auxoffs, row, x);
                if (p < 0) {
                    *why = "a fastfill depth pixel outside the frame-buffer memory, which "
                           "MAME's model does not define";
                    return 0;
                }
                put((uint32_t)p, (uint16_t)za);
                if (vhd_scale())
                    vhd_put_raw((uint32_t)p, (uint16_t)za);
            }
        }
    }
    if (full_fill(left, right, top, bottom, (fbz & 0x20000u) != 0)) {
        if (fbz & 0x200u)
            set_flag(index_of((fbz >> 14) & 3u, 0), 0);
        if ((fbz & 0x400u) && f.auxoffs != NO_BUFFER)
            set_flag(3, 0);
    }
    pixels = (uint32_t)((bottom - top) * (right - left));
    return pixels / 2;
}

/* --- triangles ------------------------------------------------------------------------------ */

/* vfb_pix_setup: point the pixel pipeline at the current draw buffer (fbzMode bits 14 and 15),
 * the aux buffer and the row pitch, for a test that drives pix_draw directly (hw_driver.c). */
void vfb_pix_setup(void)
{
    pix_target(buffer((voodoo_reg(R_FBZMODE) >> 14) & 3u, 0), f.auxoffs, f.rowpixels);
}

/* The capability rule: the first feature the mode registers enable that the model does not
 * implement, in the order of MAME's pixel pipeline, or VFB_DRAWABLE. Every pixel-pipeline
 * feature (sub-pixel adjust, iterated colour, the colour and alpha combine, chroma key,
 * stipple, the depth test, the alpha mask, alpha test, fog, alpha blending and the depth or
 * alpha write) is now modelled (voodoo_pix.c); a triangle drops only when its colour path
 * takes the TMU texel and the texture path needs a feature still unimplemented (textures,
 * Task 7). The order of the surviving reasons is unchanged. */
int vfb_capability(void)
{
    uint32_t cp = voodoo_reg(R_FBZCOLORPATH);
    if ((cp & 3u) == 1) { /* the colour path selects the TMU texel */
        if (voodoo_reg(R_FBIINIT3) & 0x40u)
            return DROP_TMUS_DISABLED;
        return tmu_capability();
    }
    return VFB_DRAWABLE;
}

/* util::sext of a 24-bit value: MAME's sign-extension of the iterated colour registers. */
static int32_t sext24(uint32_t v)
{
    return (int32_t)((v & 0xFFFFFFu) ^ 0x800000u) - 0x800000;
}

/* clamped_argb of one iterated colour component (voodoo_render.cpp): the iterated value is the
 * 24-bit fixed start shifted up 8 (a .20 value); shifted down 20 it is the 12-bit integer
 * colour, clamped to 0..255 under fbzColorPath bit 28 or pseudo-clamped (0xFFF to 0, 0x100 to
 * 0xFF, else the low byte). */
static int32_t iter_clamp(int32_t iter, uint32_t fbzcp)
{
    uint32_t u = (uint32_t)iter >> 20;
    if (fbzcp & (1u << 28))
        return u > 255 ? 255 : (int32_t)u;
    if (u == 0xFFFu)
        return 0;
    if (u == 0x100u)
        return 0xFF;
    return (int32_t)(u & 0xFFu);
}

/* poly.h's round_coordinate: down, and up only above one half */
static int32_t round_coord(float v)
{
    float fl = floorf(v);
    return (int32_t)fl + (v - fl > 0.5f ? 1 : 0);
}

static float vertex(uint32_t n)
{
    return (float)(int16_t)(uint16_t)voodoo_reg(n) * (1.0f / 16.0f);
}

/* A double to int32, floored and saturated (the shadow's iterated values; no undefined cast). */
static int32_t d2i(double v)
{
    v = floor(v);
    return v < -2147483648.0 ? INT32_MIN : v > 2147483647.0 ? INT32_MAX : (int32_t)v;
}

static int64_t d2l(double v)
{
    v = floor(v);
    return v < -9.2e18 ? INT64_MIN : v > 9.2e18 ? INT64_MAX : (int64_t)v;
}

/* The shadow renderer's pass over a triangle (voodoo_hd.c), after the card's own: the same
 * edges, iterated values and pipeline, sampled on a grid S times finer each way. Shadow
 * scanline Y is sampled at (Y + 0.5) / S, shadow column X spans [round(S * start),
 * round(S * stop)), and sample (X, Y) takes its iterated values at (X + 0.5) / S - 0.5 pixels
 * across and (Y + 0.5) / S - 0.5 down: with S = 1 every one of these is the card's own rule.
 * Pixel (X / S, Y / S) of the card gets sample (Y % S) * S + X % S, the row within the pixel
 * reversed under the y-origin flip so the samples keep the picture's orientation. Clipping
 * is the card's, in its own pixels. A texel never written since reset leaves the sample as it
 * was. Display only: nothing here writes the card's memory or stops the run. */
static void hd_triangle(const float *v1, const float *v2, const float *v3, float d12, float d13,
                        float d23, int32_t ax, int32_t ay, uint32_t fbz, uint32_t cp, int textured,
                        int32_t sr, int32_t sg, int32_t sb, int32_t sa, int32_t sz, int64_t sw,
                        int32_t drdx, int32_t dgdx, int32_t dbdx, int32_t dadx, int32_t dzdx,
                        int64_t dwdx, int32_t drdy, int32_t dgdy, int32_t dbdy, int32_t dady,
                        int32_t dzdy, int64_t dwdy)
{
    int S = vhd_scale();
    int32_t lr = (int32_t)voodoo_reg(R_CLIPLR), tb = (int32_t)voodoo_reg(R_CLIPTB);
    int32_t cl = (lr >> 16) & 0x3FF, cr = lr & 0x3FF, ct = (tb >> 16) & 0x3FF, cb = tb & 0x3FF;
    int32_t Y1 = round_coord(v1[1] * (float)S), Y3 = round_coord(v3[1] * (float)S);
    double ox = (double)(ax >> 4), oy = (double)(ay >> 4);
    for (int32_t Y = Y1; Y < Y3; Y++) {
        float fy = ((float)Y + 0.5f) / (float)S, sx = v1[0] + (fy - v1[1]) * d13, ex;
        int32_t a, b, y = (int32_t)floorf((float)Y / (float)S), row, sy;
        double dy = ((double)Y + 0.5) / S - 0.5 - oy;
        struct tmu_iter it;
        if (fy < v2[1])
            ex = v1[0] + (fy - v1[1]) * d12;
        else
            ex = v2[0] + (fy - v2[1]) * d23;
        a = round_coord(sx * (float)S), b = round_coord(ex * (float)S);
        if (a > b) {
            int32_t swap = a;
            a = b, b = swap;
        }
        if (a >= b)
            continue;
        row = (fbz & 0x20000u) ? yorigin() - y : y;
        sy = Y - y * S;
        if (fbz & 0x20000u)
            sy = S - 1 - sy;
        if (fbz & 0x1u) {
            if (row < ct || row >= cb || a >= cr * S)
                continue;
            if (b > cr * S)
                b = cr * S;
            if (a < cl * S)
                a = cl * S;
        }
        if (textured)
            tmu_iter_start_hd(&it, ((double)a + 0.5) / S - 0.5 - ox, dy, S);
        for (int32_t X = a; X < b; X++) {
            double dx = ((double)X + 0.5) / S - 0.5 - ox;
            int32_t x = (int32_t)floor((double)X / S);
            struct pix_in in = {0};
            in.x = x, in.y = row;
            in.r = iter_clamp((int32_t)((uint32_t)d2i(sr + dy * drdy + dx * drdx) << 8), cp);
            in.g = iter_clamp((int32_t)((uint32_t)d2i(sg + dy * dgdy + dx * dgdx) << 8), cp);
            in.b = iter_clamp((int32_t)((uint32_t)d2i(sb + dy * dbdy + dx * dbdx) << 8), cp);
            in.a = iter_clamp((int32_t)((uint32_t)d2i(sa + dy * dady + dx * dadx) << 8), cp);
            in.z = d2i(sz + dy * dzdy + dx * dzdx);
            in.w = (int64_t)((uint64_t)d2l((double)sw + dy * (double)dwdy + dx * (double)dwdx)
                             << 16);
            if (textured) {
                uint8_t rgba[4];
                int known = tmu_texel(&it, rgba, x, row) == 0;
                tmu_iter_step(&it);
                if (!known)
                    continue;
                in.texel[0] = rgba[0], in.texel[1] = rgba[1], in.texel[2] = rgba[2];
                in.texel[3] = rgba[3];
                in.has_texel = 1;
            }
            pix_draw_hd(&in, sy * S + (X - x * S));
        }
    }
}

/* reg_triangle_w: MAME's render_triangle in single precision without clipping in the
 * polygon manager: the vertices sorted by y; scanlines from round(y1) to round(y3), sampled
 * at y + 0.5; each from the long edge v1 to v3 against v1 to v2 or v2 to v3, the extent
 * [round(start), round(stop)) swapped if reversed, empty if equal. Then fbzMode bit 0 clips
 * to [clipLeft, clipRight) and [clipLowY, clipHighY) on the flipped row. Returns the clocks:
 * 100 for setup and one per pixel of the unclipped extents. */
uint32_t vfb_triangle(const char **why)
{
    uint32_t fbz = voodoo_reg(R_FBZMODE), lr = voodoo_reg(R_CLIPLR), tb = voodoo_reg(R_CLIPTB);
    uint32_t base = buffer((fbz >> 14) & 3u, 0), pixels = 0;
    int32_t ax = (int16_t)(uint16_t)voodoo_reg(R_VERTEX);
    int32_t ay = (int16_t)(uint16_t)voodoo_reg(R_VERTEX + 1);
    float v[3][2], *v1 = v[0], *v2 = v[1], *v3 = v[2], *tmp;
    float d12, d13, d23;
    int32_t y1, y3, cl = (lr >> 16) & 0x3FFu, cr = lr & 0x3FFu;
    int32_t ct = (tb >> 16) & 0x3FFu, cb = tb & 0x3FFu;
    uint32_t cp = voodoo_reg(R_FBZCOLORPATH);
    int cap = vfb_capability(), textured = (cp & 3u) == 1;
    /* the iterated colour, Z and W start values and gradients (MAME's render_triangle setup) */
    int32_t sr = sext24(voodoo_reg(R_STARTR)), sg = sext24(voodoo_reg(R_STARTG));
    int32_t sb = sext24(voodoo_reg(R_STARTB)), sa = sext24(voodoo_reg(R_STARTA));
    int32_t sz = (int32_t)voodoo_reg(R_STARTZ);
    int32_t drdx = sext24(voodoo_reg(R_DRDX)), dgdx = sext24(voodoo_reg(R_DGDX));
    int32_t dbdx = sext24(voodoo_reg(R_DBDX)), dadx = sext24(voodoo_reg(R_DADX));
    int32_t dzdx = (int32_t)voodoo_reg(R_DZDX);
    int32_t drdy = sext24(voodoo_reg(R_DRDY)), dgdy = sext24(voodoo_reg(R_DGDY));
    int32_t dbdy = sext24(voodoo_reg(R_DBDY)), dady = sext24(voodoo_reg(R_DADY));
    int32_t dzdy = (int32_t)voodoo_reg(R_DZDY);
    int64_t sw, dwdx, dwdy;
    voodoo_fbi_w(&sw, &dwdx, &dwdy); /* 16.32, from the fixed or the float W registers */
    if (cen.on)
        census_triangle(cap, base == NO_BUFFER);
    if (base == NO_BUFFER) {
        f.drops[DROP_NO_BUFFER]++; /* MAME returns at once: nothing is written */
        return TRIANGLE_SETUP_CLOCKS;
    }
    for (int i = 0; i < 3; i++) {
        v[i][0] = vertex(R_VERTEX + 2u * (uint32_t)i);
        v[i][1] = vertex(R_VERTEX + 2u * (uint32_t)i + 1);
    }
    if (v2[1] < v1[1])
        tmp = v1, v1 = v2, v2 = tmp;
    if (v3[1] < v2[1]) {
        tmp = v2, v2 = v3, v3 = tmp;
        if (v2[1] < v1[1])
            tmp = v1, v1 = v2, v2 = tmp;
    }
    y1 = round_coord(v1[1]);
    y3 = round_coord(v3[1]);
    d12 = v2[1] == v1[1] ? 0.0f : (v2[0] - v1[0]) / (v2[1] - v1[1]);
    d13 = v3[1] == v1[1] ? 0.0f : (v3[0] - v1[0]) / (v3[1] - v1[1]);
    d23 = v3[1] == v2[1] ? 0.0f : (v3[0] - v2[0]) / (v3[1] - v2[1]);
    /* sub-pixel adjustment: shift the iterated starts from vertex A's integer position to its
     * sampled centre (fbzColorPath bit 26; voodoo.cpp's triangle) */
    if (cp & (1u << 26)) {
        int32_t dxs = 8 - (ax & 15), dys = 8 - (ay & 15);
        sr += (dys * drdy + dxs * drdx) >> 4;
        sg += (dys * dgdy + dxs * dgdx) >> 4;
        sb += (dys * dbdy + dxs * dbdx) >> 4;
        sa += (dys * dady + dxs * dadx) >> 4;
        sz += (dys * dzdy + dxs * dzdx) >> 4;
        sw += ((int64_t)dys * dwdy + (int64_t)dxs * dwdx) >> 4;
    }
    /* the TMU's S, T and W get the same shift (MAME's triangle()), held as a per-triangle
     * offset reset here for every textured triangle (0 with no sub-pixel adjust) */
    if (textured)
        tmu_subpixel((cp & (1u << 26)) ? 8 - (ax & 15) : 0,
                     (cp & (1u << 26)) ? 8 - (ay & 15) : 0);
    if (cap != VFB_DRAWABLE) {
        f.drops[cap]++;
        set_flag(index_of((fbz >> 14) & 3u, 0), 1);
        if (fbz & 0x400u) /* the mode writes depth or alpha */
            set_flag(3, 1);
    }
    pix_target(base, f.auxoffs, f.rowpixels);
    for (int32_t y = y1; y < y3; y++) {
        float fy = (float)y + 0.5f, sx = v1[0] + (fy - v1[1]) * d13, ex;
        int32_t a, b, row;
        struct tmu_iter it;
        if (fy < v2[1])
            ex = v1[0] + (fy - v1[1]) * d12;
        else
            ex = v2[0] + (fy - v2[1]) * d23;
        a = round_coord(sx), b = round_coord(ex);
        if (a > b) {
            int32_t swap = a;
            a = b, b = swap;
        }
        if (a >= b)
            a = b = 0;
        pixels += (uint32_t)(b - a);
        if (cap != VFB_DRAWABLE)
            continue; /* only the clocks count */
        row = (fbz & 0x20000u) ? yorigin() - y : y;
        if (fbz & 0x1u) {
            if (row < ct || row >= cb || a >= cr)
                continue;
            if (b > cr)
                b = cr;
            if (a < cl)
                a = cl;
        }
        pix_scanline();
        if (textured)
            tmu_iter_start(&it, a - (ax >> 4), y - (ay >> 4));
        for (int32_t x = a; x < b; x++) {
            int32_t dx = x - (ax >> 4), dy = y - (ay >> 4);
            struct pix_in in = {0};
            in.x = x, in.y = row;
            in.r = iter_clamp((sr + dy * drdy + dx * drdx) << 8, cp);
            in.g = iter_clamp((sg + dy * dgdy + dx * dgdx) << 8, cp);
            in.b = iter_clamp((sb + dy * dbdy + dx * dbdx) << 8, cp);
            in.a = iter_clamp((sa + dy * dady + dx * dadx) << 8, cp);
            in.z = sz + dy * dzdy + dx * dzdx;
            in.w = ((int64_t)sw + (int64_t)dy * dwdy + (int64_t)dx * dwdx) << 16;
            if (textured) {
                uint8_t rgba[4];
                /* x is the pixel's screen column, row its frame-buffer row (the colour
                 * dither's y), both for the per-pixel LOD dither */
                if (tmu_texel(&it, rgba, x, row) != 0) { /* a texel never written since reset */
                    int64_t p = at(base, row, x);
                    if (p < 0) {
                        *why = "a triangle pixel outside the frame-buffer memory, which MAME's "
                               "model does not define";
                        return TRIANGLE_SETUP_CLOCKS + pixels;
                    }
                    unknown((uint32_t)p);
                    tmu_iter_step(&it);
                    continue;
                }
                in.texel[0] = rgba[0], in.texel[1] = rgba[1], in.texel[2] = rgba[2];
                in.texel[3] = rgba[3];
                in.has_texel = 1;
                tmu_iter_step(&it);
            }
            pix_draw(&in);
            if (pix_stop()) {
                *why = pix_stop();
                return TRIANGLE_SETUP_CLOCKS + pixels;
            }
        }
    }
    if (cap == VFB_DRAWABLE && vhd_scale())
        hd_triangle(v1, v2, v3, d12, d13, d23, ax, ay, fbz, cp, textured, sr, sg, sb, sa, sz, sw,
                    drdx, dgdx, dbdx, dadx, dzdx, dwdx, drdy, dgdy, dbdy, dady, dzdy, dwdy);
    return TRIANGLE_SETUP_CLOCKS + pixels;
}
