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

int main(int argc, char **argv)
{
    char err[512];
    pthread_t th;
    size_t mismatch = 0, first = 0;
    if (argc != 3 || (strcmp(argv[1], "fill") != 0 && strcmp(argv[1], "seed") != 0 &&
                      strcmp(argv[1], "cpuswitch") != 0)) {
        fprintf(stderr, "usage: gpu_driver fill|seed|cpuswitch SCALE\n");
        return 2;
    }
    scenario = argv[1];
    scale = atoi(argv[2]);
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
