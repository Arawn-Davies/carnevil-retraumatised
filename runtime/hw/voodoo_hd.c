/* voodoo_hd.c: the ENHANCED renderer, a display-only shadow of the card's memory at S x S
 * samples per pixel, in 24-bit colour, with no dither, drawn from the draw events (vdraw.h).
 *
 * The card's own 2 MB of 16-bit pixels (voodoo_fb.c) stays exactly as the model draws it: the
 * game reads it back, the frame dumps and traces come from it, and it is what is compared
 * with MAME. This renderer is a sink of the events the model sends where its drawing lands,
 * and it reads nothing else of the model: every draw is made again here from its event alone.
 *
 *   - an LFB raw write or a fastfill puts its undithered 24-bit colour (or its 16-bit depth)
 *     into all S x S samples of the pixel;
 *   - a triangle is rasterised again at S x S sample positions (hd_triangle) through the same
 *     pixel pipeline in its shadow mode (voodoo_pix.c's pix_draw_hd, on the event's mode words
 *     and target), which reads and writes these samples, never dithers and never stops the
 *     run, and samples textures a mipmap level finer per doubling (voodoo_tmu.c's
 *     tmu_iter_start_hd and tmu_texel_hd, on the event's TMU snapshot and this renderer's own
 *     copy of the texture memory, kept by the VD_TEX_WRITE events); under the smooth texture
 *     filter (voodoo_texfilter, display only) a texture the card point-samples is sampled
 *     bilinearly and key-aware instead (tmu_texel_taps, pix_draw_hd_taps); under the texture
 *     upscale (voodoo_texupscale, display only) a magnified texture's base level is read
 *     upscaled, from this renderer's own cache of them (vup_get, voodoo_upscale.c, kept by the
 *     same VD_TEX_WRITE events: tmu_texel_up);
 *   - an LFB write through the pipeline is that pixel through pix_draw_hd in every sample.
 *
 * The shadow is indexed by the card's own pixel index, sample k of pixel p at p * S*S + k
 * (row-major within the pixel), so colour and depth share it as they share the card's memory,
 * and the buffers, the aux buffer, swaps, the y-origin flip and rows past a buffer's end need
 * nothing of their own. A colour sample is 0x00RRGGBB; a depth or alpha sample its 16 bits.
 *
 * The output stage (voodoo_screen_hd) reads the displayed buffer's samples, as the last
 * VD_FRAME names it, through the last VD_CLUT as 8-bit pens, giving a frame S times the card's
 * in each direction.
 *
 * The renderer is asked for from any thread (voodoo_render_request, the window's menu) and
 * taken at the next retrace on the machine thread (vhd_apply), which installs the batching
 * sink (vdraw.h) and sends a VD_RESEED holding a copy of the card's memory, the texture memory
 * and the clut (ruling R3); the renderer seeds its shadow from that copy, never from live
 * memory. The events reach this renderer a frame at a time on the render thread (ruling R2):
 * vhd_replay and voodoo_screen_hd run there, and everything in `r` is that thread's. The
 * machine side (vhd_apply, vhd_shows) keeps only what was asked for and applied. Nothing here
 * writes the card's state, so a run with the shadow on does exactly what it does without it.
 */
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "hw.h"
#include "vdraw.h"

/* What the window asked for and what the machine applied: the scale, with GPU_BIT for the GPU
 * backend; 0 none. */
#define GPU_BIT 0x100
static _Atomic int requested;
static int applied;            /* the last VD_RESEED's (machine thread) */
static _Atomic int hd_failed;  /* the render thread found no memory for the shadow */
static _Atomic int gpu_showing; /* the GPU backend hands the window frames (render thread) */
static _Atomic int texfilter;   /* VHD_TEX_AUTHENTIC or VHD_TEX_SMOOTH (any thread sets it) */
static _Atomic int texupscale;  /* 0, 2 or 4 (any thread sets it) */
static _Atomic int bdupscale;   /* the GPU's backdrop upscale, VHD_BD_* (any thread sets it) */

/* The renderer's own state, built from events only (render thread). */
static struct {
    int scale;                  /* the scale in force (0 off) */
    uint32_t *sh;               /* VFB_PIXELS * scale * scale samples */
    uint8_t *tex, *tex_known;   /* the texture memory and its written-since-reset bitmap */
    uint32_t clut[33];          /* the clut as last latched */
    struct vdraw_frame frame;   /* the last retrace */
    int have_frame;
    struct vup_cache *up;       /* the upscaled textures (TEXTURE UPSCALE), from tex */
} r;

int vhd_shows(void)
{
    if (!applied)
        return 0;
    if (applied & GPU_BIT)
        return atomic_load_explicit(&gpu_showing, memory_order_relaxed);
    return !atomic_load_explicit(&hd_failed, memory_order_relaxed);
}

void vhd_gpu_shows(int on)
{
    atomic_store_explicit(&gpu_showing, on != 0, memory_order_relaxed);
}

/* The texture filter is display only: it reaches the renderers' own copies of each draw (the
 * event's TMU snapshot as sampled here, the GPU's uniforms), never the card's registers, so a
 * change takes effect at the next triangle drawn and the machine never sees it. */
void voodoo_texfilter_set(int filter)
{
    atomic_store_explicit(&texfilter, filter == VHD_TEX_SMOOTH ? VHD_TEX_SMOOTH
                                                               : VHD_TEX_AUTHENTIC,
                          memory_order_relaxed);
}

int voodoo_texfilter(void)
{
    return atomic_load_explicit(&texfilter, memory_order_relaxed);
}

/* The texture upscale and the backdrop upscale are display only too: the renderers' texture
 * caches and the GPU's raw LFB pass read them, nothing of the card's. */
void voodoo_texupscale_set(int n)
{
    atomic_store_explicit(&texupscale, n == 2 || n == 4 ? n : 0, memory_order_relaxed);
}

int voodoo_texupscale(void)
{
    return atomic_load_explicit(&texupscale, memory_order_relaxed);
}

void voodoo_backdrop_upscale_set(int mode)
{
    atomic_store_explicit(&bdupscale, mode == VHD_BD_SHARP || mode == VHD_BD_SMOOTH ? mode
                                                                                   : VHD_BD_OFF,
                          memory_order_relaxed);
}

/* s is word, ignoring ASCII case */
static int word_is(const char *s, const char *word)
{
    for (; *s && *word; s++, word++)
        if ((*s >= 'A' && *s <= 'Z' ? *s + 32 : *s) != *word)
            return 0;
    return !*s && !*word;
}

int voodoo_backdrop_upscale_parse(const char *s)
{
    if (s && (word_is(s, "sharp") || word_is(s, "on")))
        return VHD_BD_SHARP;
    if (s && word_is(s, "smooth"))
        return VHD_BD_SMOOTH;
    return VHD_BD_OFF;
}

int voodoo_backdrop_upscale(void)
{
    return atomic_load_explicit(&bdupscale, memory_order_relaxed);
}

/* The request is a release store, read with acquire (vhd_apply, voodoo_hd_requested), so what
 * the asking thread did before it (the window's gpu_open, for one) is visible to the machine
 * thread that takes it. */
void voodoo_render_request(int gpu, int s)
{
    int want;
    if (gpu)
        want = s >= 1 && s <= 8 ? (s | GPU_BIT) : 0;
    else
        want = s == 2 || s == 4 ? s : 0;
    atomic_store_explicit(&requested, want, memory_order_release);
}

void voodoo_hd_request(int s)
{
    voodoo_render_request(0, s);
}

int voodoo_hd_requested(void)
{
    int want = atomic_load_explicit(&requested, memory_order_acquire);
    return want & GPU_BIT ? 0 : want;
}

/* --- the consumer ------------------------------------------------------------------------ */

static uint32_t expand565(uint16_t px)
{
    uint32_t cr = (px >> 11) & 0x1Fu, cg = (px >> 5) & 0x3Fu, cb = px & 0x1Fu;
    return ((cr << 3 | cr >> 2) << 16) | ((cg << 2 | cg >> 4) << 8) | (cb << 3 | cb >> 2);
}

static void drop_all(void)
{
    free(r.sh);
    free(r.tex);
    free(r.tex_known);
    r.sh = NULL;
    r.tex = r.tex_known = NULL;
    r.scale = 0;
    r.have_frame = 0;
    vup_free(r.up);
    r.up = NULL;
}

/* Start again from a VD_RESEED's copy: colour expanded to 24 bits, the aux buffer's depth or
 * alpha as it is, in every sample; the texture memory and the clut as they are. A reseed for
 * the GPU backend, or of scale 0, turns this renderer off. */
static void reseed(const struct vdraw_reseed *rs)
{
    uint32_t n;
    drop_all();
    atomic_store_explicit(&hd_failed, 0, memory_order_relaxed);
    if (!rs->scale || rs->gpu || !rs->fb)
        return;
    n = (uint32_t)(rs->scale * rs->scale);
    r.sh = malloc((size_t)VFB_PIXELS * n * sizeof *r.sh);
    r.tex = malloc(TMU_TEX_BYTES);
    r.tex_known = malloc(TMU_TEX_BYTES / 8);
    r.up = vup_new(); /* empty until a draw asks for an upscaled texture */
    if (!r.sh || !r.tex || !r.tex_known || !r.up) {
        drop_all(); /* no memory: the machine shows the card's own picture (vhd_shows) */
        atomic_store_explicit(&hd_failed, 1, memory_order_relaxed);
        return;
    }
    for (uint32_t p = 0; p < VFB_PIXELS; p++) {
        uint16_t v = rs->fb[p];
        uint32_t c = (p >= rs->aux_lo && p < rs->aux_hi) ? v : expand565(v);
        for (uint32_t k = 0; k < n; k++)
            r.sh[(size_t)p * n + k] = c;
    }
    memcpy(r.tex, rs->tex, TMU_TEX_BYTES);
    memcpy(r.tex_known, rs->tex_known, TMU_TEX_BYTES / 8);
    memcpy(r.clut, rs->clut, sizeof r.clut);
    r.scale = rs->scale;
}

static void put_rgb(int64_t p, const uint8_t rgb[3])
{
    uint32_t n = (uint32_t)(r.scale * r.scale), c;
    if (p < 0 || p >= (int64_t)VFB_PIXELS)
        return;
    c = (uint32_t)rgb[0] << 16 | (uint32_t)rgb[1] << 8 | rgb[2];
    for (uint32_t k = 0; k < n; k++)
        r.sh[(size_t)p * n + k] = c;
}

static void put_raw(int64_t p, uint16_t v)
{
    uint32_t n = (uint32_t)(r.scale * r.scale);
    if (p < 0 || p >= (int64_t)VFB_PIXELS)
        return;
    for (uint32_t k = 0; k < n; k++)
        r.sh[(size_t)p * n + k] = v;
}

/* A completed fastfill: every pixel of its rectangle, rows flipped about the y origin under
 * fbzMode bit 17, as vfb_fastfill writes them. */
static void fastfill(const struct vdraw_fill *fl)
{
    for (int64_t y = fl->top; y < fl->bottom; y++) {
        int64_t row = (fl->fbz & 0x20000u) ? (int64_t)(int32_t)fl->yorigin - y : y;
        for (int64_t x = fl->left; x < fl->right; x++) {
            if (fl->fbz & 0x200u)
                put_rgb((int64_t)fl->rgb_base + row * (int64_t)fl->rowpixels + x, fl->rgb);
            if ((fl->fbz & 0x400u) && fl->aux_base != VFB_NO_BUFFER)
                put_raw((int64_t)fl->aux_base + row * (int64_t)fl->rowpixels + x, fl->za);
        }
    }
}

static void lfb_pixel(const struct vdraw_lfb *l)
{
    if (l->pipeline) { /* every sample of the pixel, undithered */
        struct pix_hd t = {&l->m, l->rgb_base, l->aux_base, l->rowpixels, r.sh,
                           (uint32_t)(r.scale * r.scale)};
        for (int k = 0; k < r.scale * r.scale; k++)
            pix_draw_hd(&t, &l->in, k);
        return;
    }
    if (l->has_color)
        put_rgb(l->p, l->rgb);
    if (l->has_depth)
        put_raw(l->p, l->depth);
}

static void tex_write(const struct vdraw_tex *tw)
{
    for (uint32_t i = 0; i < 4; i++) {
        uint32_t a = (tw->addr + i) & (TMU_TEX_BYTES - 1u);
        r.tex[a] = tw->bytes[i];
        r.tex_known[a / 8] |= (uint8_t)(1u << (a % 8));
    }
    vup_write(r.up, tw->addr);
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

/* A triangle again, from its event: the card's edges, iterated values and pipeline, sampled
 * on a grid S times finer each way. Shadow scanline Y is sampled at (Y + 0.5) / S, shadow
 * column X spans [round(S * start), round(S * stop)), and sample (X, Y) takes its iterated
 * values at (X + 0.5) / S - 0.5 pixels across and (Y + 0.5) / S - 0.5 down: with S = 1 every
 * one of these is the card's own rule. Pixel (X / S, Y / S) of the card gets sample
 * (Y % S) * S + X % S, the row within the pixel reversed under the y-origin flip so the
 * samples keep the picture's orientation. Clipping is the card's, in its own pixels. A texel
 * never written since reset leaves the sample as it was. */
static void hd_triangle(const struct vdraw_tri *t)
{
    int S = r.scale;
    const float *v1 = t->v[0], *v2 = t->v[1], *v3 = t->v[2];
    uint32_t fbz = t->m.fbz, cp = t->m.cp;
    int32_t lr = (int32_t)t->cliplr, tb = (int32_t)t->cliptb, yorigin = (int32_t)t->yorigin;
    int32_t cl = (lr >> 16) & 0x3FF, cr = lr & 0x3FF, ct = (tb >> 16) & 0x3FF, cb = tb & 0x3FF;
    int32_t Y1 = vfb_round_coord(v1[1] * (float)S), Y3 = vfb_round_coord(v3[1] * (float)S);
    double ox = (double)(t->ax >> 4), oy = (double)(t->ay >> 4);
    struct pix_hd target = {&t->m, t->rgb_base, t->aux_base, t->rowpixels, r.sh,
                            (uint32_t)(S * S)};
    struct tmu_taps taps, *tp = voodoo_texfilter() == VHD_TEX_SMOOTH ? &taps : NULL;
    int upn = voodoo_texupscale();
    const struct tmu_up *up =
        t->textured && upn ? vup_get(r.up, &t->tmu, &t->m, upn, r.tex, r.tex_known) : NULL;
    for (int32_t Y = Y1; Y < Y3; Y++) {
        float fy = ((float)Y + 0.5f) / (float)S, sx = v1[0] + (fy - v1[1]) * t->d13, ex;
        int32_t a, b, y = (int32_t)floorf((float)Y / (float)S), row, sy;
        double dy = ((double)Y + 0.5) / S - 0.5 - oy;
        struct tmu_iter it;
        if (fy < v2[1])
            ex = v1[0] + (fy - v1[1]) * t->d12;
        else
            ex = v2[0] + (fy - v2[1]) * t->d23;
        a = vfb_round_coord(sx * (float)S), b = vfb_round_coord(ex * (float)S);
        if (a > b) {
            int32_t swap = a;
            a = b, b = swap;
        }
        if (a >= b)
            continue;
        row = (fbz & 0x20000u) ? yorigin - y : y;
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
        if (t->textured)
            tmu_iter_start_hd(&it, &t->tmu, ((double)a + 0.5) / S - 0.5 - ox, dy, S);
        for (int32_t X = a; X < b; X++) {
            double dx = ((double)X + 0.5) / S - 0.5 - ox;
            int32_t x = (int32_t)floor((double)X / S);
            struct pix_in in = {0};
            in.x = x, in.y = row;
            in.r = vfb_iter_clamp((int32_t)((uint32_t)d2i(t->sr + dy * t->drdy + dx * t->drdx)
                                            << 8), cp);
            in.g = vfb_iter_clamp((int32_t)((uint32_t)d2i(t->sg + dy * t->dgdy + dx * t->dgdx)
                                            << 8), cp);
            in.b = vfb_iter_clamp((int32_t)((uint32_t)d2i(t->sb + dy * t->dbdy + dx * t->dbdx)
                                            << 8), cp);
            in.a = vfb_iter_clamp((int32_t)((uint32_t)d2i(t->sa + dy * t->dady + dx * t->dadx)
                                            << 8), cp);
            in.z = d2i(t->sz + dy * t->dzdy + dx * t->dzdx);
            in.w = (int64_t)((uint64_t)d2l((double)t->sw + dy * (double)t->dwdy +
                                           dx * (double)t->dwdx)
                             << 16);
            if (t->textured) {
                uint8_t rgba[4];
                int known =
                    tmu_texel_up(&t->tmu, r.tex, r.tex_known, &it, rgba, x, row, tp, up) == 0;
                tmu_iter_step(&it);
                if (!known)
                    continue;
                in.texel[0] = rgba[0], in.texel[1] = rgba[1], in.texel[2] = rgba[2];
                in.texel[3] = rgba[3];
                in.has_texel = 1;
            }
            pix_draw_hd_taps(&target, &in, sy * S + (X - x * S), t->textured ? tp : NULL);
        }
    }
}

static void consume(const struct vdraw_event *e)
{
    if (e->kind == VD_RESEED) {
        reseed(&e->u.reseed);
        return;
    }
    if (!r.sh)
        return;
    switch (e->kind) {
    case VD_TRIANGLE: hd_triangle(&e->u.tri); break;
    case VD_FASTFILL: fastfill(&e->u.fill); break;
    case VD_LFB_PIXEL: lfb_pixel(&e->u.lfb); break;
    case VD_TEX_WRITE: tex_write(&e->u.tex); break;
    case VD_CLUT: memcpy(r.clut, e->u.clut.clut, sizeof r.clut); break;
    case VD_FRAME:
        r.frame = e->u.frame;
        r.have_frame = 1;
        break;
    default: break; /* VD_SWAP: the frame names the displayed buffer */
    }
}

/* A batch's events, in order (render thread). The event is decoded into a local each time:
 * vdraw_batch_next writes only the members it stores. */
void vhd_replay(const struct vdraw_batch *b)
{
    struct vdraw_event e;
    size_t pos = 0;
    while (vdraw_batch_next(b, &pos, &e))
        consume(&e);
}

/* --- the machine side -------------------------------------------------------------------- */

/* At a retrace (machine thread): a renderer the window asked for takes effect, once the render
 * thread runs (headless it never does, and nothing is shown). The batching sink is installed
 * while a renderer is on (another sink, a test's, is left alone and the renderer stays off),
 * and a VD_RESEED carries the copy it starts from. Off, the reseed is sent at once and the
 * render thread is waited for, so its last frames reach the window before the machine thread
 * shows the card's picture again. */
void vhd_apply(void)
{
    int want = atomic_load_explicit(&requested, memory_order_acquire);
    struct vdraw_event e;
    struct vdraw_reseed *rs = &e.u.reseed;
    uint16_t *fb = NULL;
    uint8_t *tex = NULL, *known = NULL;
    if (want == applied || !vdraw_consumer_running())
        return;
    if (vdraw_sink() != NULL && vdraw_sink() != vdraw_batch_sink)
        return;
    memset(&e, 0, sizeof e);
    e.kind = VD_RESEED;
    rs->scale = want & ~GPU_BIT;
    rs->gpu = (want & GPU_BIT) != 0;
    if (want) {
        const uint8_t *live_known, *live = tmu_memory(&live_known);
        fb = malloc((size_t)VFB_PIXELS * sizeof *fb);
        tex = malloc(TMU_TEX_BYTES);
        known = malloc(TMU_TEX_BYTES / 8);
        if (!fb || !tex || !known) {
            free(fb);
            free(tex);
            free(known);
            return; /* no memory: try again at the next retrace */
        }
        for (uint32_t p = 0; p < VFB_PIXELS; p++)
            fb[p] = vfb_peek(p);
        memcpy(tex, live, TMU_TEX_BYTES);
        memcpy(known, live_known, TMU_TEX_BYTES / 8);
        vfb_aux_range(&rs->aux_lo, &rs->aux_hi);
        vfb_buffers(rs->rgb_base, &rs->bufpixels, &rs->rowpixels);
        rs->fb = fb, rs->tex = tex, rs->tex_known = known;
        rs->tex_gen = tmu_tex_generation();
        vscr_shown_clut(rs->clut);
        vdraw_set_sink(vdraw_batch_sink, NULL);
    }
    vdraw_emit(&e); /* the batching sink copies the memories into the batch */
    if (!want) {
        vdraw_batch_flush();
        vdraw_set_sink(NULL, NULL);
        vdraw_queue_wait_empty();
    }
    free(fb);
    free(tex);
    free(known);
    applied = want;
}

/* --- the output --------------------------------------------------------------------------- */

#define RGB_R(w) (((w) >> 16) & 0xFFu)
#define RGB_G(w) (((w) >> 8) & 0xFFu)
#define RGB_B(w) ((w) & 0xFFu)

/* The ENHANCED output: the displayed buffer's S x S samples a pixel, through 8-bit pens built
 * from the latched clut by the card's own rule (voodoo_screen.c's recompute): an 8-bit channel
 * value's top 5 bits pick two neighbouring clut entries and its low 3 bits weigh them, exactly
 * what the 5- and 6-bit pens do with their values scaled to 8 bits. */
int voodoo_screen_hd(uint32_t *xrgb, int cap, int *w, int *h)
{
    uint32_t vw, vh, rowpix, base, n, S = (uint32_t)r.scale;
    const uint32_t *sm = r.sh;
    uint8_t r8[256], g8[256], b8[256];
    if (!S || !sm || !r.have_frame || !r.frame.visible)
        return -1;
    vw = r.frame.vw, vh = r.frame.vh;
    for (uint32_t v = 0; v < 256; v++) {
        uint32_t lo = v >> 3, f = v & 7u;
        r8[v] = (uint8_t)((RGB_R(r.clut[lo]) * (8 - f) + RGB_R(r.clut[lo + 1]) * f) >> 3);
        g8[v] = (uint8_t)((RGB_G(r.clut[lo]) * (8 - f) + RGB_G(r.clut[lo + 1]) * f) >> 3);
        b8[v] = (uint8_t)((RGB_B(r.clut[lo]) * (8 - f) + RGB_B(r.clut[lo + 1]) * f) >> 3);
    }
    *w = (int)(vw * S);
    *h = (int)(vh * S);
    if ((uint64_t)vw * vh * S * S > (uint64_t)cap)
        return -1;
    base = r.frame.shown_base;
    rowpix = r.frame.rowpixels;
    n = S * S;
    /* output row by output row, so the writes run in order (sample k = sy * S + sx of each
     * pixel lands at output (row * S + sy, c * S + sx)) */
    for (uint32_t row = 0; row < vh; row++)
        for (uint32_t sy = 0; sy < S; sy++) {
            uint32_t *out = xrgb + (size_t)(row * S + sy) * (vw * S);
            for (uint32_t c = 0; c < vw; c++) {
                uint64_t idx = (uint64_t)base + (uint64_t)row * rowpix + c;
                int inside = base != VFB_NO_BUFFER && idx < VFB_PIXELS;
                const uint32_t *in = inside ? sm + idx * n + sy * S : NULL;
                for (uint32_t sx = 0; sx < S; sx++) {
                    uint32_t px = inside ? in[sx] : 0;
                    *out++ = (uint32_t)r8[(px >> 16) & 0xFFu] << 16 |
                             (uint32_t)g8[(px >> 8) & 0xFFu] << 8 | b8[px & 0xFFu];
                }
            }
        }
    return (int)r.frame.number;
}
