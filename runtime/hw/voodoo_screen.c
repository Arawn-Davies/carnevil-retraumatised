/* voodoo_screen.c: the Voodoo Graphics card's output stage. It turns the displayed (front)
 * frame-buffer buffer into a frame of 0x00RRGGBB pixels, the way MAME's model does when it
 * draws the screen: every 16-bit RGB 565 pixel is looked up in the pen table the card builds
 * from its DAC colour table (clutData), and the visible area is read at the card's row pitch.
 * It also holds the once-per-frame hook the runtime's frame dumps and the replay harness use,
 * and reports whether the displayed buffer holds dropped drawing.
 *
 * docs/analysis/hardware-usage.md, "The Voodoo model", "The DAC colour table and the pens"
 * is the reference; the pen rule is from MAME's model (MAME 0.276's voodoo.cpp: reg_clut_w
 * and the screen_update CLUT-to-pen recompute, read not built). The clut and the pens are the
 * card's, so they live here beside the screen read; voodoo.c calls vscr_clut_write at each
 * clutData write and vscr_vblank once per retrace, the video timing and the displayed buffer
 * come from voodoo_video.c and voodoo_fb.c.
 */
#include <string.h>

#include "hw.h"

/* MAME's pal5bit and pal6bit (src/lib/util/palette.h): a 5- or 6-bit value scaled to 8 bits
 * by replicating its top bits into the low ones. */
static uint8_t pal5(uint32_t v)
{
    v &= 0x1Fu;
    return (uint8_t)((v << 3) | (v >> 2));
}

static uint8_t pal6(uint32_t v)
{
    v &= 0x3Fu;
    return (uint8_t)((v << 2) | (v >> 4));
}

/* The DAC colour table (MAME's m_clut): 33 rgb_t entries, each a 0xAARRGGBB word. A clutData
 * write puts its whole 32-bit value into entry (bits 24 to 31), when that index is 0 to 32,
 * while fbiInit1's video-timing-reset bit (bit 8) is clear; it is ignored otherwise. The pens
 * are rebuilt lazily from the clut when it has changed. */
static struct {
    uint32_t clut[33];
    int dirty;
    uint8_t rtab[32], gtab[64], btab[32];    /* the per-component pens (live) */
    uint8_t rsh[32], gsh[64], bsh[32];       /* the pens the output stage shows */
    int shown_valid;                         /* rsh/gsh/bsh hold a latched frame */
    uint32_t clut_sh[33];                    /* the clut as latched with the shown pens */
    void (*hook)(void *);
    void *arg;
    uint64_t frame_ps; /* the card time (ps since power-on) of the last frame the hook saw */
} s;

#define RGB_R(w) (((w) >> 16) & 0xFFu)
#define RGB_G(w) (((w) >> 8) & 0xFFu)
#define RGB_B(w) ((w) & 0xFFu)
#define REG_FBIINIT1 0x85u

void vscr_reset(void)
{
    memset(&s, 0, sizeof s);
    /* MAME's device_start: entries 0 to 31 a 5-bit grey ramp, entry 32 white. */
    for (uint32_t i = 0; i < 32; i++)
        s.clut[i] = (i << 24) | ((uint32_t)pal5(i) << 16) | ((uint32_t)pal5(i) << 8) | pal5(i);
    s.clut[32] = (32u << 24) | 0x00FFFFFFu;
    s.dirty = 1;
}

/* reg_clut_w: store the whole written word at its index, 0 to 32, unless video timing reset
 * is set; only a change marks the pens dirty. */
void vscr_clut_write(uint32_t data)
{
    uint32_t index = (data >> 24) & 0xFFu;
    if (voodoo_reg(REG_FBIINIT1) & 0x100u) /* fbiInit1 video_timing_reset */
        return;
    if (index <= 32 && s.clut[index] != data) {
        s.clut[index] = data;
        s.dirty = 1;
    }
}

/* The screen_update recompute: the clut is interpolated into the 8-bit pens. Red and blue are
 * taken as 5-bit values scaled to 8 and linearly interpolated between the two clut entries
 * their top 5 bits straddle; green as a 6-bit value likewise. MAME's Midway kludge first: a
 * last entry of 0 with a non-zero entry 31 is treated as white. */
static void recompute(void)
{
    if ((s.clut[32] & 0xFFFFFFu) == 0 && (s.clut[31] & 0xFFFFFFu) != 0)
        s.clut[32] = 0x20FFFFFFu;
    for (uint32_t raw = 0; raw < 32; raw++) {
        uint32_t color = pal5(raw), lo = color >> 3, f = color & 7u;
        s.rtab[raw] = (uint8_t)((RGB_R(s.clut[lo]) * (8 - f) + RGB_R(s.clut[lo + 1]) * f) >> 3);
        s.btab[raw] = (uint8_t)((RGB_B(s.clut[lo]) * (8 - f) + RGB_B(s.clut[lo + 1]) * f) >> 3);
    }
    for (uint32_t raw = 0; raw < 64; raw++) {
        uint32_t color = pal6(raw), lo = color >> 3, f = color & 7u;
        s.gtab[raw] = (uint8_t)((RGB_G(s.clut[lo]) * (8 - f) + RGB_G(s.clut[lo + 1]) * f) >> 3);
    }
    s.dirty = 0;
}

/* The pen of a 16-bit RGB 565 pixel: its red, green and blue fields through the pen tables. */
static uint32_t pen(uint16_t px)
{
    return ((uint32_t)s.rtab[(px >> 11) & 0x1Fu] << 16) |
           ((uint32_t)s.gtab[(px >> 5) & 0x3Fu] << 8) | s.btab[px & 0x1Fu];
}

/* The same through the shown (latched) pens: what the output stage displays. */
static uint32_t pen_shown(uint16_t px)
{
    return ((uint32_t)s.rsh[(px >> 11) & 0x1Fu] << 16) |
           ((uint32_t)s.gsh[(px >> 5) & 0x3Fu] << 8) | s.bsh[px & 0x1Fu];
}

/* Latch the live pens into the shown pens (recomputing them first if the clut changed). */
static void latch_pens(void)
{
    if (s.dirty)
        recompute();
    memcpy(s.rsh, s.rtab, sizeof s.rsh);
    memcpy(s.gsh, s.gtab, sizeof s.gsh);
    memcpy(s.bsh, s.btab, sizeof s.bsh);
    memcpy(s.clut_sh, s.clut, sizeof s.clut_sh);
    s.shown_valid = 1;
}

uint32_t voodoo_pen(uint16_t px)
{
    if (s.dirty)
        recompute();
    return pen(px);
}

int voodoo_screen(uint32_t *xrgb, int cap, int *w, int *h)
{
    uint32_t vw, vh, rowpix, npix;
    const uint16_t *front;
    if (!vvid_visible(&vw, &vh))
        return -1;
    *w = (int)vw;
    *h = (int)vh;
    if (!s.shown_valid) /* no frame latched yet (a direct caller): show the live pens */
        latch_pens();
    front = vfb_front_pixels(&rowpix, &npix);
    for (uint32_t r = 0; r < vh; r++)
        for (uint32_t c = 0; c < vw; c++) {
            uint32_t out = r * vw + c, idx = r * rowpix + c;
            uint16_t px = (front && idx < npix) ? front[idx] : 0;
            if ((int)out < cap)
                xrgb[out] = pen_shown(px);
        }
    return (int)vvid_frame_number();
}

/* The ENHANCED output (voodoo_hd.c's shadow): the displayed buffer's S x S samples a pixel,
 * through 8-bit pens built from the latched clut by the card's own rule (recompute): an 8-bit
 * channel value's top 5 bits pick two neighbouring clut entries and its low 3 bits weigh them,
 * exactly what the 5- and 6-bit pens do with their values scaled to 8 bits. */
int voodoo_screen_hd(uint32_t *xrgb, int cap, int *w, int *h)
{
    uint32_t vw, vh, rowpix, base, n, S = (uint32_t)vhd_scale();
    const uint32_t *sm = vhd_samples();
    uint8_t r8[256], g8[256], b8[256];
    if (!S || !sm || !vvid_visible(&vw, &vh))
        return -1;
    if (!s.shown_valid)
        latch_pens();
    for (uint32_t v = 0; v < 256; v++) {
        uint32_t lo = v >> 3, f = v & 7u;
        r8[v] = (uint8_t)((RGB_R(s.clut_sh[lo]) * (8 - f) + RGB_R(s.clut_sh[lo + 1]) * f) >> 3);
        g8[v] = (uint8_t)((RGB_G(s.clut_sh[lo]) * (8 - f) + RGB_G(s.clut_sh[lo + 1]) * f) >> 3);
        b8[v] = (uint8_t)((RGB_B(s.clut_sh[lo]) * (8 - f) + RGB_B(s.clut_sh[lo + 1]) * f) >> 3);
    }
    *w = (int)(vw * S);
    *h = (int)(vh * S);
    if ((uint64_t)vw * vh * S * S > (uint64_t)cap)
        return -1;
    base = vfb_front_base(&rowpix);
    n = S * S;
    for (uint32_t r = 0; r < vh; r++)
        for (uint32_t c = 0; c < vw; c++) {
            uint64_t idx = (uint64_t)base + (uint64_t)r * rowpix + c;
            for (uint32_t k = 0; k < n; k++) {
                uint32_t px = 0, sy = k / S, sx = k % S;
                if (base != VFB_NO_BUFFER && idx < VFB_PIXELS)
                    px = sm[idx * n + k];
                xrgb[(size_t)(r * S + sy) * (vw * S) + c * S + sx] =
                    (uint32_t)r8[(px >> 16) & 0xFFu] << 16 | (uint32_t)g8[(px >> 8) & 0xFFu] << 8 |
                    b8[px & 0xFFu];
            }
        }
    return (int)vvid_frame_number();
}

int voodoo_frame_dropped(void)
{
    return vfb_front_dropped();
}

void voodoo_set_frame_hook(void (*fn)(void *), void *arg)
{
    s.hook = fn;
    s.arg = arg;
}

/* Called from voodoo.c once per retrace (the card's frame boundary), with the retrace's card
 * time. Fires the hook the dumps and the replay harness install. */
void vscr_vblank(uint64_t at)
{
    s.frame_ps = at;
    /* The output stage shows the pens as they were at the previous retrace: a clut write
     * during a retrace's vertical blank reaches the screen only from the next frame, as the
     * displayed buffer does for a swap (voodoo_fb.c's vfb_latch_shown). Without this, a
     * palette fade (the attract movie dims its grey ramp through clutData) runs one step ahead
     * of MAME, which captures the frame before the blank's clut writes. */
    if (!s.shown_valid)
        latch_pens(); /* the first frame shows the live pens (nothing earlier to show) */
    if (s.hook)
        s.hook(s.arg);
    latch_pens(); /* latch the live pens for the next frame */
    vhd_apply();  /* a scale the window asked for takes effect between frames */
}

uint64_t voodoo_frame_time_ps(void)
{
    return s.frame_ps;
}
