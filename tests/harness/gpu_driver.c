/* gpu_driver.c: the GPU backend (runtime/ui/gpu/gpu.h) against the CPU ENHANCED renderer
 * (runtime/hw/voodoo_hd.c) on the same synthetic draw events, for tests/test_gpu.py.
 *
 * Usage: gpu_driver SCENARIO SCALE
 *
 * The driver builds one frame's events (a VD_RESEED with a layout of two 512-pixel-wide
 * buffers of 256 rows and an aux buffer after them, a non-linear clut, then the scenario's
 * draws and a VD_FRAME showing buffer 0, 400 x 256 visible) through the batching sink
 * (vdraw_batch_sink), twice: once with the reseed for the CPU renderer, read out with
 * voodoo_screen_hd, and once for the GPU backend, followed by a second, empty frame, since the
 * backend's read-back is one frame behind, read out with gpu_frame. The GPU's replay and
 * read-back run on a second thread, as the program's render thread does (ruling R2), after
 * gpu_open on the main thread.
 *
 * Scenarios:
 *   fill  the card's memory zero, then one fastfill of colour 0x336699 over the whole buffer
 *   seed  the card's memory a pattern (the reseed alone must show it), then two fastfills of
 *         part of the buffer, the second flipped about the y origin
 *   cpuswitch  the CPU renderer at 2x asked for (voodoo_render_request(0, 2)); the GPU turned
 *         on and then off by a CPU reseed; then a fill and a frame at a row pitch whose
 *         targets cannot be made. The backend is off, so it must do nothing: prints only
 *         `requested S`, the renderer then asked for (2: still the CPU's)
 *   texdecodeF  the texture cache (texcache.c, through the gpu_texture_probe hook): a 256 x 256
 *         texture of format F with its nine mip levels, uploaded through the TMU's own texture
 *         writes (tmu_tex_write), even rows before the GPU reseed (seeded from its copy of the
 *         texture memory) and odd rows after (VD_TEX_WRITE events); every level read back
 *         from the cached GL texture and compared with tmu_texel's point sample at each texel's
 *         centre, the LOD held at the level. Prints `levelN W H MISMATCH UNKNOWN` per level
 *         and `builds B`, the textures the cache built
 *   texrewrite  a format 10 texture cached for frame 1; frame 2's batch rewrites all of its
 *         texels; frame 3's writes one word 1 MB away. After each frame the draw's state is
 *         asked for again: `phaseK B NEW OLD`, the builds so far and the level-0 texels that
 *         differ from tmu_texel's samples after that frame's writes (NEW) and before (OLD)
 *   texage  texrewrite, with the cache's generation moved on 3 * 2^31 writes (gpu_texture_age)
 *         between frame 1's get and frame 2's batch: the same output (a wrapped generation must
 *         not hide the rewrite)
 *   texlru  600 one-texel textures at distinct bases asked for in turn (`filled B E`, builds
 *         and entries held), then the first again (`first B E`), then the last (`last B E`)
 *
 * Output, one line each:
 *   no GL context: <reason>             (exit 3) gpu_open failed
 *   cpu W H NUMBER                      the CPU renderer's frame
 *   gpu W H NUMBER                      the GPU backend's frame
 *   pen 0xRRGGBB                        the CPU frame's first pixel
 *   mismatch N [X Y cpu=0x.. gpu=0x..]  pixels that differ, and the first that does
 */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../runtime/hw/hw.h"
#include "../../runtime/hw/vdraw.h"
#include "../../runtime/ui/gpu/gpu.h"

#define ROWPIX 512u
#define BUFPIX 131072u /* 256 rows */
#define VW 400u
#define VH 256u
#define CAP (1 << 22)

static uint16_t fb[VFB_PIXELS];
static uint8_t tex[TMU_TEX_BYTES], known[TMU_TEX_BYTES / 8];
static uint32_t clut[33];
static const char *scenario;
static int scale;
static uint32_t rowpix = ROWPIX; /* the row pitch the fills and frames name */
static uint32_t *cpu_px, *gpu_px;
static int cpu_w, cpu_h, cpu_n, gpu_w, gpu_h, gpu_n = -1;

/* --- what the linked runtime needs and no game provides here (never called) -------------- */

void rt_host_switch(uint8_t *r, cpu_t *c, int kind)
{
    (void)r, (void)c, (void)kind;
    abort();
}

int rt_switch_kind(uint32_t pc)
{
    (void)pc;
    return -1;
}

recomp_fn recomp_lookup(uint32_t addr)
{
    (void)addr;
    return NULL;
}

uint32_t rt_block_cost(uint32_t addr)
{
    (void)addr;
    return 0;
}

/* --- the frame ---------------------------------------------------------------------------- */

static void emit(const struct vdraw_event *e)
{
    vdraw_batch_sink(e, NULL);
}

static void reseed(int gpu)
{
    struct vdraw_event e;
    memset(&e, 0, sizeof e);
    e.kind = VD_RESEED;
    e.u.reseed.scale = scale;
    e.u.reseed.gpu = gpu;
    e.u.reseed.fb = fb;
    e.u.reseed.aux_lo = 2 * BUFPIX;
    e.u.reseed.aux_hi = 3 * BUFPIX;
    e.u.reseed.tex = tex;
    e.u.reseed.tex_known = known;
    memcpy(e.u.reseed.clut, clut, sizeof clut);
    e.u.reseed.rgb_base[0] = 0;
    e.u.reseed.rgb_base[1] = BUFPIX;
    e.u.reseed.rgb_base[2] = VFB_NO_BUFFER;
    e.u.reseed.bufpixels = BUFPIX;
    e.u.reseed.rowpixels = ROWPIX;
    emit(&e);
}

static void fill(int32_t l, int32_t r, int32_t t, int32_t b, uint32_t fbz, uint32_t yorigin,
                 uint32_t rgb)
{
    struct vdraw_event e;
    memset(&e, 0, sizeof e);
    e.kind = VD_FASTFILL;
    e.u.fill.left = l, e.u.fill.right = r, e.u.fill.top = t, e.u.fill.bottom = b;
    e.u.fill.fbz = fbz;
    e.u.fill.rgb_base = 0;
    e.u.fill.aux_base = 2 * BUFPIX;
    e.u.fill.rowpixels = rowpix;
    e.u.fill.yorigin = yorigin;
    e.u.fill.rgb[0] = (uint8_t)(rgb >> 16), e.u.fill.rgb[1] = (uint8_t)(rgb >> 8);
    e.u.fill.rgb[2] = (uint8_t)rgb;
    e.u.fill.za = 0x1234;
    emit(&e);
}

static void frame(uint32_t number)
{
    struct vdraw_event e;
    memset(&e, 0, sizeof e);
    e.kind = VD_FRAME;
    e.u.frame.number = number;
    e.u.frame.visible = 1;
    e.u.frame.vw = VW, e.u.frame.vh = VH;
    e.u.frame.shown_base = 0;
    e.u.frame.rowpixels = rowpix;
    emit(&e);
}

/* The scenario's frame (number 1), for the CPU renderer (gpu 0) or the GPU backend. */
static void scene(int gpu)
{
    reseed(gpu);
    if (strcmp(scenario, "fill") == 0) {
        fill(0, (int32_t)ROWPIX, 0, (int32_t)(BUFPIX / ROWPIX), 0x600u, 0, 0x336699);
    } else {
        fill(10, 50, 20, 60, 0x200u, 0, 0xC08040);
        fill(100, 180, 5, 40, 0x20200u, 255, 0x20E0A0); /* rows 216..250 */
    }
    frame(1);
}

static void replay_all(void (*fn)(const struct vdraw_batch *))
{
    struct vdraw_batch *b;
    while ((b = vdraw_queue_pop()) != NULL) {
        fn(b);
        vdraw_batch_free(b);
    }
}

static void *render_thread(void *arg)
{
    (void)arg;
    if (strcmp(scenario, "cpuswitch") == 0) {
        /* the GPU on, then a CPU renderer's reseed turns it off; then a fill and a frame
         * naming a row pitch whose targets could not be made (past the GL texture limit) */
        reseed(1);
        frame(1);
        reseed(0);
        rowpix = 1u << 20;
        fill(0, 64, 0, 1, 0x200u, 0, 0x336699);
        frame(2);
        replay_all(gpu_replay);
        return NULL;
    }
    scene(1);
    frame(2);
    replay_all(gpu_replay);
    gpu_n = gpu_frame(gpu_px, CAP, &gpu_w, &gpu_h);
    return NULL;
}

/* --- the texture scenarios ---------------------------------------------------------------- */

/* the pass-through texture combine (tests/test_voodoo_tex.py's PASS): the texel unchanged */
#define PASS ((1u << 12) | (1u << 18) | (1u << 21) | (1u << 27))
#define SEQ_8_DOWNLD (1u << 31) /* textureMode: an 8-bit texture word holds four texels */
#define REG_TEXMODE 0xC0u
#define REG_TLOD 0xC1u
#define REG_TEXBASE 0xC3u
#define TEX_BASE 0x10000u      /* the texture's first byte */
#define LRU_TEXTURES 600
#define LEVEL_TEXELS (256 * 256)

static int tex_format;
static uint32_t lcg;
static uint8_t *level_px[9];       /* the cache's levels as read back, [r, g, b, a] */
static int level_w[9], level_h[9];
static uint8_t *phase_px[3];
static unsigned long phase_stats[3][2], lru_stats[3][2];
static struct tmu_snapshot *snaps; /* the draws' states */

static uint32_t rnd(void)
{
    lcg = lcg * 1664525u + 1013904223u;
    return lcg;
}

/* LOD range [lo, hi] in tLOD's 4.2 lodmin and lodmax */
static uint32_t tlod_range(int lo, int hi)
{
    return (uint32_t)(lo * 4) | (uint32_t)(hi * 4) << 6;
}

/* Every level of the 256 x 256 texture at the TMU's registers, row by row, through the card's
 * texture writes: the rows of the given parity (0, 1), or all of them (-1). */
static void upload(int parity)
{
    int tpw = tex_format < 8 ? 4 : 2; /* texels a word */
    for (uint32_t lod = 0; lod <= 8; lod++) {
        uint32_t size = 256u >> lod, words = size / (uint32_t)tpw ? size / (uint32_t)tpw : 1;
        for (uint32_t tt = 0; tt < size; tt++) {
            if (parity >= 0 && (tt & 1u) != (uint32_t)parity)
                continue;
            for (uint32_t ws = 0; ws < words; ws++)
                tmu_tex_write((lod << 15 | tt << 7 | ws) << 2, rnd());
        }
    }
}

/* The registers of a format F texture at TEX_BASE with LOD range [lo, hi]. */
static void tex_regs(int lo, int hi)
{
    tmu_reg_write(REG_TEXMODE, (uint32_t)tex_format << 8 | PASS |
                                   (tex_format < 8 ? SEQ_8_DOWNLD : 0u));
    tmu_reg_write(REG_TLOD, tlod_range(lo, hi));
    tmu_reg_write(REG_TEXBASE, TEX_BASE >> 3);
}

/* The GPU's reseed with a copy of the live texture memory. */
static void reseed_tex(void)
{
    const uint8_t *k, *m = tmu_memory(&k);
    memcpy(tex, m, sizeof tex);
    memcpy(known, k, sizeof known);
    reseed(1);
}

/* tmu_texel's point sample at the centre of texel (col, row) of level lod, the LOD held there
 * (lodmin = lodmax = lod; the layout does not depend on them); 0, or -1 for an unwritten texel.
 * tLOD is left at [0, 8]. */
static int sample(int lod, int32_t col, int32_t row, uint8_t rgba[4])
{
    struct tmu_iter it;
    double half = (double)(1 << lod) / 2.0, fix = 256.0 * 16777216.0; /* texels to it->s */
    int r;
    memset(&it, 0, sizeof it);
    it.s = ((double)col * (double)(1 << lod) + half) * fix;
    it.t = ((double)row * (double)(1 << lod) + half) * fix;
    it.w = 1.0;
    tmu_reg_write(REG_TLOD, tlod_range(lod, lod));
    r = tmu_texel(&it, rgba, 0, 0);
    tmu_reg_write(REG_TLOD, tlod_range(0, 8));
    return r;
}

/* Texels of level lod of px (w x h) that differ from the card's samples; *unknown counts the
 * samples of unwritten texels. */
static size_t compare_level(int lod, const uint8_t *px, int w, int h, size_t *unknown)
{
    size_t bad = 0;
    *unknown = 0;
    for (int32_t y = 0; y < h; y++)
        for (int32_t x = 0; x < w; x++) {
            uint8_t want[4];
            if (sample(lod, x, y, want) != 0)
                ++*unknown;
            if (memcmp(want, px + 4 * ((size_t)y * (size_t)w + (size_t)x), 4) != 0)
                bad++;
        }
    return bad;
}

/* the level-0 samples, as compare_level's expectation for a phase */
static void level0_samples(uint8_t *out)
{
    for (int32_t y = 0; y < 256; y++)
        for (int32_t x = 0; x < 256; x++)
            (void)sample(0, x, y, out + 4 * ((size_t)y * 256 + (size_t)x));
}

static size_t diff_texels(const uint8_t *a, const uint8_t *b, size_t n)
{
    size_t d = 0;
    for (size_t i = 0; i < n; i++)
        d += memcmp(a + 4 * i, b + 4 * i, 4) != 0;
    return d;
}

/* texrewrite, or texage: texrewrite with the cache's generation moved 3 * 2^31 writes on between
 * frame 1's get and frame 2's rewrite (past 2^32, and 2^31 past it mod 2^32) */
static int rewrite_scenario(void)
{
    return strcmp(scenario, "texrewrite") == 0 || strcmp(scenario, "texage") == 0;
}

static void replay_one(void)
{
    struct vdraw_batch *b = vdraw_queue_pop();
    if (b) {
        gpu_replay(b);
        vdraw_batch_free(b);
    }
}

static void *tex_thread(void *arg)
{
    int w, h;
    unsigned long st[2] = {0, 0};
    (void)arg;
    if (rewrite_scenario()) {
        for (int k = 0; k < 3; k++) {
            if (k == 1 && strcmp(scenario, "texage") == 0)
                gpu_texture_age(3ull << 31);
            replay_one();
            if (gpu_texture_probe(&snaps[k], 0, phase_px[k], &w, &h, phase_stats[k]) != 0)
                phase_stats[k][0] = 9999;
        }
    } else if (strcmp(scenario, "texlru") == 0) {
        replay_all(gpu_replay);
        for (int i = 0; i < LRU_TEXTURES; i++)
            (void)gpu_texture_probe(&snaps[i], 8, NULL, &w, &h, lru_stats[0]);
        (void)gpu_texture_probe(&snaps[0], 8, NULL, &w, &h, lru_stats[1]);
        (void)gpu_texture_probe(&snaps[LRU_TEXTURES - 1], 8, NULL, &w, &h, lru_stats[2]);
    } else {
        replay_all(gpu_replay);
        for (int lod = 0; lod <= 8; lod++)
            if (gpu_texture_probe(&snaps[0], lod, level_px[lod], &level_w[lod], &level_h[lod],
                                  st) != 0)
                level_w[lod] = level_h[lod] = -1;
        phase_stats[0][0] = st[0];
    }
    return NULL;
}

static int tex_main(void)
{
    char err[512];
    pthread_t th;
    uint8_t *want[3];
    snaps = calloc(LRU_TEXTURES, sizeof *snaps);
    for (int i = 0; i < 9; i++)
        level_px[i] = malloc(4 * LEVEL_TEXELS);
    for (int k = 0; k < 3; k++) {
        phase_px[k] = malloc(4 * LEVEL_TEXELS);
        want[k] = malloc(4 * LEVEL_TEXELS);
        if (!phase_px[k] || !want[k])
            return 2;
    }
    if (!snaps || !level_px[8])
        return 2;
    tmu_reset();
    vdraw_set_sink(vdraw_batch_sink, NULL); /* the texture writes' VD_TEX_WRITE events */
    if (rewrite_scenario()) {
        tex_format = 10;
        tex_regs(0, 8);
        lcg = 1;
        upload(-1);
        reseed_tex();
        frame(1);
        tmu_snapshot(&snaps[0]);
        level0_samples(want[0]);
        lcg = 2; /* frame 2: every texel written again, with other values */
        upload(-1);
        frame(2);
        tmu_snapshot(&snaps[1]);
        level0_samples(want[1]);
        /* frame 3: one word 1 MB past the texture, placed by the card's layout from there */
        tmu_reg_write(REG_TEXBASE, (TEX_BASE + 0x100000u) >> 3);
        tmu_tex_write(0, 0x12345678u);
        tmu_reg_write(REG_TEXBASE, TEX_BASE >> 3);
        frame(3);
        tmu_snapshot(&snaps[2]);
        level0_samples(want[2]);
    } else if (strcmp(scenario, "texlru") == 0) {
        tex_format = 10;
        tex_regs(8, 8);
        reseed_tex();
        frame(1);
        for (uint32_t i = 0; i < LRU_TEXTURES; i++) {
            tmu_reg_write(REG_TEXBASE, (TEX_BASE + 8u * i) >> 3);
            tmu_snapshot(&snaps[i]);
        }
    } else {
        tex_format = atoi(scenario + strlen("texdecode"));
        tex_regs(0, 8);
        lcg = 7;
        upload(0);
        reseed_tex();
        upload(1);
        frame(1);
        tmu_snapshot(&snaps[0]);
    }
    vdraw_set_sink(NULL, NULL);
    if (gpu_open(1, err, sizeof err) != 0) {
        printf("no GL context: %s\n", err);
        return 3;
    }
    if (pthread_create(&th, NULL, tex_thread, NULL) != 0)
        return 2;
    pthread_join(th, NULL);
    gpu_close();
    if (rewrite_scenario()) {
        for (int k = 0; k < 3; k++)
            printf("phase%d %lu %zu %zu\n", k + 1, phase_stats[k][0],
                   diff_texels(phase_px[k], want[k], LEVEL_TEXELS),
                   k ? diff_texels(phase_px[k], want[k - 1], LEVEL_TEXELS) : (size_t)0);
    } else if (strcmp(scenario, "texlru") == 0) {
        static const char *const NAMES[3] = {"filled", "first", "last"};
        for (int k = 0; k < 3; k++)
            printf("%s %lu %lu\n", NAMES[k], lru_stats[k][0], lru_stats[k][1]);
    } else {
        for (int lod = 0; lod <= 8; lod++) {
            size_t unknown = 0, bad = (size_t)-1;
            if (level_w[lod] > 0)
                bad = compare_level(lod, level_px[lod], level_w[lod], level_h[lod], &unknown);
            printf("level%d %d %d %zu %zu\n", lod, level_w[lod], level_h[lod], bad, unknown);
        }
        printf("builds %lu\n", phase_stats[0][0]);
    }
    return 0;
}

int main(int argc, char **argv)
{
    char err[512];
    pthread_t th;
    size_t mismatch = 0, first = 0;
    if (argc != 3 || (strcmp(argv[1], "fill") != 0 && strcmp(argv[1], "seed") != 0 &&
                      strcmp(argv[1], "cpuswitch") != 0 && strncmp(argv[1], "tex", 3) != 0)) {
        fprintf(stderr, "usage: gpu_driver fill|seed|cpuswitch|texdecodeF|texrewrite|texage|texlru "
                        "SCALE\n");
        return 2;
    }
    scenario = argv[1];
    scale = atoi(argv[2]);
    if (strncmp(scenario, "tex", 3) == 0)
        return tex_main();
    for (uint32_t i = 0; i < 33; i++) { /* a curve, so the pens are not the identity */
        uint32_t v = i * 255u / 32u, rr = v * v / 255u, gg = 255u - v, bb = (v + 64u) % 256u;
        clut[i] = i << 24 | rr << 16 | gg << 8 | bb;
    }
    if (strcmp(scenario, "seed") == 0)
        for (uint32_t p = 0; p < VFB_PIXELS; p++)
            fb[p] = (uint16_t)((p * 2654435761u) >> 13);
    cpu_px = calloc(CAP, sizeof *cpu_px);
    gpu_px = calloc(CAP, sizeof *gpu_px);
    if (!cpu_px || !gpu_px)
        return 2;

    scene(0);
    replay_all(vhd_replay);
    cpu_n = voodoo_screen_hd(cpu_px, CAP, &cpu_w, &cpu_h);

    if (gpu_open(scale, err, sizeof err) != 0) {
        printf("no GL context: %s\n", err);
        return 3;
    }
    if (strcmp(scenario, "cpuswitch") == 0)
        voodoo_render_request(0, 2); /* the user's choice: the CPU ENHANCED renderer at 2x */
    if (pthread_create(&th, NULL, render_thread, NULL) != 0)
        return 2;
    pthread_join(th, NULL);
    gpu_close();
    if (strcmp(scenario, "cpuswitch") == 0) {
        printf("requested %d\n", voodoo_hd_requested());
        return 0;
    }

    printf("cpu %d %d %d\n", cpu_w, cpu_h, cpu_n);
    printf("gpu %d %d %d\n", gpu_w, gpu_h, gpu_n);
    printf("pen 0x%06X\n", (unsigned)cpu_px[0]);
    if (cpu_n < 0 || gpu_n < 0 || cpu_w != gpu_w || cpu_h != gpu_h) {
        printf("mismatch -1\n");
        return 0;
    }
    for (size_t i = 0; i < (size_t)cpu_w * (size_t)cpu_h; i++)
        if (cpu_px[i] != gpu_px[i] && mismatch++ == 0)
            first = i;
    if (mismatch)
        printf("mismatch %zu %zu %zu cpu=0x%06X gpu=0x%06X\n", mismatch, first % (size_t)cpu_w,
               first / (size_t)cpu_w, (unsigned)cpu_px[first], (unsigned)gpu_px[first]);
    else
        printf("mismatch 0\n");
    return 0;
}
