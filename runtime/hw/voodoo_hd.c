/* voodoo_hd.c: the ENHANCED renderer's shadow frame buffer, a display-only copy of the card's
 * memory at S x S samples per pixel, in 24-bit colour, with no dither.
 *
 * The card's own 2 MB of 16-bit pixels (voodoo_fb.c) stays exactly as the model draws it: the
 * game reads it back, the frame dumps and traces come from it, and it is what is compared
 * with MAME. Alongside it, when a scale is on, every write to that memory is made again here:
 *
 *   - an LFB raw write or a fastfill puts its undithered 24-bit colour (or its 16-bit depth)
 *     into all S x S samples of the pixel (vhd_put_rgb, vhd_put_raw);
 *   - a triangle is rasterised again at S x S sample positions through the same pixel
 *     pipeline in its shadow mode (voodoo_fb.c's vfb_triangle, voodoo_pix.c's pix_draw_hd),
 *     which reads and writes these samples, never dithers and never stops the run, and
 *     samples textures a mipmap level finer per doubling (voodoo_tmu.c's tmu_iter_start_hd).
 *
 * The shadow is indexed by the card's own pixel index, sample k of pixel p at p * S*S + k
 * (row-major within the pixel), so colour and depth share it as they share the card's memory,
 * and the buffers, the aux buffer, swaps, the y-origin flip and rows past a buffer's end need
 * nothing of their own. A colour sample is 0x00RRGGBB; a depth or alpha sample its 16 bits.
 *
 * The output stage (voodoo_screen_hd) reads the displayed buffer's samples through the
 * card's colour table as 8-bit pens, giving a frame S times the card's in each direction.
 *
 * The scale is asked for from any thread (voodoo_hd_request, the window's menu) and taken at
 * the next retrace on the machine thread (vhd_apply), where a new shadow is filled from the
 * card's memory as it is. Nothing here writes the card's state, so a run with the shadow on
 * does exactly what it does without it. */
#include <stdatomic.h>
#include <stdlib.h>

#include "hw.h"

static _Atomic int requested; /* 0 off, else the scale asked for */
static int scale;             /* the scale in force (machine thread) */
static uint32_t *sh;          /* VFB_PIXELS * scale * scale samples */

int vhd_scale(void)
{
    return scale;
}

uint32_t *vhd_samples(void)
{
    return sh;
}

void voodoo_hd_request(int s)
{
    if (s != 0 && s != 2 && s != 4)
        s = 0;
    atomic_store_explicit(&requested, s, memory_order_relaxed);
}

int voodoo_hd_requested(void)
{
    return atomic_load_explicit(&requested, memory_order_relaxed);
}

static uint32_t expand565(uint16_t px)
{
    uint32_t r = (px >> 11) & 0x1Fu, g = (px >> 5) & 0x3Fu, b = px & 0x1Fu;
    return ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) | (b << 3 | b >> 2);
}

void vhd_apply(void)
{
    int want = atomic_load_explicit(&requested, memory_order_relaxed);
    uint32_t aux_lo, aux_hi, n;
    if (want == scale)
        return;
    free(sh);
    sh = NULL;
    scale = 0;
    if (!want)
        return;
    n = (uint32_t)(want * want);
    sh = malloc((size_t)VFB_PIXELS * n * sizeof *sh);
    if (!sh)
        return; /* no memory: the window keeps the card's own picture */
    /* start from the card's memory as it is: colour expanded to 24 bits, the aux buffer's
     * depth or alpha as it is */
    vfb_aux_range(&aux_lo, &aux_hi);
    for (uint32_t p = 0; p < VFB_PIXELS; p++) {
        uint16_t v = vfb_peek(p);
        uint32_t c = (p >= aux_lo && p < aux_hi) ? v : expand565(v);
        for (uint32_t k = 0; k < n; k++)
            sh[(size_t)p * n + k] = c;
    }
    scale = want;
}

void vhd_put_rgb(uint32_t p, const uint8_t rgb[3])
{
    uint32_t n = (uint32_t)(scale * scale), c;
    if (!sh || p >= VFB_PIXELS)
        return;
    c = (uint32_t)rgb[0] << 16 | (uint32_t)rgb[1] << 8 | rgb[2];
    for (uint32_t k = 0; k < n; k++)
        sh[(size_t)p * n + k] = c;
}

void vhd_put_raw(uint32_t p, uint16_t v)
{
    uint32_t n = (uint32_t)(scale * scale);
    if (!sh || p >= VFB_PIXELS)
        return;
    for (uint32_t k = 0; k < n; k++)
        sh[(size_t)p * n + k] = v;
}
