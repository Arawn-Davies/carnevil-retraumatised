/* dither_filter.c: smooth away the Voodoo 1's ordered dither on the way to the screen.
 *
 * The card draws into a 16-bit RGB 565 frame buffer and, to hide the banding that leaves,
 * adds a 4x4 ordered dither before it truncates each colour (fbzMode's dither bit, which
 * CarnEvil sets). The screen stage (runtime/hw/voodoo_screen.c) turns each 565 pixel into
 * 8-bit RGB through the card's pen tables, so a smooth gradient comes out as a fine checker of
 * neighbouring values one step apart. With the pen tables CarnEvil uses, a step is 8 levels in
 * all three channels (measured on its frames: neighbouring pixels differ by 0, 8 or 16). An
 * arcade CRT blurred that into the colour in between; a sharp LCD, scaled up, shows every dot
 * as grain.
 *
 * The filter is the one 3dfx later built into the Voodoo2/3 video output, in spirit: each
 * output pixel is a 3x3 weighted average (1 2 1 / 2 4 2 / 1 2 1) of its neighbourhood, per
 * channel, taking a neighbour only when it is within one dither step or so of the centre
 * (THRESH: 1.5 steps). Dither differences are averaged out; real edges, text and outlines,
 * whose neighbours differ by more, are left as they are. The edge pixels of the frame use the
 * neighbours that exist.
 *
 * Display only: it runs on the window's thread on a copy of the frame, after the game, the
 * frame dumps and the traces have seen the card's own pixels, so nothing measured against
 * MAME changes. */
#include "dither_filter.h"

#include <stddef.h>

#define THRESH DITHER_FILTER_THRESH /* 1.5 steps of 8 levels (dither_filter.h) */

static inline int absdiff(int a, int b)
{
    return a > b ? a - b : b - a;
}

void dither_filter(const uint32_t *src, uint32_t *dst, int width, int height)
{
    static const int wt[3][3] = {{1, 2, 1}, {2, 4, 2}, {1, 2, 1}};
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            uint32_t c = src[(size_t)y * (size_t)width + (size_t)x];
            int cr = (int)(c >> 16) & 0xFF, cg = (int)(c >> 8) & 0xFF, cb = (int)c & 0xFF;
            int sr = 0, sg = 0, sb = 0, wr = 0, wg = 0, wb = 0;
            for (int dy = -1; dy <= 1; dy++) {
                int yy = y + dy;
                if (yy < 0 || yy >= height)
                    continue;
                for (int dx = -1; dx <= 1; dx++) {
                    int xx = x + dx, k, r, g, b;
                    uint32_t n;
                    if (xx < 0 || xx >= width)
                        continue;
                    n = src[(size_t)yy * (size_t)width + (size_t)xx];
                    k = wt[dy + 1][dx + 1];
                    r = (int)(n >> 16) & 0xFF;
                    g = (int)(n >> 8) & 0xFF;
                    b = (int)n & 0xFF;
                    if (absdiff(r, cr) <= THRESH) {
                        sr += k * r;
                        wr += k;
                    }
                    if (absdiff(g, cg) <= THRESH) {
                        sg += k * g;
                        wg += k;
                    }
                    if (absdiff(b, cb) <= THRESH) {
                        sb += k * b;
                        wb += k;
                    }
                }
            }
            /* the centre always qualifies, so every weight is at least 4 */
            dst[(size_t)y * (size_t)width + (size_t)x] =
                ((uint32_t)((sr + wr / 2) / wr) << 16) | ((uint32_t)((sg + wg / 2) / wg) << 8) |
                (uint32_t)((sb + wb / 2) / wb);
        }
    }
}
