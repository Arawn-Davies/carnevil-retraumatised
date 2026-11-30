/* upscale_driver.c: the texture upscaler (runtime/hw/voodoo_upscale.c, tex_upscale) on synthetic
 * images, for tests/test_upscale.py. No GL, no game data.
 *
 * Usage: upscale_driver  (every check, one line each)
 *
 *   size N W H R            tex_upscale's result R (0 or -1) for factor N on a W x H image; for
 *                           R 0 the output was (W N) x (H N) and nothing past it was written
 *   flat N CHANGED          a 16 x 16 image of one colour: output texels not that colour
 *   diag N MAXDEV WIDTH MID STEP
 *                           a 32 x 32 hard diagonal staircase (black where x > y, white
 *                           elsewhere), interior rows: MAXDEV the largest distance (output
 *                           texels, x100) between where a row crosses half grey and the ideal
 *                           line through the staircase's step midpoints; WIDTH the most texels
 *                           of a row that are neither black nor white; MID the texels in between
 *                           over the image (anti-aliasing); STEP the same MAXDEV for a nearest
 *                           (replicating) magnifier, the reference
 *   chroma N LEAK KEYED     random 64 x 64 texels, a third the chroma key 0xFF00FF and the rest
 *                           pure greens; LEAK the output texels neither exactly the key nor free
 *                           of red and blue; KEYED the key texels out against N^2 times in
 *                           (x1000)
 *   amask N LEAK            the alpha mask: masked texels (alpha 0x80, magenta), unmasked
 *                           (alpha 0xFF, green); LEAK the output texels whose alpha bit 0 and
 *                           colour do not agree (masked not exactly magenta, unmasked with red
 *                           or blue, or alpha bit 0 clear)
 *   alpha N TINT            unkeyed texels of alpha 0 coloured red among opaque greens: TINT the
 *                           output texels of alpha above 0 carrying any red
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../runtime/hw/hw.h"

/* Linked with voodoo_upscale.c alone: its CPU cache's decode is not exercised here. */
int tmu_decode_level(const struct tmu_snapshot *s, const uint8_t *tex, const uint8_t *known,
                     int lod, uint8_t *rgba, int *w, int *h, uint32_t range[2])
{
    (void)s, (void)tex, (void)known, (void)lod, (void)rgba, (void)w, (void)h, (void)range;
    return -1;
}

static uint32_t lcg = 12345u;
static uint32_t rnd(void)
{
    lcg = lcg * 1103515245u + 12345u;
    return lcg >> 8;
}

static void put(uint8_t *p, int r, int g, int b, int a)
{
    p[0] = (uint8_t)r, p[1] = (uint8_t)g, p[2] = (uint8_t)b, p[3] = (uint8_t)a;
}

static void check_size(int n, int w, int h)
{
    struct tex_up_keying k;
    size_t out = (size_t)(w > 0 ? w : 1) * (size_t)(h > 0 ? h : 1) * (size_t)n * (size_t)n;
    uint8_t *src = calloc((size_t)(w > 0 ? w : 1) * (size_t)(h > 0 ? h : 1), 4);
    uint8_t *dst = malloc(4 * out + 64);
    int r, over = 0;
    memset(&k, 0, sizeof k);
    memset(dst, 0xA5, 4 * out + 64);
    for (int i = 0; i < (w > 0 ? w : 1) * (h > 0 ? h : 1); i++)
        put(src + 4 * i, (int)(rnd() & 255), (int)(rnd() & 255), (int)(rnd() & 255), 255);
    r = tex_upscale(src, w, h, n, &k, dst);
    for (int i = 0; i < 64; i++)
        over += dst[4 * out + (size_t)i] != 0xA5;
    printf("size %d %d %d %d %d\n", n, w, h, r, over);
    free(src);
    free(dst);
}

static void check_flat(int n)
{
    struct tex_up_keying k;
    uint8_t src[16 * 16 * 4], *dst = malloc(16 * 16 * 4 * 16);
    int changed = 0;
    memset(&k, 0, sizeof k);
    for (int i = 0; i < 256; i++)
        put(src + 4 * i, 90, 140, 37, 255);
    tex_upscale(src, 16, 16, n, &k, dst);
    for (int i = 0; i < 256 * n * n; i++)
        changed += memcmp(dst + 4 * i, src, 4) != 0;
    printf("flat %d %d\n", n, changed);
    free(dst);
}

/* the largest distance, x100, of the half-grey crossing of each interior row of a 32 x 32
 * staircase magnified to img (W wide) from the ideal line X = Y + n / 2 (output texels, centres
 * at + 0.5): the line through the midpoints of the staircase's vertical steps */
static int diag_dev(const uint8_t *img, int n, int *width)
{
    int W = 32 * n, worst = 0;
    *width = 0;
    for (int Y = 4 * n; Y < 28 * n; Y++) {
        const uint8_t *row = img + 4 * (size_t)Y * (size_t)W;
        double yc = Y + 0.5, ideal = yc + n / 2.0, cross = -1;
        int mid = 0;
        for (int X = 0; X < W; X++)
            mid += row[4 * X] != 0 && row[4 * X] != 255;
        for (int X = 0; X + 1 < W; X++) {
            double a = row[4 * X], b = row[4 * X + 4];
            if (a >= 127.5 && b < 127.5) { /* white (left, x <= y) to black */
                cross = X + 0.5 + (a - 127.5) / (a - b);
                break;
            }
        }
        if (cross >= 0) {
            int dev = (int)(100 * (cross > ideal ? cross - ideal : ideal - cross) + 0.5);
            worst = dev > worst ? dev : worst;
        }
        *width = mid > *width ? mid : *width;
    }
    return worst;
}

static void check_diag(int n)
{
    struct tex_up_keying k;
    uint8_t src[32 * 32 * 4], *dst = malloc(32 * 32 * 4 * 16), *ref = malloc(32 * 32 * 4 * 16);
    int W = 32 * n, mids = 0, width, rw, dev, step;
    memset(&k, 0, sizeof k);
    k.clamp_s = k.clamp_t = 1;
    for (int y = 0; y < 32; y++)
        for (int x = 0; x < 32; x++) {
            int v = x > y ? 0 : 255;
            put(src + 4 * (y * 32 + x), v, v, v, 255);
        }
    tex_upscale(src, 32, 32, n, &k, dst);
    for (int Y = 0; Y < W; Y++)
        for (int X = 0; X < W; X++)
            memcpy(ref + 4 * (Y * W + X), src + 4 * ((Y / n) * 32 + X / n), 4);
    for (int i = 0; i < W * W; i++)
        mids += dst[4 * i] != 0 && dst[4 * i] != 255;
    dev = diag_dev(dst, n, &width);
    step = diag_dev(ref, n, &rw);
    printf("diag %d %d %d %d %d\n", n, dev, width, mids, step);
    free(dst);
    free(ref);
}

static void check_chroma(int n)
{
    struct tex_up_keying k;
    uint8_t *src = malloc(64 * 64 * 4), *dst = malloc(64 * 64 * 4 * 16);
    long leak = 0, kin = 0, kout = 0;
    memset(&k, 0, sizeof k);
    k.chroma = 1, k.key = 0xFF00FFu;
    for (int i = 0; i < 64 * 64; i++) {
        if (rnd() % 3 == 0) {
            put(src + 4 * i, 255, 0, 255, 255);
            kin++;
        } else {
            put(src + 4 * i, 0, (int)(40 + rnd() % 216), 0, 255);
        }
    }
    tex_upscale(src, 64, 64, n, &k, dst);
    for (int i = 0; i < 64 * 64 * n * n; i++) {
        const uint8_t *p = dst + 4 * i;
        int key = p[0] == 255 && p[1] == 0 && p[2] == 255;
        kout += key;
        if (!key && (p[0] || p[2]))
            leak++;
    }
    printf("chroma %d %ld %ld\n", n, leak, kout * 1000 / (kin * n * n));
    free(src);
    free(dst);
}

static void check_amask(int n)
{
    struct tex_up_keying k;
    uint8_t *src = malloc(64 * 64 * 4), *dst = malloc(64 * 64 * 4 * 16);
    long leak = 0;
    memset(&k, 0, sizeof k);
    k.amask = 1;
    for (int i = 0; i < 64 * 64; i++) {
        if (rnd() % 3 == 0)
            put(src + 4 * i, 255, 0, 255, 0x80);
        else
            put(src + 4 * i, 0, (int)(40 + rnd() % 216), 0, 255);
    }
    tex_upscale(src, 64, 64, n, &k, dst);
    for (int i = 0; i < 64 * 64 * n * n; i++) {
        const uint8_t *p = dst + 4 * i;
        if (!(p[3] & 1u))
            leak += !(p[0] == 255 && p[1] == 0 && p[2] == 255 && p[3] == 0x80);
        else
            leak += p[0] || p[2];
    }
    printf("amask %d %ld\n", n, leak);
    free(src);
    free(dst);
}

static void check_alpha(int n)
{
    struct tex_up_keying k;
    uint8_t *src = malloc(64 * 64 * 4), *dst = malloc(64 * 64 * 4 * 16);
    long tint = 0;
    memset(&k, 0, sizeof k);
    for (int i = 0; i < 64 * 64; i++) {
        if (rnd() % 3 == 0)
            put(src + 4 * i, 255, 0, 0, 0);
        else
            put(src + 4 * i, 0, (int)(40 + rnd() % 216), 0, 255);
    }
    tex_upscale(src, 64, 64, n, &k, dst);
    for (int i = 0; i < 64 * 64 * n * n; i++)
        tint += dst[4 * i + 3] > 0 && dst[4 * i] != 0;
    printf("alpha %d %ld\n", n, tint);
    free(src);
    free(dst);
}

int main(void)
{
    static const int SIZES[][2] = {{1, 1}, {3, 5}, {64, 16}, {256, 256}, {257, 4}, {0, 4}};
    for (int n = 1; n <= 4; n++)
        for (size_t i = 0; i < sizeof SIZES / sizeof SIZES[0]; i++)
            check_size(n, SIZES[i][0], SIZES[i][1]);
    for (int n = 2; n <= 4; n += 2) {
        check_flat(n);
        check_diag(n);
        check_chroma(n);
        check_amask(n);
        check_alpha(n);
    }
    return 0;
}
