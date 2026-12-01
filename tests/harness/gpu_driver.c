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
 *   swap  seed's frame, then a new clut latched (VD_CLUT), the buffers swapped (VD_SWAP) and
 *         the frame showing buffer 1; prints `front N` too, the pixels where the CPU frame is
 *         not buffer 0 through the new clut
 *   restage  (SCALE 4, the open's) a reseed at 4x with a row pitch of 256 and 128 rows a
 *         buffer, then the usual layout at 2x (512, 256 rows): the same 1024 x 512 targets,
 *         four times the 1x LFB staging;
 *         then raw LFB writes past the first layout's staging, compared as fill and seed are,
 *         and `staging P R LP LR`: the pitch and rows the staging was made for, and the
 *         layout's (gpu_lfb_staging), which must agree
 *   cpuswitch  the CPU renderer at 2x asked for (voodoo_render_request(0, 2)); the GPU turned
 *         on and then off by a CPU reseed; then a fill and a frame at a row pitch whose
 *         targets cannot be made. The backend is off, so it must do nothing: prints only
 *         `requested S`, the renderer then asked for (2: still the CPU's)
 *   forcefail  gpu_open under CARNEVIL_GPU_FORCE_FAIL, as the window opens it. With =1 the open
 *         fails before any GL call (so this needs no GL context) and its reason is said in the
 *         fallback line (gpu_say_unavailable, as window.c's gpu_ready says it): prints `open -1`.
 *         With =late the open succeeds and the render thread gives up at its first batch
 *         (gpu.c's fail: the line, the accurate picture asked for, the next batch ignored):
 *         prints `open 0`, `failed F` and `requested S` (the CPU 2x asked for before: 0 after)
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
 *   texpalette, texncc  a format 5 (palette) or format 1 (NCC table 0) texture, its tables
 *         random, cached for frame 1; frame 2 changes the table it reads (the palette; NCC
 *         table 0) with no texture write, the base the same; frame 3 changes only the tables it
 *         does not read. Prints `phaseK B NEW OLD` as texrewrite
 *   texlru  600 one-texel textures at distinct bases asked for in turn (`filled B E`, builds
 *         and entries held), then the first again (`first B E`), then the last (`last B E`)
 *   texlevels  one texture under several tLOD words (LEVEL_TLODS): per word `levels TLOD R LO
 *         HI BASE MAX`, gpu_texture_levels's result, the range the cache reports (what a draw
 *         gives the shader) and the GL texture's own base and max levels
 *   tris  64 synthetic triangles (VD_TRIANGLE events built here), one in each cell of an 8 x 8
 *         grid over the visible area on a background fill, of every census fbzColorPath form
 *         and more, Gouraud and flat, textured (two smooth 256 x 256 textures of formats 13 and
 *         10 with all nine levels, written before the reseed) bilinear and point, perspective,
 *         fog modes, Z and W depth, the y-origin flip, stipple, chroma key, alpha mask and
 *         test; drawn by both renderers at SCALE under an identity clut and compared cell by
 *         cell, sample by sample (tris_report)
 *   texdraw  ruling R13: a textured triangle, every texel of its texture written again in the
 *         same batch, then the same triangle one cell right; compared as tris, with `stale`
 *   blend  every alphaMode RGB factor pair (codes 0 to 7 and 15 each side), a blended triangle
 *         over an opaque one per cell, with alpha factors, alpha planes and fog, and the
 *         census's blended words; compared per cell against the cell's stack (build_blend)
 *   depth  the depth test (every function, depth value or zaColor source, Z, W, Z pseudo-float,
 *         bias), the depth and alpha writes, clipping and the colour write off, as stacks of
 *         two or three triangles a cell (build_depth)
 *   census  the blend scenario's nine census cells alone (the fast path's census check)
 *   sprites  point-sampled textured sprites (build_sprites): chroma-keyed, alpha-tested and
 *         alpha-blended edges, compared as the stacked scenarios, with `spritecover`, `fringe`
 *         and `reshaped` (sprites_report); run under CARNEVIL_TEXTURE_FILTER=smooth for the
 *         smooth texture filter's key-aware edges
 *   lfbup the backdrop upscale (CARNEVIL_BACKDROP_UPSCALE, the GPU only): a one-step noise
 *         field and a hard diagonal edge as raw LFB writes (scene_lfbup), measured on the GPU
 *         frame: `noise`, `edge` and `hash` (lfbup_report); the CPU frame replicates them
 *   lfb   raw LFB colour and depth writes, pipeline LFB writes over them (depth-tested,
 *         blended), a fastfill between; compared pixel for pixel, as fill and seed are
 *
 * The triangle comparison classifies each sample of a cell (in target samples, after the
 * flip): within EDGE_EPS of an edge (not compared: the rasterisers' tie-break); or where the
 * CPU pipeline itself is discontinuous, found by running hd_triangle's own sample (a replica
 * here, checked against the CPU frame) DISC_EPS around it (not compared: a texel or mip
 * boundary, a bilinear weight step, an alpha threshold, where float32 and double may part);
 * else compared for coverage and, more than one sample inside every edge, for colour.
 *
 * CARNEVIL_TEXTURE_FILTER=smooth runs both renderers, and the driver's replicas of the CPU's, on
 * the smooth texture filter (voodoo_texfilter); unset or anything else, the authentic one.
 * CARNEVIL_TEXTURE_UPSCALE=2x|4x likewise runs them on the texture upscale (voodoo_texupscale,
 * the replicas through a vup cache of their own; `upscaled N` counts the replica samples that
 * took an upscaled texture); unset or anything else, none.
 *
 * Output, one line each:
 *   no GL context: <reason>             (exit 3) gpu_open failed
 *   cpu W H NUMBER                      the CPU renderer's frame
 *   gpu W H NUMBER                      the GPU backend's frame
 *   pen 0xRRGGBB                        the CPU frame's first pixel
 *   mismatch N [X Y cpu=0x.. gpu=0x..]  pixels that differ, and the first that does
 */
#define _POSIX_C_SOURCE 200809L
#include <math.h>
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
static uint32_t clut[33], clut2[33];
static uint32_t shown;           /* the buffer the frames show (frame) */
static const char *scenario;
static int scale;
static uint32_t rowpix = ROWPIX; /* the row pitch the fills and frames name */
static uint32_t seed_rowpix = ROWPIX, seed_bufpix = BUFPIX; /* the layout reseed names */
static uint32_t staging[4];      /* restage: gpu_lfb_staging after the replay */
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
    e.u.reseed.aux_lo = 2 * seed_bufpix;
    e.u.reseed.aux_hi = 3 * seed_bufpix;
    e.u.reseed.tex = tex;
    e.u.reseed.tex_known = known;
    memcpy(e.u.reseed.clut, clut, sizeof clut);
    e.u.reseed.rgb_base[0] = 0;
    e.u.reseed.rgb_base[1] = seed_bufpix;
    e.u.reseed.rgb_base[2] = VFB_NO_BUFFER;
    e.u.reseed.bufpixels = seed_bufpix;
    e.u.reseed.rowpixels = seed_rowpix;
    emit(&e);
}

static void lfb_raw(uint32_t p, int depth, uint32_t v);

/* restage's reseeds (the backend opened at 4x, so its trial targets are 2048 x 1024): 4x at a
 * row pitch of 256 and 128 rows a buffer, 1024 x 512 targets, then 2x at 512, 256 rows: the
 * same 1024 x 512 targets from four times the 1x LFB staging (final review, T6 minor 2: the
 * staging was kept with the targets) */
static void reseed_restage(int gpu)
{
    int s = scale;
    scale = 4, seed_rowpix = 256, seed_bufpix = 32768;
    reseed(gpu);
    scale = 2, seed_rowpix = ROWPIX, seed_bufpix = BUFPIX;
    reseed(gpu);
    scale = s;
}

/* restage's raw LFB writes, every one past the small layout's staging: colour in buffer 0
 * (the last visible pixel, and one inside), its last pixel in buffer 1, a depth in the aux */
static void restage_writes(void)
{
    lfb_raw(255u * ROWPIX + 399u, 0, 0x40C020);
    lfb_raw(200u * ROWPIX + 10u, 0, 0xE01080);
    lfb_raw(2u * BUFPIX - 1u, 0, 0x102030);
    lfb_raw(2u * BUFPIX + 255u * ROWPIX + 300u, 1, 0x4321);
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
    e.u.frame.shown_base = shown;
    e.u.frame.rowpixels = rowpix;
    emit(&e);
}

/* The swap scenario's latch: a new clut (VD_CLUT, clut2), then the buffers swapped, buffer 1
 * shown (VD_SWAP), and the frames after it naming buffer 1. */
static void latch_swap(void)
{
    struct vdraw_event e;
    memset(&e, 0, sizeof e);
    e.kind = VD_CLUT;
    memcpy(e.u.clut.clut, clut2, sizeof clut2);
    emit(&e);
    memset(&e, 0, sizeof e);
    e.kind = VD_SWAP;
    e.u.swap.front = 1, e.u.swap.back = 0, e.u.swap.shown = 1;
    e.u.swap.front_base = BUFPIX, e.u.swap.back_base = 0, e.u.swap.shown_base = BUFPIX;
    emit(&e);
    shown = BUFPIX;
}

static void scene_lfb(void);

/* The scenario's frame (number 1), for the CPU renderer (gpu 0) or the GPU backend. */
/* lfbup: a field of one-step noise (a flat colour dithered between two neighbouring 565
 * values, a checker: red and blue 0x80 and 0x88, green 0x80 and 0x84) at columns [20, 180),
 * rows [20, 120), and a hard diagonal edge (white where x - 220 <= y - 20,
 * black past it) at columns [220, 380), rows [20, 120), over a fill, all raw LFB writes */
#define NOISE_X0 20
#define NOISE_X1 180
#define EDGE_X0 220
#define EDGE_X1 380
#define UP_Y0 20
#define UP_Y1 120
static void scene_lfbup(void)
{
    fill(0, (int32_t)ROWPIX, 0, (int32_t)(BUFPIX / ROWPIX), 0x600u, 0, 0x203040u);
    for (uint32_t y = UP_Y0; y < UP_Y1; y++)
        for (uint32_t x = NOISE_X0; x < NOISE_X1; x++) {
            uint32_t k = (x ^ y) & 1u;
            lfb_raw(y * ROWPIX + x, 0, (0x80u + k * 8u) << 16 | (0x80u + k * 4u) << 8 |
                                           (0x80u + k * 8u));
        }
    for (uint32_t y = UP_Y0; y < UP_Y1; y++)
        for (uint32_t x = EDGE_X0; x < EDGE_X1; x++)
            lfb_raw(y * ROWPIX + x, 0, x - EDGE_X0 <= y - UP_Y0 ? 0xFFFFFFu : 0x000000u);
}

/* lfbup's measures of the GPU frame (identity pens): `noise SPREAD`, the largest spread of a
 * channel over the noise field's samples three pixels in from its border; `edge WIDTH MID DEV`,
 * over the edge's rows three pixels in from the field's border: the most samples of a row
 * neither black nor white (the pens 0 and 254: past 8 from both), the samples in between over
 * the field (anti-aliasing), and the
 * largest distance (samples, x100) of a row's half-grey crossing from the ideal line through
 * the staircase's step midpoints; `hash H`, an FNV-1a of the whole GPU frame. */
static void lfbup_report(void)
{
    int S = scale, lo[3] = {255, 255, 255}, hi[3] = {0, 0, 0}, width = 0, dev = 0;
    long mid = 0;
    uint64_t hash = 0xCBF29CE484222325ull;
    for (int Y = (UP_Y0 + 3) * S; Y < (UP_Y1 - 3) * S; Y++)
        for (int X = (NOISE_X0 + 3) * S; X < (NOISE_X1 - 3) * S; X++) {
            uint32_t p = gpu_px[(size_t)Y * (size_t)gpu_w + (size_t)X];
            for (int c = 0; c < 3; c++) {
                int v = (int)(p >> (16 - 8 * c) & 0xFFu);
                lo[c] = v < lo[c] ? v : lo[c], hi[c] = v > hi[c] ? v : hi[c];
            }
        }
    for (int Y = (UP_Y0 + 3) * S; Y < (UP_Y1 - 3) * S; Y++) {
        const uint32_t *row = gpu_px + (size_t)Y * (size_t)gpu_w;
        int m = 0;
        double ideal = EDGE_X0 * S + (Y + 0.5) - UP_Y0 * S + S / 2.0, cross = -1;
        for (int X = EDGE_X0 * S; X < EDGE_X1 * S; X++) {
            int g = (int)(row[X] >> 8 & 0xFFu);
            m += g > 8 && g < 246;
        }
        for (int X = EDGE_X0 * S; X + 1 < EDGE_X1 * S; X++) {
            double a = row[X] >> 8 & 0xFFu, b = row[X + 1] >> 8 & 0xFFu;
            if (a >= 127.5 && b < 127.5) {
                cross = X + 0.5 + (a - 127.5) / (a - b);
                break;
            }
        }
        if (cross >= 0) {
            int d = (int)(100 * (cross > ideal ? cross - ideal : ideal - cross) + 0.5);
            dev = d > dev ? d : dev;
        }
        width = m > width ? m : width;
        mid += m;
    }
    for (size_t i = 0; i < (size_t)gpu_w * (size_t)gpu_h; i++)
        hash = (hash ^ gpu_px[i]) * 0x100000001B3ull;
    for (int c = 1; c < 3; c++)
        hi[0] - lo[0] < hi[c] - lo[c] ? (void)(hi[0] = hi[c], lo[0] = lo[c]) : (void)0;
    printf("noise %d\n", hi[0] - lo[0]);
    printf("edge %d %ld %d\n", width, mid, dev);
    printf("hash %016llX\n", (unsigned long long)hash);
}

static void scene(int gpu)
{
    if (strcmp(scenario, "restage") == 0)
        reseed_restage(gpu);
    else
        reseed(gpu);
    shown = 0;
    if (strcmp(scenario, "fill") == 0) {
        fill(0, (int32_t)ROWPIX, 0, (int32_t)(BUFPIX / ROWPIX), 0x600u, 0, 0x336699);
    } else if (strcmp(scenario, "lfb") == 0) {
        scene_lfb();
    } else if (strcmp(scenario, "lfbup") == 0) {
        scene_lfbup();
    } else if (strcmp(scenario, "restage") == 0) {
        restage_writes();
    } else {
        fill(10, 50, 20, 60, 0x200u, 0, 0xC08040);
        fill(100, 180, 5, 40, 0x20200u, 255, 0x20E0A0); /* rows 216..250 */
        if (strcmp(scenario, "swap") == 0)
            latch_swap();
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

/* --- shared by the texture and triangle scenarios ------------------------------------------ */

/* the pass-through texture combine (tests/test_voodoo_tex.py's PASS): the texel unchanged */
#define PASS ((1u << 12) | (1u << 18) | (1u << 21) | (1u << 27))
#define SEQ_8_DOWNLD (1u << 31) /* textureMode: an 8-bit texture word holds four texels */
#define REG_TEXMODE 0xC0u
#define REG_TLOD 0xC1u
#define REG_TEXBASE 0xC3u
#define TEX_BASE 0x10000u      /* the texture's first byte */
#define LRU_TEXTURES 600
#define LEVEL_TEXELS (256 * 256)

static uint32_t lcg;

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

/* --- the triangle scenarios ---------------------------------------------------------------- */

/* the cells: an 8 x 8 grid over the 400 x 256 visible area, one triangle each (tris, texdraw),
 * or the stacked scenarios' grid (blend: 10 x 9) */
static int CELL_W = 50, CELL_H = 32;
#define TRIS 64
#define EDGE_EPS 0.01 /* samples nearer an edge than this (in samples) are on its boundary */
#define DISC_EPS 0.02 /* the CPU pipeline is probed this far (samples) around a sample */
#define BG 0x01FE03u  /* the cells' background, a colour no draw here makes */
#define TEX13 0x10000u /* the two textures' first bytes */
#define TEX10 0x80000u

struct tri_case {
    struct vdraw_tri t;
    int col, row;                    /* its cell, as drawn (after the y-origin flip) */
    const uint8_t *mem, *known;      /* the texture memory the draw sees */
};

static struct tri_case *tc;
static int ntc;
static struct vdraw_event *sev; /* the scene's events after the reseed and the background */
static size_t nsev, capsev;
static uint8_t *tex2, *known2;   /* texdraw: the texture memory after the rewrite */
static uint32_t *scratch;        /* the replica's samples: one a pixel */

/* a pick from 0 to n - 1, from the generator's high bits (its low ones cycle shortly) */
static uint32_t pick(uint32_t n)
{
    return (rnd() >> 8) % n;
}

static double frand(double lo, double hi)
{
    return lo + (hi - lo) * (double)(rnd() >> 8) / 16777216.0;
}

static void push_event(const struct vdraw_event *e)
{
    if (nsev == capsev) {
        capsev = capsev ? 2 * capsev : 4096;
        sev = realloc(sev, capsev * sizeof *sev);
        if (!sev)
            abort();
    }
    sev[nsev++] = *e;
}

static void capture(const struct vdraw_event *e, void *arg)
{
    (void)arg;
    push_event(e);
}

/* A smooth texel value of level lod at texel (i, j): the level's centre in level-0 texels,
 * through sines, with the level tagged in blue (format 10) or intensity and alpha (13). */
static uint32_t smooth_texel(int format, int lod, int i, int j, int phase)
{
    double u = ((double)i + 0.5) * (double)(1 << lod), v = ((double)j + 0.5) * (double)(1 << lod);
    double a = sin(6.283185307 * (u + 13.0 * phase) / 64.0), b = cos(6.283185307 * v / 48.0);
    if (phase)
        a = -a;
    if (format == 10) {
        uint32_t r = (uint32_t)(16.0 + 12.0 * a), g = (uint32_t)(32.0 + 24.0 * b);
        uint32_t bl = (uint32_t)(3 * lod + 4 * phase);
        return r << 11 | g << 5 | bl;
    }
    {
        uint32_t in = (uint32_t)(128.0 + 60.0 * a * b + 10.0 * lod);
        uint32_t al = (uint32_t)(70.0 + 20.0 * lod + 30.0 * sin(6.283185307 * (u + v) / 80.0));
        return al << 8 | in;
    }
}

/* Every level of a 256 x 256 texture of format 10 or 13 at base, smooth, through the card's
 * texture writes (16-bit texels, two a word) */
static void upload_smooth(int format, uint32_t base, int phase)
{
    tmu_reg_write(REG_TEXMODE, (uint32_t)format << 8);
    tmu_reg_write(REG_TLOD, tlod_range(0, 8));
    tmu_reg_write(REG_TEXBASE, base >> 3);
    for (uint32_t lod = 0; lod <= 8; lod++) {
        uint32_t size = 256u >> lod, words = size / 2 ? size / 2 : 1;
        for (uint32_t tt = 0; tt < size; tt++)
            for (uint32_t ws = 0; ws < words; ws++) {
                uint32_t lo = smooth_texel(format, (int)lod, (int)(2 * ws), (int)tt, phase);
                uint32_t hi = smooth_texel(format, (int)lod, (int)(2 * ws + 1), (int)tt, phase);
                tmu_tex_write((lod << 15 | tt << 7 | ws) << 2, lo | hi << 16);
            }
    }
}

/* vfb_triangle's vertex sort and edge slopes, on vertices in pixels */
static void sort_vertices(struct vdraw_tri *t, float v[3][2])
{
    float *v1 = v[0], *v2 = v[1], *v3 = v[2], *tmp;
    if (v2[1] < v1[1])
        tmp = v1, v1 = v2, v2 = tmp;
    if (v3[1] < v2[1]) {
        tmp = v2, v2 = v3, v3 = tmp;
        if (v2[1] < v1[1])
            tmp = v1, v1 = v2, v2 = tmp;
    }
    for (int i = 0; i < 2; i++)
        t->v[0][i] = v1[i], t->v[1][i] = v2[i], t->v[2][i] = v3[i];
    t->d12 = v2[1] == v1[1] ? 0.0f : (v2[0] - v1[0]) / (v2[1] - v1[1]);
    t->d13 = v3[1] == v1[1] ? 0.0f : (v3[0] - v1[0]) / (v3[1] - v1[1]);
    t->d23 = v3[1] == v2[1] ? 0.0f : (v3[0] - v2[0]) / (v3[1] - v2[1]);
}

/* A random triangle in cell (col, row) as drawn, in 1/16 pixels (12.4), vertex A first; under
 * flip the screen y is the drawn one mirrored about the y origin 255 (row = 255 - y). */
static void place(struct tri_case *c, int col, int row, int flip, const int32_t fixed[3][2])
{
    float v[3][2];
    int32_t p[3][2];
    for (;;) {
        double area;
        for (int i = 0; i < 3; i++) {
            if (fixed) {
                p[i][0] = fixed[i][0], p[i][1] = fixed[i][1];
                continue;
            }
            p[i][0] = (int32_t)(16 * (col * CELL_W + 1)) + (int32_t)pick(16 * (CELL_W - 2));
            p[i][1] = (int32_t)(16 * (row * CELL_H + 1)) + (int32_t)pick(16 * (CELL_H - 2));
        }
        area = 0.5 * fabs((double)(p[1][0] - p[0][0]) * (p[2][1] - p[0][1]) -
                          (double)(p[2][0] - p[0][0]) * (p[1][1] - p[0][1])) / 256.0;
        if (fixed || area > 200.0)
            break;
    }
    for (int i = 0; i < 3; i++) {
        if (flip) /* drawn y_d is screen 256 - y: row 255 - y for pixel rows */
            p[i][1] = 16 * 256 - p[i][1];
        v[i][0] = (float)p[i][0] / 16.0f;
        v[i][1] = (float)p[i][1] / 16.0f;
    }
    c->t.ax = p[0][0], c->t.ay = p[0][1];
    sort_vertices(&c->t, v);
    c->col = col, c->row = row;
}

/* The census's fbzColorPath forms (feature-census.txt) and further combine forms */
static const uint32_t CPS[] = {
    0x00000002u, /* census: color1 */
    0x08000001u, /* census: the texel, iterated alpha */
    0x0C000035u, /* census: the texel and its alpha, color0's alpha local */
    0x0C002435u, /* census: the texel scaled by color0 (reverse blend) */
    0x00000000u, /* the iterated colour (Gouraud or flat) */
    0x08000001u | 1u << 9 | 4u << 10 | 1u << 14,     /* iterated to texel by the texel's alpha */
    0x00000002u | 2u << 5 | 3u << 10 | 1u << 13,     /* color1 scaled by Z as the local alpha */
    0x00000000u | 3u << 5 | 3u << 10 | 1u << 13,     /* iterated scaled by W as the local alpha */
    0x00000001u | 1u << 7 | 1u << 8 | 1u << 14,      /* color0 or iterated by texel alpha bit 7 */
    0x00000000u | 1u << 16 | 1u << 25 | 1u << 18 | 2u << 19 | 1u << 23, /* inverted, alpha sub */
    0x00000001u | 2u << 2 | 1u << 4 | 5u << 10 | 1u << 13 | 1u << 15,  /* texel * color0 + a */
};
#define NCPS (sizeof CPS / sizeof CPS[0])
static const uint32_t TEXMODES[] = {0x0C261D0Fu, 0x0C261A0Fu, 0x08241A00u, 0x00000D00u};
static const uint32_t FOGS[] = {0, 0, 0, 0x01u, 0x03u, 0x05u, 0x09u, 0x11u, 0x21u, 0x25u, 0x19u};

/* The coverage counters the test reads: textured bilinear, point, fog on, flipped, W depth */
static int n_bilinear, n_point, n_fog, n_flip, n_wbuf, n_flat, n_gouraud, n_persp;

/* The modes, iterated values and TMU state of triangle i (tris) */
static void modes(struct tri_case *c, int i)
{
    struct vdraw_tri *t = &c->t;
    uint32_t cp = CPS[(size_t)i % NCPS], tm, fogm;
    int flat = (int)pick(2), bigw;
    double g = flat ? 0.0 : 1.2;
    memset(&t->m, 0, sizeof t->m);
    t->m.cp = cp;
    t->m.fbz = 0x200u | (t->yorigin ? 0x20000u : 0) | (pick(2) ? 0x8u : 0) |
               (pick(3) == 0 ? 0x10000u : 0);
    if (pick(8) == 0)
        t->m.fbz |= 0x4u | 0x1000u, t->m.stipple = rnd();
    if (pick(8) == 0)
        t->m.fbz |= 0x2000u; /* the alpha mask */
    if (pick(12) == 0)
        t->m.fbz |= 0x2u; /* chroma key */
    if (pick(4) == 0) /* the alpha test, one of the comparing functions */
        t->m.alpha = 1u | (1u + pick(6)) << 1 | (64u + pick(128)) << 24;
    fogm = FOGS[pick(sizeof FOGS / sizeof FOGS[0])];
    t->m.fog = fogm;
    t->m.zacolor = (uint32_t)(uint16_t)(int16_t)((int)pick(4001) - 2000);
    t->m.color0 = rnd(), t->m.color1 = rnd(), t->m.fogcolor = rnd();
    t->m.chromakey = (cp & 3u) == 2 ? t->m.color1 : rnd();
    for (int e = 0; e < 65; e++) {
        int b = e < 64 ? e * 4 : 252;
        t->m.fogtable[e][0] = (uint8_t)b;
        t->m.fogtable[e][1] = (uint8_t)pick(64);
    }
    /* iterated colour: start at vertex A's pixel, raw 12.12; gradients in colour units a pixel */
    t->sr = (int32_t)(frand(108, 148) * 4096), t->drdx = (int32_t)(frand(-g, g) * 4096);
    t->drdy = (int32_t)(frand(-g, g) * 4096);
    t->sg = (int32_t)(frand(108, 148) * 4096), t->dgdx = (int32_t)(frand(-g, g) * 4096);
    t->dgdy = (int32_t)(frand(-g, g) * 4096);
    t->sb = (int32_t)(frand(108, 148) * 4096), t->dbdx = (int32_t)(frand(-g, g) * 4096);
    t->dbdy = (int32_t)(frand(-g, g) * 4096);
    t->sa = (int32_t)(frand(108, 148) * 4096), t->dadx = (int32_t)(frand(-g, g) * 4096);
    t->dady = (int32_t)(frand(-g, g) * 4096);
    t->sz = (int32_t)(frand(0x4000, 0xC000) * 4096), t->dzdx = (int32_t)(frand(-150, 150) * 4096);
    t->dzdy = (int32_t)(frand(-150, 150) * 4096);
    /* W (16.32): in (0, 1) for the pseudo-float, else 10 to 240 for the W local alpha and fog */
    bigw = ((cp >> 5) & 3u) == 3 || ((fogm & 1u) && !(fogm & 0x20u) && ((fogm >> 3) & 3u) == 3);
    if (bigw) {
        t->sw = (int64_t)(frand(118, 138) * 4294967296.0);
        t->dwdx = (int64_t)(frand(-1.2, 1.2) * 4294967296.0);
        t->dwdy = (int64_t)(frand(-1.2, 1.2) * 4294967296.0);
    } else {
        t->sw = (int64_t)(frand(0.38, 0.42) * 4294967296.0);
        t->dwdx = (int64_t)(frand(-0.003, 0.003) * 4294967296.0);
        t->dwdy = (int64_t)(frand(-0.003, 0.003) * 4294967296.0);
    }
    t->textured = (cp & 3u) == 1;
    flat ? n_flat++ : n_gouraud++;
    n_fog += (fogm & 1u) != 0;
    n_flip += t->yorigin != 0;
    n_wbuf += (t->m.fbz & 0x8u) != 0;
    if (!t->textured)
        return;
    /* the TMU: a census textureMode, its filter, perspective, clamps and format re-drawn */
    tm = TEXMODES[pick(4)];
    tm &= ~(0x0Fu | 0xC0u | 0xF00u);
    tm |= pick(2) ? 0x6u : 0; /* bilinear for both filters, or point */
    tm |= pick(2) ? 0x1u : 0; /* perspective */
    tm |= pick(2) ? 0x8u : 0; /* clamp_neg_w */
    tm |= pick(4) << 6;       /* clamp S, T */
    tm |= (pick(2) ? 10u : 13u) << 8;
    if (i % 7 == 3)
        tm ^= 1u << 20; /* the texture combine's RGB inversion */
    tmu_reg_write(REG_TEXMODE, tm);
    {
        /* [0, 8], [0, 0], [1, 8], bias +1 and -1, lodmin past lodmax (2 and 1), the odd split */
        static const uint32_t TLODS[] = {0x800u, 0x800u, 0x0u, 4u | 32u << 6, 0x800u | 4u << 12,
                                         0x800u | 0x3Cu << 12, 8u | 4u << 6,
                                         4u | 28u << 6 | 1u << 19 | 1u << 18};
        tmu_reg_write(REG_TLOD, TLODS[pick(sizeof TLODS / sizeof TLODS[0])]);
    }
    tmu_reg_write(REG_TEXBASE, (((tm >> 8) & 0xFu) == 10 ? TEX10 : TEX13) >> 3);
    tmu_snapshot(&t->tmu);
    (tm & 0x6u) ? n_bilinear++ : n_point++;
    n_persp += (tm & 1u) != 0;
    {
        /* S and T at vertex A's pixel and their steps a pixel (texels, at w 1), W near 1 */
        static const double GRADS[] = {0.4, 1.0, 2.5, 5.0, 9.0};
        double gs = GRADS[pick(5)] * (pick(2) ? 1 : -1), gt = GRADS[pick(5)] * 0.7;
        double w0 = (tm & 1u) ? frand(0.8, 1.2) : 1.0;
        double dw = (tm & 1u) ? 0.004 : 0.0, k = 4294967296.0;
        double s0 = frand(0, 256) * w0, t0 = frand(0, 256) * w0;
        int32_t dxs = (int32_t)pick(16) - 7, dys = (int32_t)pick(16) - 7;
        t->tmu.starts = (int64_t)(s0 * k), t->tmu.startt = (int64_t)(t0 * k);
        t->tmu.startw = (int64_t)(w0 * k);
        t->tmu.dsdx = (int64_t)(gs * k), t->tmu.dsdy = (int64_t)(frand(-0.5, 0.5) * gs * k);
        t->tmu.dtdx = (int64_t)(frand(-0.5, 0.5) * gt * k), t->tmu.dtdy = (int64_t)(gt * k);
        t->tmu.dwdx = (int64_t)(frand(-dw, dw) * k), t->tmu.dwdy = (int64_t)(frand(-dw, dw) * k);
        /* this triangle's sub-pixel shift (tmu_subpixel's form) */
        t->tmu.subs = ((int64_t)dys * t->tmu.dsdy + (int64_t)dxs * t->tmu.dsdx) >> 4;
        t->tmu.subt = ((int64_t)dys * t->tmu.dtdy + (int64_t)dxs * t->tmu.dtdx) >> 4;
        t->tmu.subw = ((int64_t)dys * t->tmu.dwdy + (int64_t)dxs * t->tmu.dwdx) >> 4;
    }
}

static void common_target(struct vdraw_tri *t)
{
    t->cliplr = 0, t->cliptb = 0;
    t->rgb_base = 0, t->aux_base = 2 * BUFPIX, t->rowpixels = ROWPIX;
}

static void push_tri(const struct tri_case *c)
{
    struct vdraw_event e;
    memset(&e, 0, sizeof e);
    e.kind = VD_TRIANGLE;
    e.u.tri = c->t;
    push_event(&e);
}

/* tris: 64 triangles, one a cell, of every combine form, shading, filter, fog and depth mode */
static void build_tris(void)
{
    const uint8_t *k, *m;
    tmu_reset();
    upload_smooth(13, TEX13, 0);
    upload_smooth(10, TEX10, 0);
    m = tmu_memory(&k);
    memcpy(tex, m, sizeof tex);
    memcpy(known, k, sizeof known);
    lcg = 12345;
    ntc = TRIS;
    for (int i = 0; i < TRIS; i++) {
        struct tri_case *c = &tc[i];
        int flip = pick(3) == 0;
        memset(c, 0, sizeof *c);
        c->t.yorigin = flip ? 255u : 0u;
        place(c, i % 8, i / 8, flip, NULL);
        common_target(&c->t);
        modes(c, i);
        c->mem = tex, c->known = known;
        push_tri(c);
    }
}

/* texdraw (ruling R13): one textured triangle in cell 0, then every texel of its texture
 * written again (VD_TEX_WRITE events in the same batch), then the same triangle moved one cell
 * right, its S and T the same from its vertex A: the second draw must show the new texels. */
static void build_texdraw(void)
{
    const uint8_t *k, *m;
    int32_t p[3][2] = {{16 * 5 + 3, 16 * 3 + 7}, {16 * 44 + 9, 16 * 9 + 1}, {16 * 17 + 5, 16 * 29}};
    tmu_reset();
    upload_smooth(10, TEX10, 0);
    m = tmu_memory(&k);
    memcpy(tex, m, sizeof tex);
    memcpy(known, k, sizeof known);
    ntc = 2;
    for (int i = 0; i < 2; i++) {
        struct tri_case *c = &tc[i];
        struct vdraw_tri *t = &c->t;
        memset(c, 0, sizeof *c);
        place(c, i, 0, 0, p);
        common_target(t);
        t->m.fbz = 0x200u;
        t->m.cp = 0x0C000035u;
        t->sr = t->sg = t->sb = t->sa = 128 << 12;
        t->sw = (int64_t)1 << 31;
        t->textured = 1;
        tmu_reg_write(REG_TEXMODE, 0x0C261A0Fu);
        tmu_reg_write(REG_TLOD, 0x800u);
        tmu_reg_write(REG_TEXBASE, TEX10 >> 3);
        tmu_snapshot(&t->tmu);
        t->tmu.starts = (int64_t)(40.0 * 4294967296.0), t->tmu.startt = (int64_t)(20.0 * 4294967296.0);
        t->tmu.startw = (int64_t)1 << 32;
        t->tmu.dsdx = (int64_t)(1.3 * 4294967296.0), t->tmu.dtdy = (int64_t)(1.1 * 4294967296.0);
        t->tmu.dsdy = (int64_t)(0.2 * 4294967296.0), t->tmu.dwdx = (int64_t)(0.003 * 4294967296.0);
        for (int j = 0; j < 3; j++)
            p[j][0] += 16 * CELL_W;
        if (i == 0) {
            c->mem = tex, c->known = known;
            push_tri(c);
            vdraw_set_sink(capture, NULL); /* the rewrite's VD_TEX_WRITE events */
            upload_smooth(10, TEX10, 1);
            vdraw_set_sink(NULL, NULL);
            m = tmu_memory(&k);
            memcpy(tex2, m, TMU_TEX_BYTES);
            memcpy(known2, k, TMU_TEX_BYTES / 8);
        } else {
            c->mem = tex2, c->known = known2;
            push_tri(c);
        }
    }
}

/* --- the stacked scenarios: blending, the depth test and writes, clipping, the masks -------- */

#define MAXCELLS 96
#define MAXSTACK 3
#define FILL_ZA 0x1234u /* fill()'s aux value: the stacked scenes' background depth or alpha */
static int ncells, cell_first[MAXCELLS], cell_n[MAXCELLS];
static const int CODES[9] = {0, 1, 2, 3, 4, 5, 6, 7, 15}; /* the blend factor codes */
/* the census's fbzMode words of its blended, depth-tested, clipped, flipped triangles */
static const uint32_t CENSUS_FBZ[4] = {0x000B4779u, 0x000342F9u, 0x000B43F9u, 0x00034679u};
/* what the stacked scenes cover (the test reads them) */
static int n_pairs, n_census, n_planes, n_fogdst, n_funcs[8], n_zfloat, n_wbufd, n_zbuf, n_bias,
    n_zasrc, n_coloroff, n_clip, n_equal, n_auxoff;

static int stacked(void)
{
    return strcmp(scenario, "blend") == 0 || strcmp(scenario, "depth") == 0 ||
           strcmp(scenario, "census") == 0 || strcmp(scenario, "sprites") == 0;
}

/* A new case in the cell being built. */
static struct tri_case *stack_push(void)
{
    struct tri_case *c = &tc[ntc++];
    memset(c, 0, sizeof *c);
    cell_n[ncells]++;
    return c;
}

/* A triangle over most of cell (col, row): its top-left corner region to the right and bottom
 * edges, so the cell's lower right is left on the background. */
static void place_big(struct tri_case *c, int col, int row, int flip)
{
    int32_t x0 = col * CELL_W, y0 = row * CELL_H;
    int32_t p[3][2] = {
        {16 * (x0 + 1) + (int32_t)pick(24), 16 * (y0 + 1) + (int32_t)pick(24)},
        {16 * (x0 + CELL_W - 1) - (int32_t)pick(24), 16 * (y0 + 2) + (int32_t)pick(40)},
        {16 * (x0 + 2) + (int32_t)pick(40), 16 * (y0 + CELL_H - 1) - (int32_t)pick(24)}};
    place(c, col, row, flip, p);
}

/* Iterated colour and alpha in range across a cell (no pseudo-clamp wrap), gradients g and ga
 * colour units a pixel; flat when g and ga are 0 */
static void shade(struct vdraw_tri *t, double g, double ga)
{
    t->sr = (int32_t)(frand(90, 165) * 4096), t->drdx = (int32_t)(frand(-g, g) * 4096);
    t->drdy = (int32_t)(frand(-g, g) * 4096);
    t->sg = (int32_t)(frand(90, 165) * 4096), t->dgdx = (int32_t)(frand(-g, g) * 4096);
    t->dgdy = (int32_t)(frand(-g, g) * 4096);
    t->sb = (int32_t)(frand(90, 165) * 4096), t->dbdx = (int32_t)(frand(-g, g) * 4096);
    t->dbdy = (int32_t)(frand(-g, g) * 4096);
    t->sa = (int32_t)(frand(95, 160) * 4096), t->dadx = (int32_t)(frand(-ga, ga) * 4096);
    t->dady = (int32_t)(frand(-ga, ga) * 4096);
}

/* Z (raw 20.12) and W (16.32) across the cell, sloped (both ways within a cell) or flat */
static void depths(struct vdraw_tri *t, int flat)
{
    t->sz = (int32_t)(frand(0x5000, 0xB000) * 4096);
    t->sw = (int64_t)(frand(0.36, 0.44) * 4294967296.0);
    if (flat) {
        t->sz &= ~0xFFF; /* a whole depth, the same at every sample */
        return;
    }
    t->dzdx = (int32_t)(frand(-150, 150) * 4096), t->dzdy = (int32_t)(frand(-150, 150) * 4096);
    t->dwdx = (int64_t)(frand(-0.003, 0.003) * 4294967296.0);
    t->dwdy = (int64_t)(frand(-0.003, 0.003) * 4294967296.0);
}

/* A census textured top: the census's textureMode and colour path (texel scaled by color0), the
 * format 13 texture (its alpha 70 to 250, so the census alpha test at 0x40 cuts some), tLOD
 * [0, 8] */
static void texture_census(struct vdraw_tri *t)
{
    double k = 4294967296.0;
    t->m.cp = 0x0C002435u;
    t->textured = 1;
    tmu_reg_write(REG_TEXMODE, 0x0C261D0Fu);
    tmu_reg_write(REG_TLOD, 0x800u);
    tmu_reg_write(REG_TEXBASE, TEX13 >> 3);
    tmu_snapshot(&t->tmu);
    t->tmu.starts = (int64_t)(frand(0, 256) * k), t->tmu.startt = (int64_t)(frand(0, 256) * k);
    t->tmu.startw = (int64_t)1 << 32;
    t->tmu.dsdx = (int64_t)(frand(0.8, 2.0) * k), t->tmu.dtdy = (int64_t)(frand(0.8, 2.0) * k);
    t->tmu.dsdy = (int64_t)(frand(-0.3, 0.3) * k), t->tmu.dtdx = (int64_t)(frand(-0.3, 0.3) * k);
    t->tmu.dwdx = (int64_t)(frand(-0.002, 0.002) * k);
}

/* A clip rectangle (cliplr, cliptb: left and top inclusive, right and bottom exclusive, in card
 * pixels and target rows) inside cell (col, row), as drawn */
static void clip_in_cell(struct vdraw_tri *t, int col, int row)
{
    uint32_t l = (uint32_t)(col * CELL_W) + 3 + pick(10), r = l + 15 + pick((uint32_t)CELL_W - 30);
    uint32_t tp = (uint32_t)(row * CELL_H) + 2 + pick(6), b = tp + 10 + pick((uint32_t)CELL_H - 20);
    t->cliplr = l << 16 | r;
    t->cliptb = tp << 16 | b;
    n_clip++;
}

static void end_cell(void)
{
    cell_first[ncells + 1] = cell_first[ncells] + cell_n[ncells];
    ncells++;
}

/* blend: every source and destination RGB factor code (0 to 7 and 15) as a pair, one a cell of
 * a 10 x 9 grid (40 x 28), each a blended triangle over an opaque one and the background; the
 * alpha factors, alpha planes (fbzMode bit 18: the destination alpha from the aux buffer, the
 * blended alpha written there), fog (so destination 15, the colour before fog, differs from the
 * fogged colour), and the census's blended words verbatim in the last nine cells (textured,
 * alpha-tested, W-depth-tested, clipped and flipped). */
static void build_blend(void)
{
    const uint8_t *k, *m;
    tmu_reset();
    upload_smooth(13, TEX13, 0);
    m = tmu_memory(&k);
    memcpy(tex, m, sizeof tex);
    memcpy(known, k, sizeof known);
    lcg = 4242;
    CELL_W = 40, CELL_H = 28;
    for (int i = 0; i < 90; i++) {
        int col = i % 10, row = i / 10, census = i >= 81, planes = !census && i % 3 == 0;
        struct tri_case *a, *b;
        if (strcmp(scenario, "census") == 0 && !census)
            continue; /* census: the census cells alone */
        a = stack_push();
        a->t.yorigin = census ? 255u : 0u;
        place_big(a, col, row, census);
        common_target(&a->t);
        shade(&a->t, 1.3, 1.3);
        depths(&a->t, 0);
        a->t.m.fbz = 0x600u | (planes ? 0x40000u : 0) | (census ? 0x30008u : 0);
        a->t.m.zacolor = (uint32_t)pick(64);
        a->mem = tex, a->known = known;
        push_tri(a);
        b = stack_push();
        b->t.yorigin = a->t.yorigin;
        place(b, col, row, census, NULL);
        common_target(&b->t);
        shade(&b->t, 1.3, 1.3);
        depths(&b->t, 0);
        b->mem = tex, b->known = known;
        b->t.m.zacolor = a->t.m.zacolor;
        b->t.m.color0 = rnd(), b->t.m.color1 = rnd(), b->t.m.fogcolor = rnd();
        for (int e = 0; e < 65; e++) {
            b->t.m.fogtable[e][0] = (uint8_t)(e < 64 ? e * 4 : 252);
            b->t.m.fogtable[e][1] = (uint8_t)pick(64);
        }
        if (census) {
            b->t.m.fbz = CENSUS_FBZ[i % 4];
            b->t.m.alpha = i % 2 ? 0x40045119u : 0x00045119u;
            texture_census(&b->t);
            clip_in_cell(&b->t, col, row);
            n_census++;
        } else {
            int src = CODES[i / 9], dst = CODES[i % 9];
            uint32_t sa = i % 4 == 0 ? pick(16) : pick(2) ? 4u : 0u;
            uint32_t da = i % 4 == 1 ? pick(16) : pick(2) ? 4u : 0u;
            b->t.m.fbz = 0x200u | (planes ? 0x40000u : 0) | (pick(2) ? 0x400u : 0);
            b->t.m.alpha = 0x10u | (uint32_t)src << 8 | (uint32_t)dst << 12 | sa << 16 | da << 20;
            if (dst == 15 || i % 5 == 0) {
                b->t.m.fog = FOGS[3 + pick(sizeof FOGS / sizeof FOGS[0] - 3)];
                n_fogdst += dst == 15;
            }
            n_pairs++;
            n_planes += planes;
        }
        push_tri(b);
        end_cell();
    }
}

/* depth: 64 cells (8 x 8 of 50 x 32), each a triangle writing depth (or, under alpha planes,
 * alpha) into the aux buffer, then one depth-tested against it (each depth function, the
 * depth value or zaColor as the source, Z, W, the Z pseudo-float of fbzMode bit 21, the depth
 * bias, the aux write on or off, the colour write off in some, clipped in some), then in some
 * cells a third tested against what the second wrote (the second's colour write off: it is seen
 * only through the third). Equal and not-equal tests also on flat depths, equal everywhere. */
static void build_depth(void)
{
    lcg = 777;
    for (int i = 0; i < 64; i++) {
        int col = i % 8, row = i / 8, flip = i % 5 == 0, mode = i % 4, func = i % 8;
        int coloroff = i % 4 == 1 && i % 8 != 1, planes = i % 7 == 0, zasrc = i % 6 == 0;
        int flat = (func == 2 || func == 5) && i % 3 != 0, third = coloroff || i % 3 == 0;
        uint32_t dbits = mode == 0 ? 0 : mode == 1 ? 0x8u : mode == 2 ? 0x200008u : 0x10008u;
        uint32_t za = (uint32_t)(uint16_t)(int16_t)((int)pick(4001) - 2000);
        struct tri_case *a = stack_push(), *b;
        if (zasrc)
            za = mode == 0 ? 0x7000u + pick(0x2000) : 0x1800u + pick(0x400);
        if (pick(3) == 0)
            dbits |= 0x10000u;
        a->t.yorigin = flip ? 255u : 0u;
        place_big(a, col, row, flip);
        common_target(&a->t);
        shade(&a->t, 1.0, 1.0);
        depths(&a->t, flat);
        a->t.m.fbz = 0x600u | dbits | (flip ? 0x20000u : 0) | (planes ? 0x40000u : 0);
        a->t.m.zacolor = za;
        push_tri(a);
        b = stack_push();
        b->t.yorigin = a->t.yorigin;
        place(b, col, row, flip, NULL);
        common_target(&b->t);
        shade(&b->t, 1.0, 1.0);
        depths(&b->t, flat);
        if (flat)
            b->t.sz = a->t.sz, b->t.sw = a->t.sw, n_equal++;
        b->t.m.zacolor = za;
        b->t.m.fbz = (coloroff ? 0 : 0x200u) | 0x10u | (uint32_t)func << 5 | dbits |
                     (flip ? 0x20000u : 0) | (zasrc ? 0x100000u : 0) |
                     (coloroff || pick(2) ? 0x400u : 0);
        if (i % 4 == 3)
            b->t.m.fbz |= 0x1u, clip_in_cell(&b->t, col, row);
        n_funcs[func]++;
        n_zfloat += mode == 2, n_wbufd += mode == 1 || mode == 3, n_zbuf += mode == 0;
        n_bias += (dbits & 0x10000u) != 0, n_zasrc += zasrc, n_coloroff += coloroff;
        n_planes += planes, n_auxoff += !(b->t.m.fbz & 0x400u);
        push_tri(b);
        if (third) {
            struct tri_case *c = stack_push();
            c->t.yorigin = a->t.yorigin;
            place(c, col, row, flip, NULL);
            common_target(&c->t);
            shade(&c->t, 1.0, 1.0);
            depths(&c->t, 0);
            c->t.m.zacolor = za;
            c->t.m.fbz = 0x200u | 0x10u | (i % 2 ? 1u : 4u) << 5 | dbits | (flip ? 0x20000u : 0);
            push_tri(c);
        }
        end_cell();
    }
}

/* --- the sprites scenario: the smooth texture filter's keyed and alpha-tested edges -------- */

#define TEXKEY 0x100000u   /* sprites: the chroma-keyed RGB 565 sheet (level 0 only) */
#define TEXAI 0x140000u    /* the alpha sheet, format 13 (alpha, intensity) */
#define SPRITE_565 0x2E8Bu /* the keyed sheet's one sprite colour */
#define KEY_565 0xF81Fu    /* its key colour, 0xFF00FF expanded */
#define KEY_RGB 0xFF00FFu
#define SPRITE_I 200u      /* the alpha sheet's intensity where its alpha passes the test */
static int sprite_kind[MAXCELLS]; /* sprites: each cell's kind (build_sprites) */
static int n_kinds[4];

/* The sheets' shape: on a 32-texel grid, discs and diamonds (the curved and diagonal edges
 * point sampling turns into a texel staircase), as the distance inside the edge, in texels. */
static double sprite_inside(uint32_t s, uint32_t t)
{
    double ds = (double)(s % 32u) - 15.5, dt = (double)(t % 32u) - 15.5;
    if ((s / 32u + t / 32u) % 2u)
        return 11.0 - (fabs(ds) + fabs(dt)) * 0.70710678;
    return 11.0 - sqrt(ds * ds + dt * dt);
}

/* Both sheets, 256 x 256 at level 0, through the card's texture writes: the keyed one the
 * sprite colour inside and the key outside; the alpha one alpha 128 + 48 a texel inside the
 * edge (clamped), intensity SPRITE_I where that alpha passes the test (over 0x80) and a dark 40
 * elsewhere (a halo plain bilinear would smear into the edge). */
static uint32_t sprite_texel(int sheet, uint32_t s, uint32_t t)
{
    double d = sprite_inside(s, t), a = 128.0 + 48.0 * d;
    uint32_t al = a < 0 ? 0u : a > 255 ? 255u : (uint32_t)a;
    if (!sheet)
        return d > 0 ? SPRITE_565 : KEY_565;
    return al << 8 | (al > 0x80u ? SPRITE_I : 40u);
}

static void upload_sprites(void)
{
    for (int sheet = 0; sheet < 2; sheet++) {
        tmu_reg_write(REG_TEXMODE, (sheet ? 13u : 10u) << 8);
        tmu_reg_write(REG_TLOD, tlod_range(0, 0));
        tmu_reg_write(REG_TEXBASE, (sheet ? TEXAI : TEXKEY) >> 3);
        for (uint32_t tt = 0; tt < 256; tt++)
            for (uint32_t ws = 0; ws < 128; ws++)
                tmu_tex_write((tt << 7 | ws) << 2, sprite_texel(sheet, 2 * ws, tt) |
                                                       sprite_texel(sheet, 2 * ws + 1, tt) << 16);
    }
}

/* sprites: 64 cells (8 x 8 of 50 x 32), each a point-sampled textured triangle over most of
 * the cell, magnified and turned (S and T 0.2 to 0.6 texels a pixel, kind 3 1.1 to 1.6), as the
 * game draws its HUD sprites and digits, of four kinds by i % 4:
 *   0 the keyed sheet, chroma key on (key 0xFF00FF), the texel straight through;
 *   1 the alpha sheet, alpha-tested (alpha > 0x80), the texel straight through;
 *   2 the alpha sheet alpha-blended (source alpha, 1 - source alpha) over an opaque triangle;
 *   3 the keyed sheet, keyed, the texel scaled by color0 (the census's 0x0C002435), minified.
 * Some cells flipped about the y origin. */
static void build_sprites(void)
{
    const uint8_t *k, *m;
    double kk = 4294967296.0;
    tmu_reset();
    upload_sprites();
    m = tmu_memory(&k);
    memcpy(tex, m, sizeof tex);
    memcpy(known, k, sizeof known);
    lcg = 31337;
    for (int i = 0; i < 64; i++) {
        int col = i % 8, row = i / 8, flip = i % 5 == 0, kind = i % 4;
        double g = kind == 3 ? frand(1.1, 1.6) : frand(0.2, 0.6), an = frand(0, 6.283185307);
        struct tri_case *c;
        struct vdraw_tri *t;
        uint32_t format = kind == 1 || kind == 2 ? 13u : 10u;
        if (kind == 2) { /* the opaque triangle under the blended sprite */
            c = stack_push();
            c->t.yorigin = flip ? 255u : 0u;
            place_big(c, col, row, flip);
            common_target(&c->t);
            shade(&c->t, 1.0, 0.0);
            c->t.m.fbz = 0x200u | (flip ? 0x20000u : 0);
            push_tri(c);
        }
        c = stack_push();
        t = &c->t;
        t->yorigin = flip ? 255u : 0u;
        place_big(c, col, row, flip);
        common_target(t);
        shade(t, 0.0, 0.0);
        t->m.fbz = 0x200u | (flip ? 0x20000u : 0) | (kind == 0 || kind == 3 ? 0x2u : 0);
        t->m.chromakey = KEY_RGB;
        t->m.cp = kind == 3 ? 0x0C002435u : 0x08000005u;
        t->m.color0 = 0xFF000000u | (rnd() & 0xFFFFFFu);
        if (kind == 1)
            t->m.alpha = 1u | 4u << 1 | 0x80u << 24;
        if (kind == 2)
            t->m.alpha = 0x10u | 1u << 8 | 5u << 12;
        t->sw = (int64_t)1 << 31;
        t->textured = 1;
        tmu_reg_write(REG_TEXMODE, 0x08241000u | format << 8); /* point sampled, the texel */
        tmu_reg_write(REG_TLOD, tlod_range(0, 0));
        tmu_reg_write(REG_TEXBASE, (format == 10 ? TEXKEY : TEXAI) >> 3);
        tmu_snapshot(&t->tmu);
        t->tmu.starts = (int64_t)(frand(0, 256) * kk);
        t->tmu.startt = (int64_t)(frand(0, 256) * kk);
        t->tmu.startw = (int64_t)1 << 32;
        t->tmu.dsdx = (int64_t)(g * cos(an) * kk), t->tmu.dtdx = (int64_t)(g * sin(an) * kk);
        t->tmu.dsdy = (int64_t)(-g * sin(an) * kk), t->tmu.dtdy = (int64_t)(g * cos(an) * kk);
        c->mem = tex, c->known = known;
        push_tri(c);
        sprite_kind[ncells] = kind;
        n_kinds[kind]++;
        end_cell();
    }
}

/* sprites' checks over the kinds whose sprite texels are one colour (0 and 1): `fringe CPU
 * GPU`, the drawn samples of either frame whose pen is neither the background's nor that
 * colour's (a tap the key or the test discards leaking colour into the edge: 0 expected), and
 * `reshaped N`, the samples whose coverage under the filter in force differs from the
 * authentic filter's (the stack replica both ways: under smooth, the edges that moved). */
static uint32_t pen_of(uint32_t c);
static uint32_t stack_sample(int k, double xs, double ys, int32_t X, int32_t Y, uint32_t *aux);

static void sprites_report(void)
{
    long fr_cpu = 0, fr_gpu = 0, reshaped = 0;
    int S = scale, f = voodoo_texfilter();
    uint32_t bg = pen_of(BG);
    for (int kc = 0; kc < ncells; kc++) {
        const struct tri_case *c0 = &tc[cell_first[kc]];
        uint32_t want;
        int flip = (c0->t.m.fbz & 0x20000u) != 0;
        if (sprite_kind[kc] > 1)
            continue;
        if (sprite_kind[kc] == 0) {
            uint32_t r5 = SPRITE_565 >> 11, g6 = (SPRITE_565 >> 5) & 0x3Fu;
            uint32_t b5 = SPRITE_565 & 0x1Fu;
            want = pen_of((r5 << 3 | r5 >> 2) << 16 | (g6 << 2 | g6 >> 4) << 8 |
                          (b5 << 3 | b5 >> 2));
        } else {
            want = pen_of(SPRITE_I * 0x010101u);
        }
        for (int32_t Yd = c0->row * CELL_H * S; Yd < (c0->row + 1) * CELL_H * S; Yd++)
            for (int32_t X = c0->col * CELL_W * S; X < (c0->col + 1) * CELL_W * S; X++) {
                size_t at = (size_t)Yd * (size_t)cpu_w + (size_t)X;
                int32_t Y = flip ? ((int32_t)c0->t.yorigin + 1) * S - 1 - Yd : Yd;
                uint32_t a, b;
                fr_cpu += cpu_px[at] != bg && cpu_px[at] != want;
                fr_gpu += gpu_px[at] != bg && gpu_px[at] != want;
                a = stack_sample(kc, X + 0.5, Y + 0.5, X, Y, NULL);
                voodoo_texfilter_set(VHD_TEX_AUTHENTIC);
                b = stack_sample(kc, X + 0.5, Y + 0.5, X, Y, NULL);
                voodoo_texfilter_set(f);
                reshaped += (a == bg) != (b == bg);
            }
    }
    printf("spritecover %d %d %d %d\n", n_kinds[0], n_kinds[1], n_kinds[2], n_kinds[3]);
    printf("fringe %ld %ld\n", fr_cpu, fr_gpu);
    printf("reshaped %ld\n", reshaped);
}

/* --- the LFB scenario --------------------------------------------------------------------- */

static void lfb_raw(uint32_t p, int depth, uint32_t v)
{
    struct vdraw_event e;
    memset(&e, 0, sizeof e);
    e.kind = VD_LFB_PIXEL;
    e.u.lfb.p = p;
    if (depth) {
        e.u.lfb.has_depth = 1;
        e.u.lfb.depth = (uint16_t)v;
    } else {
        e.u.lfb.has_color = 1;
        e.u.lfb.rgb[0] = (uint8_t)(v >> 16), e.u.lfb.rgb[1] = (uint8_t)(v >> 8);
        e.u.lfb.rgb[2] = (uint8_t)v;
    }
    emit(&e);
}

/* A pipeline LFB pixel as vfb_lfb_write emits it: the colour and alpha as entered, the constant
 * Z of zaColor's low 16 bits, with the modes given */
static void lfb_pipe(int32_t x, int32_t y, uint32_t rgba, uint32_t fbz, uint32_t alpha,
                     uint32_t zacolor, uint32_t fog)
{
    struct vdraw_event e;
    struct vdraw_lfb *l = &e.u.lfb;
    memset(&e, 0, sizeof e);
    e.kind = VD_LFB_PIXEL;
    l->pipeline = 1;
    l->in.x = x, l->in.y = y;
    l->in.r = (int32_t)(rgba >> 24), l->in.g = (int32_t)(rgba >> 16 & 0xFFu);
    l->in.b = (int32_t)(rgba >> 8 & 0xFFu), l->in.a = (int32_t)(rgba & 0xFFu);
    l->in.z = (int32_t)(zacolor & 0xFFFFu) << 12;
    l->m.fbz = fbz, l->m.alpha = alpha, l->m.zacolor = zacolor, l->m.fog = fog;
    l->m.fogcolor = 0x00406080u;
    l->rgb_base = 0, l->aux_base = 2 * BUFPIX, l->rowpixels = ROWPIX;
    emit(&e);
}

/* lfb: raw colour and depth writes, pipeline writes depth-tested against them, blended, some
 * with alpha planes and fog, raw writes over those, a fastfill over part of it and raw writes
 * over the fill, in that order; one raw run past the row's end (it lands in the next row, as
 * the card's linear pixel index does). */
static void scene_lfb(void)
{
    fill(0, (int32_t)ROWPIX, 0, (int32_t)(BUFPIX / ROWPIX), 0x600u, 0, 0x203040u);
    for (uint32_t y = 10; y < 70; y++)
        for (uint32_t x = 20; x < 220; x++)
            lfb_raw(y * ROWPIX + x, 0, (x * 5u) << 16 | (y * 3u) << 8 | ((x + y) & 0xFFu));
    for (uint32_t y = 30; y < 90; y++)
        for (uint32_t x = 100; x < 300; x++)
            lfb_raw(2 * BUFPIX + y * ROWPIX + x, 1, (x * 131u + y * 977u) & 0xFFFFu);
    for (int32_t y = 40; y < 70; y++)
        for (int32_t x = 60; x < 180; x++) {
            uint32_t za = (uint32_t)(x * 523 + y * 301) & 0xFFFFu, fbz = 0x200u | 0x400u | 0x10u;
            uint32_t alpha = 0x10u | 1u << 8 | 5u << 12 | 4u << 16;
            fbz |= (uint32_t)(x % 3 ? 1 : 6) << 5;
            if ((x + y) % 5 == 0)
                fbz |= 0x40000u;
            if (y % 4 == 0)
                alpha |= 1u | 4u << 1 | 0x40u << 24;
            lfb_pipe(x, y, (uint32_t)(x * 2) << 24 | (uint32_t)(y * 4) << 16 | 0x8000u |
                               (uint32_t)((x * 7 + y * 3) & 0xFF),
                     fbz, alpha, za, x % 7 == 0 ? 0x21u : 0u);
        }
    for (uint32_t y = 50; y < 55; y++)
        for (uint32_t x = 0; x < 300; x++)
            lfb_raw(y * ROWPIX + x, 0, 0xF0F000u | x);
    fill(150, 250, 60, 80, 0x200u, 0, 0x808080u);
    for (uint32_t y = 65; y < 76; y++)
        for (uint32_t x = 140; x < 260; x++)
            lfb_raw(y * ROWPIX + x, 0, 0x10E0E0u ^ (x * y));
    for (uint32_t x = 480; x < 560; x++) /* past the row's end: row 101, then row 102 */
        lfb_raw(101 * ROWPIX + x, 0, 0xFF00FFu);
}

/* The tris scenarios' frame for the CPU renderer (gpu 0) or the GPU backend. */
static void scene_tris(int gpu)
{
    reseed(gpu);
    fill(0, (int32_t)ROWPIX, 0, (int32_t)(BUFPIX / ROWPIX), stacked() ? 0x600u : 0x200u, 0, BG);
    for (size_t i = 0; i < nsev; i++)
        emit(&sev[i]);
    frame(1);
}

static int tris_scenario(void)
{
    return strcmp(scenario, "tris") == 0 || strcmp(scenario, "texdraw") == 0 || stacked();
}

/* voodoo_screen_hd's pen of a 0x00RRGGBB sample under the driver's clut */
static uint32_t pen_of(uint32_t c)
{
    uint32_t out = 0;
    for (int sh = 0; sh <= 16; sh += 8) {
        uint32_t v = (c >> sh) & 0xFFu, lo = v >> 3, f = v & 7u;
        uint32_t p = (((clut[lo] >> sh) & 0xFFu) * (8 - f) + ((clut[lo + 1] >> sh) & 0xFFu) * f) >> 3;
        out |= p << sh;
    }
    return out;
}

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

/* The pixel and target row of sample (X, Y) of a triangle (screen fine coordinates). */
static int64_t sample_pixel(const struct vdraw_tri *t, int32_t X, int32_t Y, uint32_t base,
                            int32_t *x, int32_t *row)
{
    int32_t y = (int32_t)floor((double)Y / scale);
    *x = (int32_t)floor((double)X / scale);
    *row = (t->m.fbz & 0x20000u) ? (int32_t)t->yorigin - y : y;
    return (int64_t)base + (int64_t)*row * t->rowpixels + *x;
}

/* The texture upscale's texture for a case's draw, as hd_triangle takes it (vup_get on the
 * renderer's own cache): the replicas' own cache, emptied whenever the memory they read moves
 * to another copy (texdraw's rewrite). NULL with the upscale off. */
static long n_upscaled; /* replica samples that read an upscaled texture's draw */
static const struct tmu_up *replica_up(const struct tri_case *c)
{
    static struct vup_cache *cache;
    const struct tmu_up *up;
    static const uint8_t *mem;
    int n = voodoo_texupscale();
    if (!n || !c->t.textured)
        return NULL;
    if (!cache)
        cache = vup_new();
    if (mem != c->mem)
        vup_clear(cache), mem = c->mem;
    up = vup_get(cache, &c->t.tmu, &c->t.m, n, c->mem, c->known);
    n_upscaled += up != NULL;
    return up;
}

/* hd_triangle's sample, by its own rules, at fine screen position (xs, ys) of sample (X, Y)
 * (screen fine coordinates, before the flip), through pix_draw_hd on the scratch samples (one a
 * pixel) with the triangle's aux buffer (aux 1) or none: pix_draw_hd's result, 0 also for an
 * unwritten texel or a pixel outside the memory. Under the smooth texture filter
 * (voodoo_texfilter, as hd_triangle reads it) the texel is taken as its taps. */
static int pipe_sample(const struct tri_case *c, double xs, double ys, int32_t X, int32_t Y,
                       int aux)
{
    const struct vdraw_tri *t = &c->t;
    int S = scale;
    double ox = (double)(t->ax >> 4), oy = (double)(t->ay >> 4);
    double dx = xs / S - 0.5 - ox, dy = ys / S - 0.5 - oy;
    int32_t x, row;
    uint32_t cp = t->m.cp;
    struct pix_in in = {0};
    struct pix_hd target = {&t->m, t->rgb_base, aux ? t->aux_base : VFB_NO_BUFFER, t->rowpixels,
                            scratch, 1};
    struct tmu_taps taps, *tp = voodoo_texfilter() == VHD_TEX_SMOOTH ? &taps : NULL;
    int64_t o = sample_pixel(t, X, Y, t->rgb_base, &x, &row);
    in.x = x, in.y = row;
    in.r = vfb_iter_clamp((int32_t)((uint32_t)d2i(t->sr + dy * t->drdy + dx * t->drdx) << 8), cp);
    in.g = vfb_iter_clamp((int32_t)((uint32_t)d2i(t->sg + dy * t->dgdy + dx * t->dgdx) << 8), cp);
    in.b = vfb_iter_clamp((int32_t)((uint32_t)d2i(t->sb + dy * t->dbdy + dx * t->dbdx) << 8), cp);
    in.a = vfb_iter_clamp((int32_t)((uint32_t)d2i(t->sa + dy * t->dady + dx * t->dadx) << 8), cp);
    in.z = d2i(t->sz + dy * t->dzdy + dx * t->dzdx);
    in.w = (int64_t)((uint64_t)d2l((double)t->sw + dy * (double)t->dwdy + dx * (double)t->dwdx)
                     << 16);
    if (t->textured) {
        struct tmu_iter it;
        uint8_t rgba[4];
        tmu_iter_start_hd(&it, &t->tmu, dx, dy, S);
        if (tmu_texel_up(&t->tmu, c->mem, c->known, &it, rgba, x, row, tp, replica_up(c)) != 0)
            return 0;
        memcpy(in.texel, rgba, 4);
        in.has_texel = 1;
    }
    if (o < 0 || o >= (int64_t)VFB_PIXELS)
        return 0;
    return pix_draw_hd_taps(&target, &in, 0, t->textured ? tp : NULL);
}

/* One triangle's sample alone (tris, texdraw): 1 with its pen in *out, or 0 if the pipeline
 * drew nothing. */
static int replica(const struct tri_case *c, double xs, double ys, int32_t X, int32_t Y,
                   uint32_t *out)
{
    int32_t x, row;
    int64_t o = sample_pixel(&c->t, X, Y, c->t.rgb_base, &x, &row);
    if (o < 0 || o >= (int64_t)VFB_PIXELS)
        return 0;
    scratch[o] = 0xFFFFFFFFu;
    if (!pipe_sample(c, xs, ys, X, Y, 0) || scratch[o] == 0xFFFFFFFFu)
        return 0;
    *out = pen_of(scratch[o]);
    return 1;
}

static int chan_diff(uint32_t a, uint32_t b)
{
    int d = 0;
    for (int sh = 0; sh <= 16; sh += 8) {
        int e = abs((int)((a >> sh) & 0xFFu) - (int)((b >> sh) & 0xFFu));
        d = e > d ? e : d;
    }
    return d;
}

/* Under the texture upscale, a sample (X, Y) the probes find continuous (a step of 2 or less
 * within DISC_EPS) whose GPU pen gpx differs from the CPU's by diff: the least difference from
 * the CPU's pens DISC_EPS around it. The upscaled textures are finer than any other, so their
 * steps are dense; the GPU evaluates a sample's position in float32, the CPU in double, so the
 * GPU's sample can fall on either side of such a step, and the CPU's value on the other side is
 * its own value at the GPU's position. The bar stays 2: the steps over 2 are excluded as
 * discontinuities already; this compares the smaller ones with the side the GPU took. */
static int near_diff(const struct tri_case *c, int32_t X, int32_t Y, uint32_t gpx, int diff)
{
    static const double P[4][2] = {{DISC_EPS, 0}, {-DISC_EPS, 0}, {0, DISC_EPS}, {0, -DISC_EPS}};
    for (int i = 0; i < 4; i++) {
        uint32_t q;
        if (replica(c, X + 0.5 + P[i][0], Y + 0.5 + P[i][1], X, Y, &q) && chan_diff(q, gpx) < diff)
            diff = chan_diff(q, gpx);
    }
    return diff;
}

/* Whether the CPU pipeline is discontinuous at sample (X, Y): probed DISC_EPS around its centre,
 * it draws at some probes and not others, or its pens there spread by more than 2. Samples
 * where float32 and double may legitimately part (a texel or mip boundary under point
 * sampling, a bilinear weight step, the alpha test's or mask's threshold) are such. */
static int discontinuous(const struct tri_case *c, int32_t X, int32_t Y)
{
    static const double P[5][2] = {{0, 0}, {DISC_EPS, 0}, {-DISC_EPS, 0}, {0, DISC_EPS},
                                   {0, -DISC_EPS}};
    uint32_t px[5];
    int drawn[5];
    for (int i = 0; i < 5; i++)
        drawn[i] = replica(c, X + 0.5 + P[i][0], Y + 0.5 + P[i][1], X, Y, &px[i]);
    for (int i = 1; i < 5; i++) {
        if (drawn[i] != drawn[0])
            return 1;
        if (drawn[0] && chan_diff(px[i], px[0]) > 2)
            return 1;
    }
    return 0;
}

struct tri_stats {
    long cover, edge, disc, covbad, interior, bad, exact, replica_bad;
    int maxdiff;
    char first[160];
    /* the stacked scenarios' aux comparison: samples compared, discontinuous, exact, and the
     * largest difference */
    long auxcmp, auxdisc, auxexact;
    int auxmax;
};

/* the GPU's aux target as read back (stacked scenarios) */
static uint16_t *gpu_aux;
static int aux_w, aux_h, aux_ok = -1;
static unsigned long gpu_paths[2]; /* gpu_draw_paths: fast, shader-read */

/* One triangle's cell, CPU frame against GPU frame (drawn coordinates: target samples). */
static void compare_tri(const struct tri_case *c, struct tri_stats *st)
{
    const struct vdraw_tri *t = &c->t;
    int S = scale, flip = (t->m.fbz & 0x20000u) != 0;
    double P[3][2];
    uint32_t bg = pen_of(BG);
    for (int i = 0; i < 3; i++) {
        P[i][0] = (double)t->v[i][0] * S;
        P[i][1] = flip ? ((double)t->yorigin + 1 - t->v[i][1]) * S : (double)t->v[i][1] * S;
    }
    for (int32_t Yd = c->row * CELL_H * S; Yd < (c->row + 1) * CELL_H * S; Yd++)
        for (int32_t X = c->col * CELL_W * S; X < (c->col + 1) * CELL_W * S; X++) {
            double cx = X + 0.5, cy = Yd + 0.5, dmin = 1e30, sgn[3];
            int inside, cd, gd, diff;
            int32_t Y = flip ? ((int32_t)t->yorigin + 1) * S - 1 - Yd : Yd; /* screen */
            uint32_t cpx = cpu_px[(size_t)Yd * (size_t)cpu_w + (size_t)X];
            uint32_t gpx = gpu_px[(size_t)Yd * (size_t)cpu_w + (size_t)X], rp;
            for (int e = 0; e < 3; e++) {
                const double *a = P[e], *b = P[(e + 1) % 3];
                double ex = b[0] - a[0], ey = b[1] - a[1], len = sqrt(ex * ex + ey * ey);
                sgn[e] = (ex * (cy - a[1]) - ey * (cx - a[0])) / len;
                dmin = fabs(sgn[e]) < dmin ? fabs(sgn[e]) : dmin;
            }
            inside = (sgn[0] > 0 && sgn[1] > 0 && sgn[2] > 0) ||
                     (sgn[0] < 0 && sgn[1] < 0 && sgn[2] < 0);
            cd = cpx != bg, gd = gpx != bg;
            if (dmin < EDGE_EPS) {
                st->edge++;
                continue;
            }
            if (cd && inside && (!replica(c, X + 0.5, Y + 0.5, X, Y, &rp) || rp != cpx))
                st->replica_bad++;
            if (cd != gd || cd != inside) {
                if (inside && discontinuous(c, X, Y)) {
                    st->disc++;
                    continue;
                }
                if (cd != gd && !st->first[0])
                    snprintf(st->first, sizeof st->first, "cover %d %d cpu=0x%06X gpu=0x%06X",
                             X, Yd, (unsigned)cpx, (unsigned)gpx);
                st->covbad += cd != gd;
                continue;
            }
            if (!cd)
                continue;
            st->cover++;
            if (dmin <= 1.0)
                continue;
            st->interior++;
            diff = chan_diff(cpx, gpx);
            if (diff > 2 && discontinuous(c, X, Y)) {
                st->disc++;
                continue;
            }
            if (diff > 2 && voodoo_texupscale())
                diff = near_diff(c, X, Y, gpx, diff);
            st->exact += diff == 0;
            st->maxdiff = diff > st->maxdiff ? diff : st->maxdiff;
            if (diff > 2) {
                st->bad++;
                if (!st->first[0])
                    snprintf(st->first, sizeof st->first, "colour %d %d cpu=0x%06X gpu=0x%06X",
                             X, Yd, (unsigned)cpx, (unsigned)gpx);
            }
        }
}

/* The stack of cell k at fine screen position (xs, ys) of sample (X, Y): the scratch pixel and
 * its aux reset to the background fill's, then each of the cell's triangles in order that
 * covers the position (strictly inside its edges, and inside its clip rectangle) through the
 * pipeline with the aux buffer; the pen of what is left, and in *aux (unless NULL) the aux
 * value left. */
static uint32_t stack_sample(int k, double xs, double ys, int32_t X, int32_t Y, uint32_t *aux)
{
    const struct tri_case *c0 = &tc[cell_first[k]];
    int S = scale;
    int32_t x, row;
    int64_t o = sample_pixel(&c0->t, X, Y, c0->t.rgb_base, &x, &row);
    int64_t ao = sample_pixel(&c0->t, X, Y, c0->t.aux_base, &x, &row);
    scratch[o] = BG;
    scratch[ao] = FILL_ZA;
    for (int j = 0; j < cell_n[k]; j++) {
        const struct tri_case *c = &tc[cell_first[k] + j];
        const struct vdraw_tri *t = &c->t;
        double e[3];
        for (int v = 0; v < 3; v++) {
            const float *a = t->v[v], *b = t->v[(v + 1) % 3];
            e[v] = ((double)b[0] - a[0]) * (ys - (double)a[1] * S) -
                   ((double)b[1] - a[1]) * (xs - (double)a[0] * S);
        }
        if (!((e[0] > 0 && e[1] > 0 && e[2] > 0) || (e[0] < 0 && e[1] < 0 && e[2] < 0)))
            continue;
        if (t->m.fbz & 1u) {
            int32_t cl = (int32_t)(t->cliplr >> 16) & 0x3FF, cr = (int32_t)t->cliplr & 0x3FF;
            int32_t ct = (int32_t)(t->cliptb >> 16) & 0x3FF, cb = (int32_t)t->cliptb & 0x3FF;
            if (X < cl * S || X >= cr * S || row < ct || row >= cb)
                continue;
        }
        (void)pipe_sample(c, xs, ys, X, Y, 1);
    }
    if (aux)
        *aux = scratch[ao] & 0xFFFFu;
    return pen_of(scratch[o]);
}

/* The aux value of sample (X, Yd) (drawn: target samples) against the stack's: compared where
 * the stack's own aux is the same at every probe (a depth's integer step, or a depth test's
 * crossing, inside DISC_EPS is a discontinuity), dmin > 1 from every edge. */
static void compare_aux(int k, int32_t X, int32_t Yd, int32_t Y, uint32_t want,
                        struct tri_stats *st)
{
    static const double P[4][2] = {{DISC_EPS, 0}, {-DISC_EPS, 0}, {0, DISC_EPS}, {0, -DISC_EPS}};
    uint32_t got = gpu_aux[(size_t)Yd * (size_t)aux_w + (size_t)X], q;
    int d = abs((int)got - (int)want);
    if (d) {
        for (int i = 0; i < 4; i++) {
            (void)stack_sample(k, X + 0.5 + P[i][0], Y + 0.5 + P[i][1], X, Y, &q);
            if (q != want) {
                st->auxdisc++;
                return;
            }
        }
    }
    st->auxcmp++;
    st->auxexact += d == 0;
    st->auxmax = d > st->auxmax ? d : st->auxmax;
    if (d && !st->first[0])
        snprintf(st->first, sizeof st->first, "aux %d %d cpu=0x%04X gpu=0x%04X", X, Yd,
                 (unsigned)want, (unsigned)got);
}

/* Cell k, CPU frame against GPU frame (drawn coordinates: target samples), as compare_tri, with
 * the stack's replica as the reference and every triangle's edges excluded. */
static void compare_stack(int k, struct tri_stats *st)
{
    static const double P[4][2] = {{DISC_EPS, 0}, {-DISC_EPS, 0}, {0, DISC_EPS}, {0, -DISC_EPS}};
    const struct tri_case *c0 = &tc[cell_first[k]];
    int S = scale, flip = (c0->t.m.fbz & 0x20000u) != 0;
    uint32_t bg = pen_of(BG);
    double E[MAXSTACK][3][2];
    for (int j = 0; j < cell_n[k]; j++) {
        const struct vdraw_tri *t = &tc[cell_first[k] + j].t;
        for (int i = 0; i < 3; i++) {
            E[j][i][0] = (double)t->v[i][0] * S;
            E[j][i][1] = flip ? ((double)t->yorigin + 1 - t->v[i][1]) * S : (double)t->v[i][1] * S;
        }
    }
    for (int32_t Yd = c0->row * CELL_H * S; Yd < (c0->row + 1) * CELL_H * S; Yd++)
        for (int32_t X = c0->col * CELL_W * S; X < (c0->col + 1) * CELL_W * S; X++) {
            double cx = X + 0.5, cy = Yd + 0.5, dmin = 1e30;
            int32_t Y = flip ? ((int32_t)c0->t.yorigin + 1) * S - 1 - Yd : Yd;
            uint32_t cpx = cpu_px[(size_t)Yd * (size_t)cpu_w + (size_t)X];
            uint32_t gpx = gpu_px[(size_t)Yd * (size_t)cpu_w + (size_t)X], rp, raux;
            int disc = 0, diff;
            for (int j = 0; j < cell_n[k]; j++)
                for (int e = 0; e < 3; e++) {
                    const double *a = E[j][e], *b = E[j][(e + 1) % 3];
                    double ex = b[0] - a[0], ey = b[1] - a[1], len = sqrt(ex * ex + ey * ey);
                    double d = fabs((ex * (cy - a[1]) - ey * (cx - a[0])) / len);
                    dmin = d < dmin ? d : dmin;
                }
            if (dmin < EDGE_EPS) {
                st->edge++;
                continue;
            }
            rp = stack_sample(k, X + 0.5, Y + 0.5, X, Y, &raux);
            st->replica_bad += rp != cpx;
            if (dmin > 1.0 && aux_ok == 0)
                compare_aux(k, X, Yd, Y, raux, st);
            diff = chan_diff(cpx, gpx);
            if ((cpx == bg) != (gpx == bg) || diff > 2) {
                uint32_t q[4];
                for (int i = 0; i < 4; i++) {
                    q[i] = stack_sample(k, X + 0.5 + P[i][0], Y + 0.5 + P[i][1], X, Y, NULL);
                    disc |= (q[i] == bg) != (rp == bg) || chan_diff(q[i], rp) > 2;
                }
                /* under the texture upscale, a step of 2 or less within DISC_EPS: held to the
                 * CPU's value on either side of it (near_diff's reason) */
                for (int i = 0; i < 4 && !disc && voodoo_texupscale(); i++)
                    diff = chan_diff(q[i], gpx) < diff ? chan_diff(q[i], gpx) : diff;
            }
            if (disc) {
                st->disc++;
                continue;
            }
            if ((cpx == bg) != (gpx == bg)) {
                if (!st->first[0])
                    snprintf(st->first, sizeof st->first, "cover %d %d cpu=0x%06X gpu=0x%06X",
                             X, Yd, (unsigned)cpx, (unsigned)gpx);
                st->covbad++;
                continue;
            }
            if (cpx == bg)
                continue;
            st->cover++;
            if (dmin <= 1.0)
                continue;
            st->interior++;
            st->exact += diff == 0;
            st->maxdiff = diff > st->maxdiff ? diff : st->maxdiff;
            if (diff > 2) {
                st->bad++;
                if (!st->first[0])
                    snprintf(st->first, sizeof st->first, "colour %d %d cpu=0x%06X gpu=0x%06X",
                             X, Yd, (unsigned)cpx, (unsigned)gpx);
            }
        }
}

static void print_stats(const char *name, const struct tri_stats *s)
{
    printf("%s %ld %ld %ld %ld %ld %ld %d %ld %ld\n", name, s->cover, s->edge, s->disc, s->covbad,
           s->interior, s->bad, s->maxdiff, s->exact, s->replica_bad);
}

/* The CPU's and the GPU's frames of the triangles, compared cell by cell. Output:
 *   features BILINEAR POINT PERSP FOG FLIP WBUF FLAT GOURAUD   (tris) triangles of each kind
 *   all|triK COVER EDGE DISC COVBAD INTERIOR BAD MAXDIFF EXACT REPLICA
 *     COVER: samples both drew; EDGE: samples within EDGE_EPS of an edge (not compared);
 *     DISC: samples where the CPU pipeline itself is discontinuous (not compared); COVBAD:
 *     samples one drew and the other did not; INTERIOR: drawn samples more than one sample
 *     from every edge; BAD: of them, those differing by more than 2 in a channel, MAXDIFF the
 *     largest difference and EXACT the equal ones; REPLICA: samples where the driver's
 *     replica of hd_triangle disagrees with the CPU frame (expected 0: the classifier's check)
 *   first K what            the first mismatch of triangle K
 *   stale N                 (texdraw) cell 1's interior samples where the CPU's second draw
 *                           differs from its first (the rewrite showed)
 * The stacked scenarios (blend, depth) report a line per cell (triK: cell K) and compare
 * against the cell's whole stack (compare_stack), and say what they cover:
 *   blendcover PAIRS CENSUS PLANES FOGDST   cells of a factor-code pair, of a census word, with
 *                                           alpha planes, of destination 15 under fog
 *   depthcover F0..F7 Z W ZFLOAT BIAS ZASRC COLOROFF CLIP EQUAL PLANES AUXOFF   cells of each
 *       depth function, depth source and form, and of each mask and clip form
 *   paths FAST SHADER READING  the GPU's draws on the fast path and the shader-read path, and
 *                              the scene's triangles that blend or depth-test
 *   aux R CMP DISC EXACT MAX   the GPU's aux target (gpu_aux_probe, R its result) against the
 *       stack's aux value, at samples more than one sample from every edge: compared, left
 *       out as discontinuous (compare_aux), exactly equal, the largest difference
 *   renderer NAME              the GL context's GL_RENDERER (gpu_renderer)
 *   glversion VERSION          its GL_VERSION (gpu_gl_version)
 *   quadlod V PROBED           gpu_quadlod_probe's answer (PROBED: 1 this GL takes texelFetch's
 *                              level once per 2 x 2 quad, 0 per fragment, -1 not run) and V the
 *                              value the test is to use: PROBED, or CARNEVIL_TEST_QUADLOD (0 or
 *                              1) when set, the test's hook to force either
 *   lodvar K...                (tris) the triangles whose texelFetch level can differ from
 *                              fragment to fragment: textured with perspective (the LOD follows
 *                              W) and tLOD's lodmin and lodmax in different whole levels */
static char renderer_name[128], version_name[128]; /* kept past gpu_close */
static int quadlod_probed = -1;

static int tris_report(void)
{
    struct tri_stats all;
    const char *force = getenv("CARNEVIL_TEST_QUADLOD");
    memset(&all, 0, sizeof all);
    printf("renderer %s\n", renderer_name);
    printf("glversion %s\n", version_name);
    printf("quadlod %d %d\n",
           force && (strcmp(force, "0") == 0 || strcmp(force, "1") == 0) ? atoi(force)
                                                                         : quadlod_probed,
           quadlod_probed);
    printf("cpu %d %d %d\n", cpu_w, cpu_h, cpu_n);
    printf("gpu %d %d %d\n", gpu_w, gpu_h, gpu_n);
    if (cpu_n < 0 || gpu_n < 0 || cpu_w != gpu_w || cpu_h != gpu_h)
        return 0;
    if (strcmp(scenario, "tris") == 0) {
        printf("features %d %d %d %d %d %d %d %d\n", n_bilinear, n_point, n_persp, n_fog, n_flip,
               n_wbuf, n_flat, n_gouraud);
        printf("lodvar");
        for (int i = 0; i < ntc; i++) {
            const struct tmu_snapshot *s = &tc[i].t.tmu;
            if (tc[i].t.textured && (s->texmode & 1u) &&
                ((s->tlod & 0x3Fu) >> 2) != (((s->tlod >> 6) & 0x3Fu) >> 2))
                printf(" %d", i);
        }
        printf("\n");
    }
    if (stacked()) {
        int reading = 0;
        for (int i = 0; i < ntc; i++)
            reading += (tc[i].t.m.alpha & 0x10u) || (tc[i].t.m.fbz & 0x10u);
        printf("paths %lu %lu %d\n", gpu_paths[0], gpu_paths[1], reading);
    }
    if (strcmp(scenario, "blend") == 0 || strcmp(scenario, "census") == 0)
        printf("blendcover %d %d %d %d\n", n_pairs, n_census, n_planes, n_fogdst);
    if (strcmp(scenario, "depth") == 0)
        printf("depthcover %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d\n", n_funcs[0],
               n_funcs[1], n_funcs[2], n_funcs[3], n_funcs[4], n_funcs[5], n_funcs[6],
               n_funcs[7], n_zbuf, n_wbufd, n_zfloat, n_bias, n_zasrc, n_coloroff, n_clip,
               n_equal, n_planes, n_auxoff);
    for (int i = 0; i < (stacked() ? ncells : ntc); i++) {
        struct tri_stats s;
        char name[16];
        memset(&s, 0, sizeof s);
        if (stacked())
            compare_stack(i, &s);
        else
            compare_tri(&tc[i], &s);
        snprintf(name, sizeof name, "tri%d", i);
        print_stats(name, &s);
        if (s.first[0])
            printf("first %d %s\n", i, s.first);
        all.cover += s.cover, all.edge += s.edge, all.disc += s.disc, all.covbad += s.covbad;
        all.interior += s.interior, all.bad += s.bad, all.exact += s.exact;
        all.replica_bad += s.replica_bad;
        all.maxdiff = s.maxdiff > all.maxdiff ? s.maxdiff : all.maxdiff;
        all.auxcmp += s.auxcmp, all.auxdisc += s.auxdisc, all.auxexact += s.auxexact;
        all.auxmax = s.auxmax > all.auxmax ? s.auxmax : all.auxmax;
    }
    print_stats("all", &all);
    printf("upscaled %ld\n", n_upscaled);
    if (strcmp(scenario, "sprites") == 0)
        sprites_report();
    if (stacked())
        printf("aux %d %ld %ld %ld %d\n", aux_ok, all.auxcmp, all.auxdisc, all.auxexact,
               all.auxmax);
    if (strcmp(scenario, "texdraw") == 0) {
        long stale = 0;
        int S = scale;
        for (int32_t y = 0; y < CELL_H * S; y++)
            for (int32_t x = 0; x < CELL_W * S; x++) {
                uint32_t a = cpu_px[(size_t)y * (size_t)cpu_w + (size_t)x];
                uint32_t b = cpu_px[(size_t)y * (size_t)cpu_w + (size_t)(x + CELL_W * S)];
                stale += a != pen_of(BG) && chan_diff(a, b) > 2;
            }
        printf("stale %ld\n", stale);
    }
    return 0;
}

static void *render_thread(void *arg)
{
    (void)arg;
    if (tris_scenario()) {
        scene_tris(1);
        frame(2);
        replay_all(gpu_replay);
        gpu_n = gpu_frame(gpu_px, CAP, &gpu_w, &gpu_h);
        if (stacked())
            aux_ok = gpu_aux_probe(gpu_aux, CAP, &aux_w, &aux_h);
        gpu_draw_paths(gpu_paths);
        quadlod_probed = gpu_quadlod_probe(); /* after the scene: the context is bound */
        return NULL;
    }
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
    gpu_lfb_staging(staging);
    return NULL;
}

/* --- the texture scenarios ---------------------------------------------------------------- */

static int tex_format;
static uint8_t *level_px[9];       /* the cache's levels as read back, [r, g, b, a] */
static int level_w[9], level_h[9];
static uint8_t *phase_px[3];
static unsigned long phase_stats[3][2], lru_stats[3][2];
static struct tmu_snapshot *snaps; /* the draws' states */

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

/* texpalette, texncc: a table the texture's format reads changed at the same base, then one it
 * does not read */
static int table_scenario(void)
{
    return strcmp(scenario, "texpalette") == 0 || strcmp(scenario, "texncc") == 0;
}

#define REG_NCC 0xC9u /* nccTable0[0] (0xC9 to 0xD4); nccTable1 is 0xD5 to 0xE0 */

/* NCC table registers [lo, hi) given random values through the card's own register writes, an
 * I/Q entry's top bit clear (stored, not taken as a palette write) */
static void write_ncc(uint32_t lo, uint32_t hi)
{
    for (uint32_t r = lo; r < hi; r++)
        tmu_reg_write(REG_NCC + r, rnd() & 0x7FFFFFFFu);
}

/* all 256 palette entries given random values: a write to an I/Q register of NCC table 0 with
 * its top bit set, the entry's index from bits 24 to 30 and the register's parity */
static void write_palette(void)
{
    for (uint32_t i = 0; i < 256; i++)
        tmu_reg_write(REG_NCC + 4u + (i & 1u),
                      0x80000000u | (i >> 1) << 24 | (rnd() & 0xFFFFFFu));
}

static void replay_one(void)
{
    struct vdraw_batch *b = vdraw_queue_pop();
    if (b) {
        gpu_replay(b);
        vdraw_batch_free(b);
    }
}

/* texlevels: tLOD words whose level ranges the cache must report as it built them: [0, 8],
 * [1, 8], lodmin past lodmax (3 and 1: [1, 3]), the odd/even split ([1, 7] + 1, and [0, 8] + 1
 * capped at 8), an lodmax field past 8 (15.0: capped), and fractional LODs (0.5 to 2.75) */
static const uint32_t LEVEL_TLODS[] = {
    0u | 32u << 6, 4u | 32u << 6, 12u | 4u << 6, 4u | 28u << 6 | 1u << 19 | 1u << 18,
    0u | 32u << 6 | 1u << 19, 0u | 60u << 6, 2u | 11u << 6,
};
#define NLEVEL_TLODS (int)(sizeof LEVEL_TLODS / sizeof LEVEL_TLODS[0])
static int level_out[NLEVEL_TLODS][5];

static void *tex_thread(void *arg)
{
    int w, h;
    unsigned long st[2] = {0, 0};
    (void)arg;
    if (rewrite_scenario() || table_scenario()) {
        for (int k = 0; k < 3; k++) {
            if (k == 1 && strcmp(scenario, "texage") == 0)
                gpu_texture_age(3ull << 31);
            replay_one();
            if (gpu_texture_probe(&snaps[k], 0, phase_px[k], &w, &h, phase_stats[k]) != 0)
                phase_stats[k][0] = 9999;
        }
    } else if (strcmp(scenario, "texlevels") == 0) {
        replay_all(gpu_replay);
        for (int i = 0; i < NLEVEL_TLODS; i++)
            level_out[i][4] = gpu_texture_levels(&snaps[i], level_out[i]);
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
    } else if (table_scenario()) {
        /* a format 5 (palette) or 1 (NCC table 0) texture written once; frame 2 changes the
         * table it reads, at the same base with no texture write; frame 3 the tables it does
         * not read (the NCC tables for the palette; NCC table 1 and the palette for NCC 0) */
        int pal = strcmp(scenario, "texpalette") == 0;
        tex_format = pal ? 5 : 1;
        tex_regs(0, 8);
        lcg = 11;
        write_ncc(0, 24);
        write_palette();
        upload(-1);
        reseed_tex();
        frame(1);
        tmu_snapshot(&snaps[0]);
        level0_samples(want[0]);
        if (pal)
            write_palette();
        else
            write_ncc(0, 12);
        frame(2);
        tmu_snapshot(&snaps[1]);
        level0_samples(want[1]);
        if (pal) {
            write_ncc(0, 24);
        } else {
            write_ncc(12, 24);
            write_palette();
        }
        frame(3);
        tmu_snapshot(&snaps[2]);
        level0_samples(want[2]);
    } else if (strcmp(scenario, "texlevels") == 0) {
        tex_format = 10;
        tex_regs(0, 8);
        lcg = 3;
        upload(-1);
        reseed_tex();
        frame(1);
        for (int i = 0; i < NLEVEL_TLODS; i++) {
            tmu_reg_write(REG_TLOD, LEVEL_TLODS[i]);
            tmu_snapshot(&snaps[i]);
        }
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
        write_ncc(0, 24); /* the tables formats 1, 9 (NCC) and 5, 6, 7, 14, 15 (palette) read */
        write_palette();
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
    if (rewrite_scenario() || table_scenario()) {
        for (int k = 0; k < 3; k++)
            printf("phase%d %lu %zu %zu\n", k + 1, phase_stats[k][0],
                   diff_texels(phase_px[k], want[k], LEVEL_TEXELS),
                   k ? diff_texels(phase_px[k], want[k - 1], LEVEL_TEXELS) : (size_t)0);
    } else if (strcmp(scenario, "texlevels") == 0) {
        for (int i = 0; i < NLEVEL_TLODS; i++)
            printf("levels 0x%08X %d %d %d %d %d\n", (unsigned)LEVEL_TLODS[i], level_out[i][4],
                   level_out[i][0], level_out[i][1], level_out[i][2], level_out[i][3]);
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

/* --- the open-time and late fallbacks ------------------------------------------------------- */

static void *late_thread(void *arg)
{
    (void)arg;
    reseed(1);
    frame(1);
    frame(2);
    replay_all(gpu_replay);
    return NULL;
}

static int forcefail_main(void)
{
    char err[512];
    pthread_t th;
    if (gpu_open(scale, err, sizeof err) != 0) {
        gpu_say_unavailable(err); /* as window.c's gpu_ready says it */
        printf("open -1\n");
        return 0;
    }
    printf("open 0\n");
    voodoo_render_request(0, 2); /* the CPU 2x asked for: the give-up must ask for accurate */
    if (pthread_create(&th, NULL, late_thread, NULL) != 0)
        return 2;
    pthread_join(th, NULL);
    printf("failed %d\n", gpu_failed());
    printf("requested %d\n", voodoo_hd_requested());
    gpu_close();
    return 0;
}

int main(int argc, char **argv)
{
    char err[512];
    pthread_t th;
    size_t mismatch = 0, first = 0;
    if (argc != 3 || (strcmp(argv[1], "fill") != 0 && strcmp(argv[1], "seed") != 0 &&
                      strcmp(argv[1], "swap") != 0 &&
                      strcmp(argv[1], "cpuswitch") != 0 && strncmp(argv[1], "tex", 3) != 0 &&
                      strcmp(argv[1], "tris") != 0 && strcmp(argv[1], "blend") != 0 &&
                      strcmp(argv[1], "depth") != 0 && strcmp(argv[1], "lfb") != 0 &&
                      strcmp(argv[1], "lfbup") != 0 &&
                      strcmp(argv[1], "census") != 0 && strcmp(argv[1], "forcefail") != 0 &&
                      strcmp(argv[1], "restage") != 0 && strcmp(argv[1], "sprites") != 0)) {
        fprintf(stderr, "usage: gpu_driver fill|seed|swap|lfb|lfbup|restage|cpuswitch|forcefail|tris|"
                        "texdraw|blend|depth|sprites|texdecodeF|texrewrite|texage|texpalette|"
                        "texncc|texlru|texlevels SCALE\n");
        return 2;
    }
    scenario = argv[1];
    scale = atoi(argv[2]);
    {
        /* CARNEVIL_TEXTURE_FILTER=smooth: both renderers (and the replicas) take the smooth
         * texture filter; else the authentic one, every scenario's reference */
        const char *f = getenv("CARNEVIL_TEXTURE_FILTER");
        voodoo_texfilter_set(f && strcmp(f, "smooth") == 0 ? VHD_TEX_SMOOTH : VHD_TEX_AUTHENTIC);
        /* CARNEVIL_TEXTURE_UPSCALE=2x|4x: both renderers (and the replicas) sample upscaled
         * textures; else none, every scenario's reference */
        f = getenv("CARNEVIL_TEXTURE_UPSCALE");
        voodoo_texupscale_set(f && strcmp(f, "2x") == 0 ? 2 : f && strcmp(f, "4x") == 0 ? 4 : 0);
        /* CARNEVIL_BACKDROP_UPSCALE=off|sharp|on|smooth: the GPU's raw LFB pass (lfbup) */
        f = getenv("CARNEVIL_BACKDROP_UPSCALE");
        voodoo_backdrop_upscale_set(voodoo_backdrop_upscale_parse(f));
    }
    if (strcmp(scenario, "forcefail") == 0)
        return forcefail_main();
    if (strncmp(scenario, "tex", 3) == 0 && !tris_scenario())
        return tex_main();
    for (uint32_t i = 0; i < 33; i++) { /* a curve, so the pens are not the identity */
        uint32_t v = i * 255u / 32u, rr = v * v / 255u, gg = 255u - v, bb = (v + 64u) % 256u;
        clut[i] = i << 24 | rr << 16 | gg << 8 | bb;
        clut2[i] = i << 24 | (255u - rr) << 16 | (v / 2u) << 8 | (v * 3u) % 256u;
        if (tris_scenario() || strcmp(scenario, "lfbup") == 0) { /* the identity but at the top:
                                                                * pens never widen a difference */
            v = i * 8u > 255u ? 255u : i * 8u;
            clut[i] = i << 24 | v << 16 | v << 8 | v;
        }
    }
    if (tris_scenario()) {
        tc = calloc(MAXCELLS * MAXSTACK, sizeof *tc);
        gpu_aux = calloc(CAP, sizeof *gpu_aux);
        scratch = malloc((size_t)VFB_PIXELS * sizeof *scratch);
        tex2 = malloc(TMU_TEX_BYTES);
        known2 = malloc(TMU_TEX_BYTES / 8);
        if (!tc || !gpu_aux || !scratch || !tex2 || !known2)
            return 2;
        if (strcmp(scenario, "tris") == 0)
            build_tris();
        else if (strcmp(scenario, "blend") == 0 || strcmp(scenario, "census") == 0)
            build_blend();
        else if (strcmp(scenario, "depth") == 0)
            build_depth();
        else if (strcmp(scenario, "sprites") == 0)
            build_sprites();
        else
            build_texdraw();
    }
    if (strcmp(scenario, "seed") == 0 || strcmp(scenario, "swap") == 0 ||
        strcmp(scenario, "restage") == 0)
        for (uint32_t p = 0; p < VFB_PIXELS; p++)
            fb[p] = (uint16_t)((p * 2654435761u) >> 13);
    cpu_px = calloc(CAP, sizeof *cpu_px);
    gpu_px = calloc(CAP, sizeof *gpu_px);
    if (!cpu_px || !gpu_px)
        return 2;

    if (tris_scenario())
        scene_tris(0);
    else
        scene(0);
    replay_all(vhd_replay);
    cpu_n = voodoo_screen_hd(cpu_px, CAP, &cpu_w, &cpu_h);

    if (gpu_open(scale, err, sizeof err) != 0) {
        printf("no GL context: %s\n", err);
        return 3;
    }
    snprintf(renderer_name, sizeof renderer_name, "%s", gpu_renderer());
    snprintf(version_name, sizeof version_name, "%s", gpu_gl_version());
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
    if (tris_scenario())
        return tris_report();

    printf("cpu %d %d %d\n", cpu_w, cpu_h, cpu_n);
    printf("gpu %d %d %d\n", gpu_w, gpu_h, gpu_n);
    printf("pen 0x%06X\n", (unsigned)cpu_px[0]);
    if (strcmp(scenario, "restage") == 0)
        printf("staging %u %u %u %u\n", (unsigned)staging[0], (unsigned)staging[1],
               (unsigned)staging[2], (unsigned)staging[3]);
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
    if (strcmp(scenario, "lfbup") == 0)
        lfbup_report();
    if (strcmp(scenario, "swap") == 0) {
        /* the pixels where the CPU frame is not buffer 0's seed through clut2: a renderer that
         * kept showing buffer 0 would match there */
        size_t front = 0;
        for (int y = 0; y < cpu_h; y++)
            for (int x = 0; x < cpu_w; x++) {
                uint16_t v = fb[(uint32_t)(y / scale) * ROWPIX + (uint32_t)(x / scale)];
                uint32_t cr = (v >> 11) & 0x1Fu, cg = (v >> 5) & 0x3Fu, cb = v & 0x1Fu, want = 0;
                uint32_t c = ((cr << 3 | cr >> 2) << 16) | ((cg << 2 | cg >> 4) << 8) |
                             (cb << 3 | cb >> 2);
                for (int sh = 0; sh <= 16; sh += 8) {
                    uint32_t ch = (c >> sh) & 0xFFu, lo = ch >> 3, f = ch & 7u;
                    want |= ((((clut2[lo] >> sh) & 0xFFu) * (8 - f) +
                              ((clut2[lo + 1] >> sh) & 0xFFu) * f) >> 3) << sh;
                }
                front += cpu_px[(size_t)y * (size_t)cpu_w + (size_t)x] != want;
            }
        printf("front %zu\n", front);
    }
    return 0;
}
