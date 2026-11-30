/* gpu.c: the GPU renderer backend (gpu.h): the Voodoo's buffers as GL render targets at S x S
 * samples a pixel, redrawn from the draw events, and the displayed one read back for the window.
 *
 * The targets. The card's 2 MB holds its colour buffers and its aux buffer at fixed pixel
 * offsets with one row pitch (voodoo_fb.c's vfb_layout). Each becomes a texture with a
 * framebuffer object, rowpixels*S wide and rows*S high (rows: a buffer's pixels over the pitch):
 * three GL_RGBA8 colour targets, colour buffer i in target i, and one GL_R32F aux target holding
 * the aux buffer's 16-bit depth or alpha as its value (0 to 65535), so a later shader can read
 * the destination's depth and alpha for blending. Card row r of a buffer is target rows
 * [r*S, (r+1)*S): GL's y runs with the card's rows, and a read-back's first row is row 0, as
 * voodoo_screen_hd's is. The layout comes with the VD_RESEED (vfb_buffers). An event naming
 * another row pitch or aux buffer than the layout's is a layout change: the targets are made
 * again at the new size (from the event: two buffers and the aux at twice a buffer's offset,
 * as vfb_layout places them) and start cleared, until the next reseed fills them.
 *
 * The events (this task's part of them): a VD_RESEED for the GPU sets the scale, builds the
 * targets for its layout and seeds them from its copy of the card's memory (colour expanded
 * from 565 as voodoo_hd.c's reseed does, the aux buffer's values as they are), and seeds the
 * texture cache's copy of the texture memory (texcache.h, ruling R11); a VD_FASTFILL is a
 * scissored clear of its rectangle, rows flipped about the y origin under fbzMode bit 17, of
 * the colour target under bit 9 and the aux target under bit 10; VD_CLUT goes into the pen LUT
 * (below); VD_FRAME starts the read-back; VD_TEX_WRITE goes into the texture cache's copy;
 * VD_TRIANGLE is drawn (below); VD_LFB_PIXEL is a raw write, staged, or a pipeline write, drawn
 * (below). Every colour target's framebuffer has the aux target as its second attachment, so
 * one draw writes both.
 *
 * The shown buffer. A swap moves the front buffer and the shown latch (voodoo_fb.c's vfb_swap,
 * vfb_latch_shown, each emitting a VD_SWAP); the VD_FRAME then carries the shown buffer's first
 * pixel as the model reads it at that retrace (vfb_front_base), and that names the target read,
 * so VD_SWAP itself needs nothing here, as in voodoo_hd.c. A layout change (vfb_layout) can move
 * the front, back and shown indices without a VD_SWAP (Task 1's deferred minor); it cannot
 * reach the screen wrongly: the next VD_FRAME's shown_base is computed from the new layout and
 * latch, and a base that no target holds (no buffer, or one past the old layout) shows value 0,
 * exactly as the CPU renderer shows a base outside its shadow. The targets follow a layout
 * change by the row pitch and aux buffer the draws name (check_layout), and fully at the next
 * reseed.
 *
 * Rescaling: a scale change (the window's menu or CARNEVIL_RENDER_SCRIPT, gpunative following
 * the window's size) reaches the machine as a request (voodoo_render_request), which answers
 * with a VD_RESEED at the next retrace (vhd_apply): the targets are made again at the new size
 * and seeded from its copy of the card's memory, 565 expanded, and the aux values.
 *
 * Raw LFB writes (voodoo_hd.c's put_rgb, put_raw) go into a staging image at 1x per colour
 * buffer and one for the aux buffer, each with a dirty rectangle: the colour of pixel index p
 * into the buffer holding it (by the card's linear index, so a column past a row's end is the
 * next row's), the depth into the aux one. Before any event that draws or reads the targets (a
 * triangle, a fastfill, a pipeline LFB write, the frame), each dirty rectangle is uploaded to a
 * 1x texture and drawn as one quad over the target at scale, every sample taking its pixel,
 * nearest, the pixels never written discarded. No arithmetic: the movie's pixels are the CPU's.
 * Under the backdrop upscale (voodoo_backdrop_upscale, display only, scale 2 or more) the colour
 * quad instead draws each sample through shaders.c's edge-directed magnifier over the staged
 * pixels of the same flush (the depth stays per pixel, so the triangles drawn over the backdrop
 * test against the card's own values); the CPU renderer has no staging and replicates them.
 * Under its smooth setting (VHD_BD_SMOOTH) the staged rectangle is first drawn at 1x through
 * the dither filter's rule (shaders.c's DF_FS) into lsm, which the quad then reads.
 * Under the texture upscale (voodoo_texupscale) a triangle's texture comes with its upscaled
 * base level (texcache_get_up) on unit 4.
 * A pipeline LFB write is one point of the triangle program over its pixel's S x S samples.
 *
 * A triangle (gpu_draw_triangle) is one draw of shaders.c's program into its colour target.
 * The vertices are in target samples: x * S, and y * S, or under fbzMode bit 17 the y origin's
 * mirror ((yorigin + 1) - y) * S, which carries screen sample row Y to target row
 * (yorigin + 1) * S - 1 - Y, exactly hd_triangle's flipped row and reversed sub-row. Each
 * vertex carries the card's iterated values evaluated there in double, as hd_triangle
 * evaluates them at a sample: start + (vx - 0.5 - (ax >> 4)) * d/dx + (vy - 0.5 - (ay >> 4)) *
 * d/dy (the TMU's S, T, W with the triangle's sub-pixel shift); GL interpolates them linearly
 * in the screen (noperspective), so a fragment centre (X + 0.5, Y + 0.5) in samples gets them
 * at pixel ((X + 0.5) / S, (Y + 0.5) / S), hd_triangle's sample position.
 *
 * Coverage: hd_triangle draws sample (X, Y) when S * xl <= X + 0.5 < S * xr on scanline
 * Y + 0.5, xl and xr the span's edges, and S * y1 <= Y + 0.5 < S * y3 (round_coord rounds a
 * half down, so a span [round(S * xl), round(S * xr)) holds exactly those): the sample point
 * test, closed on the left and top, open on the right and bottom. GL's rasteriser tests the
 * same points, the fragment centres; only a sample exactly on an edge can differ, where GL's
 * tie-break is its top-left rule in window coordinates (y up: the card's top is GL's bottom
 * unless flipped).
 *
 * Clipping (fbzMode bit 0) is the scissor, in target samples: columns [cl * S, cr * S) and rows
 * [ct * S, cb * S) of clipLeftRight and clipLowYHighY, hd_triangle's own clip (its rows are
 * target rows, after the y flip). The writes: the colour (output 0) under fbzMode bit 9, the
 * aux value (output 1) under bit 10 when the draw's aux buffer is the aux target, each by a
 * colour mask; a triangle with the colour write off still draws, writing only depth or alpha.
 *
 * The depth test and blending take one of two paths (fast_path, ruling R16):
 *   - The fast path, wherever GL can express the mode: GL's depth test (fbzMode's function as
 *     glDepthFunc) against a GL_DEPTH_COMPONENT32F attachment shared by the colour targets and
 *     kept in step with the aux target (every aux write, by a triangle, a fastfill, a raw LFB
 *     depth write or the reseed, writes value / 65536 there too: exact in a float, so the test
 *     is exact), the shader's gl_FragDepth the depth test's source; and GL's blend
 *     (glBlendFuncSeparate, the factor codes' GL equivalents). GL's normalised blend rounds
 *     where the card's (c * s + d * d') >> 8 with its +1 factors truncates: within 2 a channel
 *     (2 at worst, reached by 13 of the 64 GL-mapped factor pairs; the census's pair stays
 *     within 1). Nothing is read in the shader, so the draw costs no pass break.
 *   - The shader-read path for the rest (factor code 15, alpha planes, a depth test without an
 *     aux buffer or with the zaColor source while the depth is written), and for every
 *     blending or depth-testing draw under CARNEVIL_GPU_EXACT=1: the shader compares against
 *     the aux target's value at the sample and blends with the colour target's, exactly as
 *     voodoo_pix.c's draw (the GL depth test then ALWAYS, the depth attachment still written).
 *     A draw reads its own samples only, each covered once by a triangle, so the colour and aux
 *     targets are bound as its textures while attached (units 2 and 3) under the texture
 *     barrier's rule (gl.h): a barrier before a reading draw whose rectangle meets one written
 *     since the last barrier (dirty_hits). Without a barrier in the driver (or
 *     CARNEVIL_GPU_DSTREAD=copy), the draw's rectangle of each target is copied into a texture
 *     first. Each reading draw costs Apple's GL a render-pass break (~0.14 ms at 2x).
 *
 * The output and the read-back (design decision 4): at a VD_FRAME the displayed buffer's
 * visible rectangle is drawn through the clut as latched (a 256 x 1 LUT of the 8-bit pens
 * voodoo_screen_hd builds, voodoo_screen.c's rule, made again at every VD_CLUT) into an output
 * target of the frame's size, which is read with glReadPixels into one of two pixel buffer
 * objects; gpu_frame maps the other, filled at the frame before, so the map finds a read the GPU
 * finished a frame ago and the render thread never waits on the GPU for it. The pens come back
 * as 0x00RRGGBB words, copied out as they are.
 *
 * Every GL call here runs on the thread holding the context: gpu_open and gpu_close on theirs,
 * everything else on the render thread, which binds the context at its first batch.
 */
#include "gpu.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../hw/hw.h"
#include "../../hw/vdraw.h"
#include "gl.h"
#include "shaders.h"
#include "texcache.h"

#define MAX_SCALE 8
#define VERTEX_FLOATS 11 /* shaders.h's attributes: pos 2, col 4, zw 2, stw 3 */
#define TRIAL_ROWPIXELS 512u /* the targets gpu_open tries: CarnEvil's own layout */
#define TRIAL_BUFPIXELS 131072u
#define MAX_DIRTY 64 /* rectangles tracked between texture barriers before one is assumed due */

struct target {
    GLuint tex, fbo;
};

struct slot {               /* one read-back: the frame's pens, w x h, 0x00RRGGBB */
    GLuint pbo;
    int pending;            /* read into pbo, not yet taken by gpu_frame */
    uint32_t number;
    int w, h;               /* the frame's size in samples */
};

static struct {
    struct gl_ctx ctx;
    int bound;    /* the render thread holds the context */
    int failed;   /* the backend gave up (render thread) */
    int on;       /* a VD_RESEED for the GPU is in force */
    int scale;
    uint32_t rgb_base[3], aux_base, bufpixels, rowpixels, rows;
    struct target col[3], aux;
    int tw, th;   /* the targets' size in samples (0: none) */
    GLint max_size;
    /* the output: the clut's pens as a 256 x 1 LUT (lut, updated by every VD_CLUT and reseed),
     * the program that draws the displayed target through it into out (ow x oh: the last
     * frame's size in samples), which the read-back reads */
    GLuint lut, oprog;
    GLint oloc[O_COUNT];
    struct target out;
    int ow, oh;
    struct slot slot[2];
    int newest;   /* the slot the last VD_FRAME read into */
    uint32_t *stage; /* tw * th upload staging, 4 bytes a sample */
    GLuint prog, vao, fogtex; /* the triangle program (shaders.c), its empty vertex array, fog */
    GLuint notex;   /* a complete 1 x 1 texture on units 0, 2, 3 when a draw reads none there */
    GLint loc[U_COUNT];
    uint8_t fogtab[65][2];  /* the fog table fogtex holds */
    int fog_loaded;
    /* the destination read (see the top): through the texture barrier, or (dst_copy) through
     * copies of the rectangle a draw covers into dcol and daux */
    int dst_copy;
    GLuint dcol, daux;
    /* the depth attachment (every colour target's): the aux values / 65536, kept in step with
     * the aux target by every write to it, for GL's depth test on the fast path; exact: the
     * shader-read path for every draw that reads (CARNEVIL_GPU_EXACT=1); paths: draws taken
     * by the fast path and by the shader-read path (gpu_draw_paths) */
    GLuint depth;
    int exact;
    unsigned long paths[2];
    int dirty[MAX_DIRTY][4]; /* target-sample rectangles written since the last barrier */
    int ndirty, dirty_all;   /* dirty_all: something unbounded was (a seed, a clear) */
    /* the raw LFB pixels staged at 1x (lst: colour buffers 0 to 2, 0xFFRRGGBB written, 0 not;
     * lsta: the aux buffer, (value, 1) written), each with its dirty rectangle [x0, x1) x
     * [y0, y1) in card pixels (empty: x0 >= x1), and what draws them */
    uint32_t *lst[3];
    float *lsta;
    uint32_t lpitch, lrows; /* the row pitch and rows the staging (and lcol, laux) was made for */
    int ldirty[4][4];
    GLuint lprog, lcol, laux;
    GLint lloc[B_COUNT];
    /* the smooth backdrop's pre-filter: its program, and the 1x texture (and framebuffer) of the
     * staging's colour smoothed, which the LFB program then reads */
    GLuint dprog, lsm, lsmfbo;
    GLint dloc[O_COUNT];
} g;

/* gpu_open finished (main thread, release; read with acquire before anything in g, so an open
 * while the render thread runs, from the window's menu, hands it a complete g), and the
 * backend gave up (render thread; gpu_failed reads it from the window's thread) */
static _Atomic int opened;
static _Atomic int gave_up;

static int is_open(void)
{
    return atomic_load_explicit(&opened, memory_order_acquire);
}

/* --- failure ------------------------------------------------------------------------------ */

void gpu_say_unavailable(const char *reason)
{
    fprintf(stderr, "carnevil: GPU renderer unavailable: %s; using the accurate picture\n",
            reason);
}

/* Give up on the render thread (design decision 6): one line, the accurate picture asked for,
 * every later batch ignored. */
static void fail(const char *reason)
{
    if (g.failed)
        return;
    g.failed = 1;
    atomic_store_explicit(&gave_up, 1, memory_order_relaxed);
    g.on = 0;
    gpu_say_unavailable(reason);
    vhd_gpu_shows(0);
    voodoo_render_request(0, 0);
}

static int gl_ok(const char *what, char *err, size_t errlen)
{
    GLenum e = gl.GetError();
    if (e == GL_NO_ERROR)
        return 0;
    snprintf(err, errlen, "GL error 0x%04X in %s", (unsigned)e, what);
    while (gl.GetError() != GL_NO_ERROR) {
    }
    return -1;
}

/* --- the targets -------------------------------------------------------------------------- */

static void drop_tex(GLuint *t)
{
    if (*t)
        gl.DeleteTextures(1, t);
    *t = 0;
}

/* The raw LFB staging and its 1x textures (lcol, laux) dropped. */
static void drop_staging(void)
{
    if (g.lsmfbo)
        gl.DeleteFramebuffers(1, &g.lsmfbo);
    g.lsmfbo = 0;
    drop_tex(&g.lsm);
    drop_tex(&g.lcol);
    drop_tex(&g.laux);
    for (int i = 0; i < 3; i++) {
        free(g.lst[i]);
        g.lst[i] = NULL;
    }
    free(g.lsta);
    g.lsta = NULL;
    g.lpitch = g.lrows = 0;
}

static void drop_targets(void)
{
    for (int i = 0; i < 4; i++) {
        struct target *t = i < 3 ? &g.col[i] : &g.aux;
        if (t->fbo)
            gl.DeleteFramebuffers(1, &t->fbo);
        drop_tex(&t->tex);
        t->fbo = 0;
    }
    drop_tex(&g.dcol);
    drop_tex(&g.daux);
    drop_tex(&g.depth);
    drop_staging();
    free(g.stage);
    g.stage = NULL;
    g.tw = g.th = 0;
}

/* A w x h texture of one level, nearest-sampled, unfilled. */
static GLuint make_tex(int w, int h, GLint ifmt, GLenum fmt, GLenum type)
{
    GLuint t;
    gl.GenTextures(1, &t);
    gl.BindTexture(GL_TEXTURE_2D, t);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    gl.TexImage2D(GL_TEXTURE_2D, 0, ifmt, w, h, 0, fmt, type, NULL);
    gl.BindTexture(GL_TEXTURE_2D, 0);
    return t;
}

static int make_target(struct target *t, GLint ifmt, GLenum fmt, GLenum type, char *err,
                       size_t errlen)
{
    static const GLenum draw0 = GL_COLOR_ATTACHMENT0;
    GLenum status;
    t->tex = make_tex(g.tw, g.th, ifmt, fmt, type);
    gl.GenFramebuffers(1, &t->fbo);
    gl.BindFramebuffer(GL_FRAMEBUFFER, t->fbo);
    gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->tex, 0);
    gl.DrawBuffers(1, &draw0);
    status = gl.CheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        snprintf(err, errlen, "a %s render target is incomplete (status 0x%04X)",
                 ifmt == GL_R32F ? "GL_R32F" : "GL_RGBA8", (unsigned)status);
        return -1;
    }
    return gl_ok("making a render target", err, errlen);
}

/* The aux target as every colour target's second attachment, so one draw writes a colour and
 * an aux value (shaders.h's outputs 0 and 1), and the depth attachment shared by all three. */
static int attach_aux(char *err, size_t errlen)
{
    static const GLenum draws[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
    g.depth = make_tex(g.tw, g.th, GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, GL_FLOAT);
    for (int i = 0; i < 3; i++) {
        GLenum status;
        gl.BindFramebuffer(GL_FRAMEBUFFER, g.col[i].fbo);
        gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, g.aux.tex, 0);
        gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, g.depth, 0);
        gl.DrawBuffers(2, draws);
        gl.ReadBuffer(GL_COLOR_ATTACHMENT0);
        status = gl.CheckFramebufferStatus(GL_FRAMEBUFFER);
        if (status != GL_FRAMEBUFFER_COMPLETE) {
            snprintf(err, errlen, "a colour target with the aux target attached is incomplete "
                     "(status 0x%04X)", (unsigned)status);
            return -1;
        }
    }
    gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
    return gl_ok("attaching the aux target", err, errlen);
}

/* Nothing staged (the staging's memory, if any, zeroed: no pixel written). */
static void lfb_reset(void)
{
    size_t n = (size_t)g.rowpixels * g.rows;
    for (int i = 0; i < 4; i++)
        g.ldirty[i][0] = g.ldirty[i][2] = 0;
    for (int i = 0; i < 3; i++)
        if (g.lst[i])
            memset(g.lst[i], 0, n * sizeof *g.lst[i]);
    if (g.lsta)
        memset(g.lsta, 0, n * 2 * sizeof *g.lsta);
}

/* The targets for scale and the layout in g, all cleared to 0 (no work when they already have
 * that size: then only cleared if clear is set). 0, or -1 with the reason. */
static int build_targets(int scale, int clear, char *err, size_t errlen)
{
    static const GLfloat zero[4] = {0, 0, 0, 0};
    uint32_t rows = g.rowpixels ? (g.bufpixels + g.rowpixels - 1) / g.rowpixels : 0;
    int tw = (int)(g.rowpixels * (uint32_t)scale), th = (int)(rows * (uint32_t)scale);
    int same = tw == g.tw && th == g.th && g.col[0].fbo;
    g.rows = rows;
    if (!same) {
        drop_targets();
        if (!tw || !th)
            return 0; /* no layout yet: nothing is drawn until one comes */
        if (tw > g.max_size || th > g.max_size) {
            snprintf(err, errlen, "render targets of %d x %d exceed the GL limit of %d", tw, th,
                     (int)g.max_size);
            return -1;
        }
        g.tw = tw, g.th = th;
        g.stage = malloc((size_t)tw * (size_t)th * 4);
        if (!g.stage) {
            snprintf(err, errlen, "no memory for %d x %d render targets", tw, th);
            drop_targets();
            return -1;
        }
        for (int i = 0; i < 3; i++)
            if (make_target(&g.col[i], GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, err, errlen) != 0) {
                drop_targets();
                return -1;
            }
        if (make_target(&g.aux, GL_R32F, GL_RED, GL_FLOAT, err, errlen) != 0 ||
            attach_aux(err, errlen) != 0) {
            drop_targets();
            return -1;
        }
        if (g.dst_copy) {
            g.dcol = make_tex(tw, th, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE);
            g.daux = make_tex(tw, th, GL_R32F, GL_RED, GL_FLOAT);
        }
    }
    if (!g.lsta || g.lpitch != g.rowpixels || g.lrows != rows) {
        /* the 1x staging is the layout's row pitch by its rows, which the targets' size does not
         * fix: 4x at a pitch of 256 and 2x at 512 make the same targets from four times the
         * staging (final review, T6 minor 2), so it is made again on its own size */
        drop_staging();
        g.lcol = make_tex((int)g.rowpixels, (int)rows, GL_RGBA8, GL_BGRA,
                          GL_UNSIGNED_INT_8_8_8_8_REV);
        g.laux = make_tex((int)g.rowpixels, (int)rows, GL_RG32F, GL_RG, GL_FLOAT);
        g.lsm = make_tex((int)g.rowpixels, (int)rows, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE);
        {
            static const GLenum draw0 = GL_COLOR_ATTACHMENT0;
            gl.GenFramebuffers(1, &g.lsmfbo);
            gl.BindFramebuffer(GL_FRAMEBUFFER, g.lsmfbo);
            gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g.lsm, 0);
            gl.DrawBuffers(1, &draw0);
            if (gl.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                snprintf(err, errlen, "the smooth backdrop's target is incomplete");
                gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
                drop_targets();
                return -1;
            }
            gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
        }
        for (int i = 0; i < 3; i++)
            g.lst[i] = malloc((size_t)g.rowpixels * rows * sizeof *g.lst[i]);
        g.lsta = malloc((size_t)g.rowpixels * rows * 2 * sizeof *g.lsta);
        g.lpitch = g.rowpixels, g.lrows = rows;
        if (!g.lst[0] || !g.lst[1] || !g.lst[2] || !g.lsta) {
            snprintf(err, errlen, "no memory for the LFB staging of %u x %u", g.rowpixels, rows);
            drop_targets();
            return -1;
        }
        lfb_reset();
    }
    if (same && !clear)
        return 0;
    lfb_reset();
    g.ndirty = 0, g.dirty_all = 1; /* cleared below: the next read waits for it */
    gl.Disable(GL_SCISSOR_TEST);
    for (int i = 0; i < 4; i++) {
        gl.BindFramebuffer(GL_FRAMEBUFFER, i < 3 ? g.col[i].fbo : g.aux.fbo);
        gl.ClearBufferfv(GL_COLOR, 0, zero);
    }
    gl.BindFramebuffer(GL_FRAMEBUFFER, g.col[0].fbo);
    gl.ClearBufferfv(GL_DEPTH, 0, zero); /* the depth attachment, in step with the aux's 0 */
    gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
    return gl_ok("clearing the render targets", err, errlen);
}

/* The target colour buffer base is drawn into (-1: none of them). */
static int target_of(uint32_t base)
{
    if (base == VFB_NO_BUFFER)
        return -1;
    for (int i = 0; i < 3; i++)
        if (g.rgb_base[i] == base)
            return i;
    return -1;
}

static uint32_t expand565(uint16_t px)
{
    uint32_t cr = (px >> 11) & 0x1Fu, cg = (px >> 5) & 0x3Fu, cb = px & 0x1Fu;
    return ((cr << 3 | cr >> 2) << 16) | ((cg << 2 | cg >> 4) << 8) | (cb << 3 | cb >> 2);
}

/* One target from the reseed's copy of the card's memory, from pixel base on, every pixel in
 * its S x S samples: colour expanded from 565 (0x00RRGGBB as BGRA bytes), or aux values. */
static void seed_target(const struct target *t, const uint16_t *fb, uint32_t base, int is_aux)
{
    int S = g.scale;
    float *fstage = (float *)(void *)g.stage;
    for (uint32_t r = 0; r < g.rows; r++)
        for (uint32_t x = 0; x < g.rowpixels; x++) {
            uint64_t p = (uint64_t)base + (uint64_t)r * g.rowpixels + x;
            uint16_t v = p < VFB_PIXELS ? fb[p] : 0;
            for (int sy = 0; sy < S; sy++) {
                size_t at = ((size_t)r * (size_t)S + (size_t)sy) * (size_t)g.tw +
                            (size_t)x * (size_t)S;
                for (int sx = 0; sx < S; sx++) {
                    if (is_aux)
                        fstage[at + (size_t)sx] = (float)v;
                    else
                        g.stage[at + (size_t)sx] = expand565(v);
                }
            }
        }
    gl.BindTexture(GL_TEXTURE_2D, t->tex);
    gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
    if (is_aux) {
        gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, g.tw, g.th, GL_RED, GL_FLOAT, g.stage);
        for (size_t k = 0; k < (size_t)g.tw * (size_t)g.th; k++) /* the depth: v / 65536 */
            fstage[k] *= 1.0f / 65536.0f;
        gl.BindTexture(GL_TEXTURE_2D, g.depth);
        gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, g.tw, g.th, GL_DEPTH_COMPONENT, GL_FLOAT,
                         g.stage);
    } else
        gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, g.tw, g.th, GL_BGRA,
                         GL_UNSIGNED_INT_8_8_8_8_REV, g.stage);
    gl.BindTexture(GL_TEXTURE_2D, 0);
}

static void drop_reads(void)
{
    g.slot[0].pending = g.slot[1].pending = 0;
}

/* A latched clut (VD_CLUT, or the reseed's) into the LUT: texel v the pens of channel value v,
 * voodoo_screen_hd's rule (voodoo_screen.c's recompute): v's top 5 bits pick two neighbouring
 * clut entries, its low 3 bits weigh them. */
static void set_clut(const uint32_t clut[33])
{
    uint8_t pens[256][4];
    for (uint32_t v = 0; v < 256; v++) {
        uint32_t lo = v >> 3, f = v & 7u;
        for (int c = 0; c < 3; c++) {
            int sh = 16 - 8 * c;
            pens[v][c] = (uint8_t)((((clut[lo] >> sh) & 0xFFu) * (8 - f) +
                                    ((clut[lo + 1] >> sh) & 0xFFu) * f) >> 3);
        }
        pens[v][3] = 0;
    }
    gl.ActiveTexture(GL_TEXTURE0);
    gl.BindTexture(GL_TEXTURE_2D, g.lut);
    gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
    gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 1, GL_RGBA, GL_UNSIGNED_BYTE, pens);
    gl.BindTexture(GL_TEXTURE_2D, 0);
}

/* A VD_RESEED: on at its scale with its layout and memory, or off. Off, the machine shows the
 * card's picture again; a rescale (on again at another scale) leaves vhd_gpu_shows as it was,
 * so the window keeps the last GPU frame for the reseed's frame without a read-back rather
 * than taking one 1x card frame (carnevil.c's render_batch). */
static void reseed(const struct vdraw_reseed *rs)
{
    char err[256];
    drop_reads();
    g.on = 0;
    if (!rs->gpu || rs->scale < 1 || !rs->fb) {
        vhd_gpu_shows(0);
        return;
    }
    if (rs->scale > MAX_SCALE) {
        snprintf(err, sizeof err, "scale %d is past %d", rs->scale, MAX_SCALE);
        fail(err);
        return;
    }
    memcpy(g.rgb_base, rs->rgb_base, sizeof g.rgb_base);
    g.aux_base = rs->aux_hi > rs->aux_lo ? rs->aux_lo : VFB_NO_BUFFER;
    g.bufpixels = rs->bufpixels;
    g.rowpixels = rs->rowpixels;
    g.scale = rs->scale;
    if (build_targets(g.scale, 1, err, sizeof err) != 0) {
        fail(err);
        return;
    }
    if (g.tw) {
        for (int i = 0; i < 3; i++)
            if (g.rgb_base[i] != VFB_NO_BUFFER)
                seed_target(&g.col[i], rs->fb, g.rgb_base[i], 0);
        if (g.aux_base != VFB_NO_BUFFER)
            seed_target(&g.aux, rs->fb, g.aux_base, 1);
        if (gl_ok("seeding the render targets", err, sizeof err) != 0) {
            fail(err);
            return;
        }
    }
    /* the texture cache's own copy of the texture memory (ruling R11), every texture dropped */
    if (texcache_reseed(rs->tex, rs->tex_known, rs->tex_gen) != 0) {
        fail("no memory for the texture cache's copy of the texture memory");
        return;
    }
    set_clut(rs->clut);
    g.on = 1;
}

/* An event's row pitch, and aux buffer (has_aux: the event names one), against the layout: a
 * different one is a layout change, and the targets are made again for it (see the top). */
static void check_layout(uint32_t rowpixels, int has_aux, uint32_t aux_base)
{
    char err[256];
    if (rowpixels == g.rowpixels && (!has_aux || aux_base == g.aux_base))
        return;
    g.rowpixels = rowpixels;
    if (has_aux && aux_base != VFB_NO_BUFFER) {
        g.bufpixels = aux_base / 2;
        g.rgb_base[0] = 0, g.rgb_base[1] = g.bufpixels, g.rgb_base[2] = VFB_NO_BUFFER;
    } else if (has_aux) {
        g.rgb_base[0] = 0, g.rgb_base[1] = g.bufpixels, g.rgb_base[2] = 2 * g.bufpixels;
    }
    if (has_aux)
        g.aux_base = aux_base;
    drop_reads();
    if (build_targets(g.scale, 1, err, sizeof err) != 0)
        fail(err);
}

/* --- the draws ---------------------------------------------------------------------------- */

/* A rectangle of target samples ([x0, x1) x [y0, y1)) written: kept until the next barrier. */
static void dirty_add(int x0, int y0, int x1, int y1)
{
    if (g.ndirty == MAX_DIRTY) {
        g.dirty_all = 1;
        return;
    }
    g.dirty[g.ndirty][0] = x0, g.dirty[g.ndirty][1] = y0;
    g.dirty[g.ndirty][2] = x1, g.dirty[g.ndirty][3] = y1;
    g.ndirty++;
}

/* Whether a draw reading rectangle r must wait for a barrier: something written since the last
 * one overlaps it (the barrier's rule: a texel written by one draw is read safely only by a later
 * draw after a barrier; within a draw, only by the fragment that writes it, which a triangle's
 * samples, each covered once, satisfy). */
static int dirty_hits(const int r[4])
{
    if (g.dirty_all)
        return 1;
    for (int k = 0; k < g.ndirty; k++)
        if (r[0] < g.dirty[k][2] && g.dirty[k][0] < r[2] && r[1] < g.dirty[k][3] &&
            g.dirty[k][1] < r[3])
            return 1;
    return 0;
}

/* A scissored clear of rows [r0, r1) and columns [x0, x1) of a target, in card pixels. */
static void clear_rect(const struct target *t, int64_t x0, int64_t x1, int64_t r0, int64_t r1,
                       const GLfloat value[4])
{
    int64_t S = g.scale;
    x0 = x0 < 0 ? 0 : x0, r0 = r0 < 0 ? 0 : r0;
    x1 = x1 > (int64_t)g.rowpixels ? (int64_t)g.rowpixels : x1;
    r1 = r1 > (int64_t)g.rows ? (int64_t)g.rows : r1;
    if (x0 >= x1 || r0 >= r1)
        return;
    gl.BindFramebuffer(GL_FRAMEBUFFER, t->fbo);
    gl.Enable(GL_SCISSOR_TEST);
    gl.Scissor((GLint)(x0 * S), (GLint)(r0 * S), (GLsizei)((x1 - x0) * S),
               (GLsizei)((r1 - r0) * S));
    gl.ClearBufferfv(GL_COLOR, 0, value);
    if (t == &g.aux) { /* the depth attachment kept in step: value / 65536 */
        GLfloat d = value[0] * (1.0f / 65536.0f);
        gl.BindFramebuffer(GL_FRAMEBUFFER, g.col[0].fbo);
        gl.ClearBufferfv(GL_DEPTH, 0, &d);
    }
    gl.Disable(GL_SCISSOR_TEST);
    dirty_add((int)(x0 * S), (int)(r0 * S), (int)(x1 * S), (int)(r1 * S));
}

/* A completed fastfill (voodoo_hd.c's fastfill, as a clear): rows top to bottom, or under
 * fbzMode bit 17 their flips about the y origin, yorigin - bottom + 1 to yorigin - top. */
static void fastfill(const struct vdraw_fill *fl)
{
    int64_t r0 = fl->top, r1 = fl->bottom;
    int i;
    if (!g.on) /* off (a CPU renderer's batches): no GL work; the next GPU reseed lays out */
        return;
    check_layout(fl->rowpixels, 1, fl->aux_base);
    if (!g.on || !g.tw || fl->top >= fl->bottom || fl->left >= fl->right)
        return;
    if (fl->fbz & 0x20000u) {
        int64_t yo = (int32_t)fl->yorigin;
        r0 = yo - fl->bottom + 1;
        r1 = yo - fl->top + 1;
    }
    if ((fl->fbz & 0x200u) && (i = target_of(fl->rgb_base)) >= 0) {
        GLfloat c[4] = {fl->rgb[0] / 255.0f, fl->rgb[1] / 255.0f, fl->rgb[2] / 255.0f, 0};
        clear_rect(&g.col[i], fl->left, fl->right, r0, r1, c);
    }
    if ((fl->fbz & 0x400u) && fl->aux_base != VFB_NO_BUFFER && fl->aux_base == g.aux_base) {
        GLfloat z[4] = {(GLfloat)fl->za, 0, 0, 0};
        clear_rect(&g.aux, fl->left, fl->right, r0, r1, z);
    }
}

/* --- triangles ---------------------------------------------------------------------------- */

/* The program, its (empty) vertex array and the fog table's texture (gpu_open, context
 * current). The vertices are uniforms (set_vertices), not a buffer: rewriting a vertex buffer
 * the previous draw still holds costs Apple's GL a command buffer and a render pass a draw. */
static int make_program(char *err, size_t errlen)
{
    static const uint8_t zero[65 * 2];
    g.prog = shaders_build(g.ctx.glsl, g.loc, err, errlen);
    if (!g.prog)
        return -1;
    gl.GenVertexArrays(1, &g.vao);
    gl.GenTextures(1, &g.fogtex);
    gl.BindTexture(GL_TEXTURE_2D, g.fogtex);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    gl.PixelStorei(GL_UNPACK_ALIGNMENT, 1);
    gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RG8, 65, 1, 0, GL_RG, GL_UNSIGNED_BYTE, zero);
    gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
    gl.GenTextures(1, &g.notex);
    gl.BindTexture(GL_TEXTURE_2D, g.notex);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, zero);
    gl.BindTexture(GL_TEXTURE_2D, 0);
    g.fog_loaded = 0;
    gl.Enable(GL_PROGRAM_POINT_SIZE); /* a pipeline LFB pixel's point is S samples wide */
    /* the raw LFB pixels' program (its quad's corners from a uniform, the same empty array) */
    g.lprog = shaders_build_lfb(g.ctx.glsl, g.lloc, err, errlen);
    if (!g.lprog)
        return -1;
    /* the smooth backdrop's pre-filter */
    g.dprog = shaders_build_dfilter(g.ctx.glsl, g.dloc, err, errlen);
    if (!g.dprog)
        return -1;
    /* the output pass's program and the clut's pen LUT */
    g.oprog = shaders_build_out(g.ctx.glsl, g.oloc, err, errlen);
    if (!g.oprog)
        return -1;
    g.lut = make_tex(256, 1, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE);
    return gl_ok("making the triangle program", err, errlen);
}

/* --- the destination read and the pipeline draw -------------------------------------------- */

/* The destination of a draw into colour target i over rectangle r made readable: on units 2 and
 * 3, the colour target and the aux target themselves (after a texture barrier, if something
 * written since the last one overlaps r), or copies of r of them (dst_copy). A draw reading
 * nothing gets the placeholder there. */
static void dst_bind(int i, const int r[4], int reads)
{
    GLuint c = g.notex, a = g.notex;
    if (reads && !g.dst_copy) {
        if (dirty_hits(r)) {
            g.ctx.barrier();
            g.ndirty = 0, g.dirty_all = 0;
        }
        c = g.col[i].tex, a = g.aux.tex;
    } else if (reads) {
        gl.BindFramebuffer(GL_READ_FRAMEBUFFER, g.col[i].fbo);
        gl.ActiveTexture(GL_TEXTURE2);
        gl.BindTexture(GL_TEXTURE_2D, g.dcol);
        gl.ReadBuffer(GL_COLOR_ATTACHMENT0);
        gl.CopyTexSubImage2D(GL_TEXTURE_2D, 0, r[0], r[1], r[0], r[1], r[2] - r[0], r[3] - r[1]);
        gl.ActiveTexture(GL_TEXTURE3);
        gl.BindTexture(GL_TEXTURE_2D, g.daux);
        gl.ReadBuffer(GL_COLOR_ATTACHMENT1);
        gl.CopyTexSubImage2D(GL_TEXTURE_2D, 0, r[0], r[1], r[0], r[1], r[2] - r[0], r[3] - r[1]);
        gl.ReadBuffer(GL_COLOR_ATTACHMENT0);
        gl.BindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        c = g.dcol, a = g.daux;
    }
    gl.ActiveTexture(GL_TEXTURE2);
    gl.BindTexture(GL_TEXTURE_2D, c);
    gl.ActiveTexture(GL_TEXTURE3);
    gl.BindTexture(GL_TEXTURE_2D, a);
    gl.ActiveTexture(GL_TEXTURE0);
}

/* The mode uniforms of a draw and its texture (tex, 0 for none; up its upscaled levels, upk of
 * them, 0 for none) and fog table bound; the program in use. */
static void set_modes(const struct pix_modes *m, int textured, GLuint tex, GLuint up, int upk)
{
    gl.UseProgram(g.prog);
    gl.Uniform2f(g.loc[U_SIZE], (GLfloat)g.tw, (GLfloat)g.th);
    gl.Uniform1i(g.loc[U_SCALE], g.scale);
    gl.Uniform1ui(g.loc[U_FBZ], m->fbz);
    gl.Uniform1ui(g.loc[U_CP], m->cp);
    gl.Uniform1ui(g.loc[U_ALPHA], m->alpha);
    gl.Uniform1ui(g.loc[U_FOG], m->fog);
    gl.Uniform1ui(g.loc[U_ZACOLOR], m->zacolor);
    gl.Uniform1ui(g.loc[U_COLOR0], m->color0);
    gl.Uniform1ui(g.loc[U_COLOR1], m->color1);
    gl.Uniform1ui(g.loc[U_CHROMAKEY], m->chromakey);
    gl.Uniform1ui(g.loc[U_FOGCOLOR], m->fogcolor);
    gl.Uniform1ui(g.loc[U_STIPPLE], m->stipple);
    gl.Uniform1i(g.loc[U_TEXTURED], textured != 0);
    gl.Uniform1i(g.loc[U_TEXON], tex != 0);
    /* the smooth texture filter: the renderer's copy of the filter bits only (shaders.c's
     * texel and combine_taps), as the CPU renderer's (voodoo_hd.c) */
    gl.Uniform1i(g.loc[U_SMOOTH], textured && voodoo_texfilter() == VHD_TEX_SMOOTH);
    /* the texture upscale: the upscaled levels on unit 4, read only where u_upk says so */
    gl.Uniform1i(g.loc[U_UPK], textured && tex && up ? upk : 0);
    gl.ActiveTexture(GL_TEXTURE4);
    gl.BindTexture(GL_TEXTURE_2D, textured && tex && up ? up : g.notex);
    gl.ActiveTexture(GL_TEXTURE0);
    gl.BindTexture(GL_TEXTURE_2D, tex ? tex : g.notex); /* the shader reads it only if tex */
    gl.ActiveTexture(GL_TEXTURE1);
    gl.BindTexture(GL_TEXTURE_2D, g.fogtex);
    if ((m->fog & 1u) && (!g.fog_loaded || memcmp(g.fogtab, m->fogtable, sizeof g.fogtab) != 0)) {
        memcpy(g.fogtab, m->fogtable, sizeof g.fogtab);
        gl.PixelStorei(GL_UNPACK_ALIGNMENT, 1);
        gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 65, 1, GL_RG, GL_UNSIGNED_BYTE, g.fogtab);
        gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
        g.fog_loaded = 1;
    }
    gl.ActiveTexture(GL_TEXTURE0);
}

/* The bounding rectangle r of a triangle (target samples, from its 3 vertices of `stride`
 * floats, position first) cut to the target and, under fbzMode bit 0, to the clip rectangle
 * (cliplr, cliptb: card pixels, target rows, left and top inclusive): hd_triangle's clip, column
 * X kept in [cl * S, cr * S), row in [ct, cb). Whether anything is left. */
static int draw_rect(const float *v, int stride, uint32_t fbz, uint32_t cliplr, uint32_t cliptb,
                     int r[4])
{
    float x0 = v[0], x1 = v[0], y0 = v[1], y1 = v[1];
    int S = g.scale;
    for (int k = 1; k < 3; k++) {
        const float *p = v + k * stride;
        x0 = p[0] < x0 ? p[0] : x0, x1 = p[0] > x1 ? p[0] : x1;
        y0 = p[1] < y0 ? p[1] : y0, y1 = p[1] > y1 ? p[1] : y1;
    }
    r[0] = x0 < 0.0f ? 0 : x0 > (float)g.tw ? g.tw : (int)x0;
    r[1] = y0 < 0.0f ? 0 : y0 > (float)g.th ? g.th : (int)y0;
    r[2] = x1 < 0.0f ? 0 : x1 + 1.0f > (float)g.tw ? g.tw : (int)x1 + 1;
    r[3] = y1 < 0.0f ? 0 : y1 + 1.0f > (float)g.th ? g.th : (int)y1 + 1;
    if (fbz & 1u) {
        int cl = (int)((cliplr >> 16) & 0x3FFu) * S, cr = (int)(cliplr & 0x3FFu) * S;
        int ct = (int)((cliptb >> 16) & 0x3FFu) * S, cb = (int)(cliptb & 0x3FFu) * S;
        r[0] = r[0] > cl ? r[0] : cl, r[2] = r[2] < cr ? r[2] : cr;
        r[1] = r[1] > ct ? r[1] : ct, r[3] = r[3] < cb ? r[3] : cb;
    }
    return r[0] < r[2] && r[1] < r[3];
}

/* n vertices of VERTEX_FLOATS floats as the program's u_vtx (three vec4 a vertex: x, y, r, g;
 * b, a, z, w; s, t, q, 0), which the vertex shader indexes by gl_VertexID. */
static void set_vertices(const float *vb, int n)
{
    GLfloat u[3 * 12] = {0};
    for (int v = 0; v < n; v++)
        memcpy(u + 12 * v, vb + VERTEX_FLOATS * v, VERTEX_FLOATS * sizeof(float));
    gl.Uniform4fv(g.loc[U_VTX], 3 * n, u);
}

/* One draw of the pipeline program (its vertices and uniforms set) into colour target
 * i, scissored to r: the destination made readable if the draw reads it (blending or the depth
 * test), the colour written under `colour` (fbzMode bit 9), the aux value under `aux` (bit 10,
 * the draw's aux buffer the aux target), `hasaux` saying whether its depth reads come from the
 * aux target (else 0, as the card's with no aux buffer). */
/* Whether a draw goes the fast path (ruling R16): GL's depth test against the depth attachment
 * and GL's blend, the shader reading nothing. Not for what GL cannot express: a blend factor
 * code 15 (source saturate, destination colour-before-fog); alpha planes (fbzMode bit 18: the
 * destination alpha is the aux value, and the aux written is the blended alpha) under a blend,
 * a depth test or an aux write; a depth test with no aux buffer (the card compares with 0); or
 * one whose source is zaColor (bit 20) while the depth value is written. The alpha-blend
 * dither subtraction (bit 19) takes nothing from the path: the shadow renderers' destination is
 * undithered, so it does nothing there (pix_draw_hd), and the census's 0x000B4779 sets it.
 * Under CARNEVIL_GPU_EXACT=1 every draw that blends or depth-tests reads in the shader. */
static int fast_path(const struct pix_modes *m, int aux, int hasaux)
{
    int blend = (m->alpha & 0x10u) != 0, dtest = (m->fbz & 0x10u) != 0;
    if (!blend && !dtest)
        return 1;
    if (g.exact)
        return 0;
    if (blend && (((m->alpha >> 8) & 0xFu) == 15 || ((m->alpha >> 12) & 0xFu) == 15))
        return 0;
    if ((m->fbz & 0x40000u) && (blend || dtest || aux))
        return 0;
    if (dtest && (!hasaux || ((m->fbz & 0x100000u) && aux)))
        return 0;
    return 1;
}

static void draw_pipe(int i, const struct pix_modes *m, GLenum mode, GLsizei count,
                      const int r[4], int colour, int aux, int hasaux)
{
    /* GL's factor for each alphaMode code (blend_factor), as the source factor (the "colour" is
     * the destination's) and the destination one (the source's). The destination alpha without
     * alpha planes is 0xFF: code 3's (da + 1) / 256 is one, code 7's 1 / 256 about zero. */
    static const GLenum SRC[8] = {GL_ZERO, GL_SRC_ALPHA, GL_DST_COLOR, GL_ONE,
                                  GL_ONE,  GL_ONE_MINUS_SRC_ALPHA, GL_ONE_MINUS_DST_COLOR,
                                  GL_ZERO};
    static const GLenum DST[8] = {GL_ZERO, GL_SRC_ALPHA, GL_SRC_COLOR, GL_ONE,
                                  GL_ONE,  GL_ONE_MINUS_SRC_ALPHA, GL_ONE_MINUS_SRC_COLOR,
                                  GL_ZERO};
    static const GLenum FUNC[8] = {GL_NEVER,   GL_LESS,     GL_EQUAL,  GL_LEQUAL,
                                   GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS};
    int blend = (m->alpha & 0x10u) != 0, dtest = (m->fbz & 0x10u) != 0;
    int fast = fast_path(m, aux, hasaux), reads = !fast && (blend || dtest);
    unsigned sf = (m->alpha >> 8) & 0xFu, df = (m->alpha >> 12) & 0xFu;
    GLboolean c = colour ? GL_TRUE : GL_FALSE, a = aux ? GL_TRUE : GL_FALSE;
    g.paths[!fast]++;
    dst_bind(i, r, reads);
    gl.Uniform1i(g.loc[U_HASAUX], hasaux);
    gl.Uniform1i(g.loc[U_DSTREAD], reads);
    gl.Uniform1i(g.loc[U_FAST], fast);
    gl.BindFramebuffer(GL_FRAMEBUFFER, g.col[i].fbo);
    gl.Viewport(0, 0, g.tw, g.th);
    gl.ColorMaski(0, c, c, c, c);
    gl.ColorMaski(1, a, a, a, a);
    /* the depth attachment: tested by GL on the fast path, written wherever the aux is */
    gl.Enable(GL_DEPTH_TEST);
    gl.DepthFunc(fast && dtest ? FUNC[(m->fbz >> 5) & 7u] : GL_ALWAYS);
    gl.DepthMask(a);
    if (fast && blend) {
        gl.Enablei(GL_BLEND, 0);
        gl.BlendFuncSeparate(sf < 8 ? SRC[sf] : GL_ZERO, df < 8 ? DST[df] : GL_ZERO, GL_ONE,
                             GL_ZERO);
    }
    gl.Enable(GL_SCISSOR_TEST);
    gl.Scissor(r[0], r[1], r[2] - r[0], r[3] - r[1]);
    gl.BindVertexArray(g.vao);
    gl.DrawArrays(mode, 0, count);
    gl.Disable(GL_SCISSOR_TEST);
    gl.Disablei(GL_BLEND, 0);
    gl.Disable(GL_DEPTH_TEST);
    gl.DepthMask(GL_TRUE);
    gl.ColorMaski(0, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    gl.ColorMaski(1, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    dst_bind(i, r, 0); /* the targets off the texture units again */
    gl.BindTexture(GL_TEXTURE_2D, 0);
    /* the framebuffer stays bound: unbinding it ends Apple's render pass at every draw */
    dirty_add(r[0], r[1], r[2], r[3]);
}

static uint32_t field(uint32_t v, int lo, int bits)
{
    return (v >> lo) & ((1u << bits) - 1u);
}

/* The TMU's texel-path uniforms: voodoo_tmu.c's layout (the LOD fields), the scale's base LOD
 * (tmu_iter_start_hd's), and the level range [base, max] of the texture bound, as the texture
 * cache reports it built (texcache_get), so the shader's texelFetch level, ilod - base, is
 * relative to the texture's own GL_TEXTURE_BASE_LEVEL by construction. */
static void tmu_uniforms(const struct tmu_snapshot *s, const int levels[2])
{
    uint32_t lod = s->tlod, det = s->tdetail, lodmask = 0x1FFu;
    int32_t wmask = 0xFF, hmask = 0xFF;
    struct tmu_iter it;
    if (field(lod, 19, 1))
        lodmask = field(lod, 18, 1) ? 0x0AAu : 0x155u;
    if (field(lod, 20, 1))
        hmask >>= field(lod, 21, 2);
    else
        wmask >>= field(lod, 21, 2);
    tmu_iter_start_hd(&it, s, 0, 0, g.scale);
    gl.Uniform1ui(g.loc[U_TEXMODE], s->texmode);
    gl.Uniform1i(g.loc[U_SENDCFG], (s->trexinit1 & (1u << 18)) != 0);
    gl.Uniform1i(g.loc[U_LODBASE], it.lodbase);
    gl.Uniform1i(g.loc[U_LODMIN], (GLint)(field(lod, 0, 6) << 6));
    gl.Uniform1i(g.loc[U_LODMAX], (GLint)(field(lod, 6, 6) << 6));
    gl.Uniform1i(g.loc[U_LODBIAS], (GLint)(int8_t)(uint8_t)(field(lod, 12, 6) << 2) * 16);
    gl.Uniform1ui(g.loc[U_LODMASK], lodmask);
    gl.Uniform1i(g.loc[U_WMASK], wmask);
    gl.Uniform1i(g.loc[U_HMASK], hmask);
    gl.Uniform1i(g.loc[U_DETAILMAX], (GLint)field(det, 0, 8));
    gl.Uniform1i(g.loc[U_DETAILBIAS], (GLint)(int8_t)(uint8_t)(field(det, 8, 6) << 2) * 64);
    gl.Uniform1i(g.loc[U_DETAILSCALE], (GLint)field(det, 14, 3));
    gl.Uniform1i(g.loc[U_LEVEL0], levels[0]);
    gl.Uniform1i(g.loc[U_LEVEL1], levels[1]);
}

void gpu_draw_triangle(const struct vdraw_tri *t)
{
    const double k32 = 4294967296.0;
    double ox = (double)(t->ax >> 4), oy = (double)(t->ay >> 4), S;
    const struct pix_modes *m = &t->m;
    int flip = (m->fbz & 0x20000u) != 0, i, sendcfg;
    float vb[3 * VERTEX_FLOATS];
    GLuint tex = 0, up = 0;
    int levels[2] = {0, 0}; /* the bound texture's [base, max] (none: unread, u_texon 0) */
    int upk = 0;
    int colour = (m->fbz & 0x200u) != 0, hasaux, aux, r[4];
    if (!g.on || !g.prog)
        return;
    check_layout(t->rowpixels, 1, t->aux_base);
    if (!g.on || !g.tw)
        return;
    hasaux = t->aux_base != VFB_NO_BUFFER && t->aux_base == g.aux_base;
    aux = (m->fbz & 0x400u) && hasaux;
    i = target_of(t->rgb_base);
    if ((colour && i < 0) || (!colour && !aux))
        return; /* a colour buffer that is no target (R10), or nothing written */
    if (i < 0)
        i = 0; /* an aux-only draw: any target's framebuffer has the aux attached */
    S = g.scale;
    for (int v = 0; v < 3; v++) {
        float *o = vb + v * VERTEX_FLOATS;
        double vx = t->v[v][0], vy = t->v[v][1], dx = vx - 0.5 - ox, dy = vy - 0.5 - oy;
        o[0] = (float)(vx * S);
        o[1] = (float)(flip ? ((double)(int32_t)t->yorigin + 1.0 - vy) * S : vy * S);
        o[2] = (float)((t->sr + dy * t->drdy + dx * t->drdx) / 4096.0);
        o[3] = (float)((t->sg + dy * t->dgdy + dx * t->dgdx) / 4096.0);
        o[4] = (float)((t->sb + dy * t->dbdy + dx * t->dbdx) / 4096.0);
        o[5] = (float)((t->sa + dy * t->dady + dx * t->dadx) / 4096.0);
        o[6] = (float)((t->sz + dy * t->dzdy + dx * t->dzdx) / 4096.0);
        o[7] = (float)(((double)t->sw + dy * (double)t->dwdy + dx * (double)t->dwdx) / k32);
        o[8] = o[9] = 0.0f, o[10] = 1.0f;
        if (t->textured) {
            const struct tmu_snapshot *s = &t->tmu;
            o[8] = (float)(((double)(s->starts + s->subs) + dy * (double)s->dsdy +
                            dx * (double)s->dsdx) / k32);
            o[9] = (float)(((double)(s->startt + s->subt) + dy * (double)s->dtdy +
                            dx * (double)s->dtdx) / k32);
            o[10] = (float)(((double)(s->startw + s->subw) + dy * (double)s->dwdy +
                             dx * (double)s->dwdx) / k32);
        }
    }
    if (!draw_rect(vb, VERTEX_FLOATS, m->fbz, t->cliplr, t->cliptb, r))
        return;
    sendcfg = (t->tmu.trexinit1 & (1u << 18)) != 0;
    gl.ActiveTexture(GL_TEXTURE0);
    if (t->textured && !sendcfg) /* binds, unbinds unit 0 */
        tex = texcache_get_up(&t->tmu, t->tmu.tex_gen, levels, m, voodoo_texupscale(), &up, &upk);
    set_modes(m, t->textured, tex, up, upk);
    if (t->textured)
        tmu_uniforms(&t->tmu, levels);
    set_vertices(vb, 3);
    draw_pipe(i, m, GL_TRIANGLES, 3, r, colour, aux, hasaux);
}

/* A pipeline LFB pixel (voodoo_hd.c's lfb_pixel: the pixel through pix_draw_hd in each of its
 * samples): one point over its S x S samples at column in.x, target row in.y, with the pixel's
 * entered values as constant attributes (the colour as the clamped value it is, Z its raw / 4096,
 * W / 2^48, no texel), through the pipeline on the event's modes. Not clipped, as the card's
 * own LFB pipeline write is not; a pixel past the row's end is cut (ruling R10). */
static void lfb_pipeline(const struct vdraw_lfb *l)
{
    const struct pix_modes *m = &l->m;
    const struct pix_in *in = &l->in;
    float vb[VERTEX_FLOATS];
    int colour = (m->fbz & 0x200u) != 0, hasaux, aux, i, r[4], S;
    if (!g.on || !g.prog)
        return;
    check_layout(l->rowpixels, 1, l->aux_base);
    if (!g.on || !g.tw)
        return;
    hasaux = l->aux_base != VFB_NO_BUFFER && l->aux_base == g.aux_base;
    aux = (m->fbz & 0x400u) && hasaux;
    i = target_of(l->rgb_base);
    if ((colour && i < 0) || (!colour && !aux) || in->x < 0 || in->y < 0 ||
        (uint32_t)in->x >= g.rowpixels || (uint32_t)in->y >= g.rows)
        return;
    if (i < 0)
        i = 0;
    S = g.scale;
    vb[0] = (float)(in->x * S) + 0.5f * (float)S;
    vb[1] = (float)(in->y * S) + 0.5f * (float)S;
    vb[2] = (float)in->r, vb[3] = (float)in->g, vb[4] = (float)in->b, vb[5] = (float)in->a;
    vb[6] = (float)((double)in->z / 4096.0);
    vb[7] = (float)((double)in->w / 281474976710656.0);
    vb[8] = vb[9] = 0.0f, vb[10] = 1.0f;
    r[0] = in->x * S, r[1] = in->y * S, r[2] = r[0] + S, r[3] = r[1] + S;
    set_modes(m, 0, 0, 0, 0);
    set_vertices(vb, 1);
    draw_pipe(i, m, GL_POINTS, 1, r, colour, aux, hasaux);
}

/* --- raw LFB pixels ------------------------------------------------------------------------ */

/* A raw LFB write (voodoo_hd.c's put_rgb / put_raw: every sample of the pixel), staged at 1x: a
 * colour at pixel index p goes to the colour buffer holding it (the last whose first pixel is at
 * or before p, its rows of the target, so a column past the row's end lands in the next row as
 * the card's linear index does), a depth to the aux buffer. Past a buffer's rows: cut (R10). */
static void lfb_raw(const struct vdraw_lfb *l)
{
    uint64_t span = (uint64_t)g.rowpixels * g.rows, off;
    int k = -1;
    if (!g.on || !g.tw || !g.lsta)
        return;
    if (l->has_color) {
        for (int i = 0; i < 3; i++)
            if (g.rgb_base[i] != VFB_NO_BUFFER && g.rgb_base[i] <= l->p &&
                (k < 0 || g.rgb_base[i] > g.rgb_base[k]))
                k = i;
        if (k < 0 || (off = l->p - g.rgb_base[k]) >= span)
            return;
        g.lst[k][off] = 0xFF000000u | (uint32_t)l->rgb[0] << 16 | (uint32_t)l->rgb[1] << 8 |
                        l->rgb[2];
    } else if (l->has_depth) {
        if (g.aux_base == VFB_NO_BUFFER || l->p < g.aux_base || (off = l->p - g.aux_base) >= span)
            return;
        k = 3;
        g.lsta[2 * off] = (float)l->depth, g.lsta[2 * off + 1] = 1.0f;
    } else {
        return;
    }
    {
        int x = (int)(off % g.rowpixels), y = (int)(off / g.rowpixels), *d = g.ldirty[k];
        if (d[0] >= d[2]) {
            d[0] = x, d[1] = y, d[2] = x + 1, d[3] = y + 1;
        } else {
            d[0] = x < d[0] ? x : d[0], d[2] = x + 1 > d[2] ? x + 1 : d[2];
            d[1] = y < d[1] ? y : d[1], d[3] = y + 1 > d[3] ? y + 1 : d[3];
        }
    }
}

/* The staged raw pixels drawn (before any other draw, and at the frame's end): for each staged
 * image with a dirty rectangle, the rectangle uploaded to its 1x texture and drawn as one quad
 * over the target at scale, nearest-sampled, the unwritten pixels discarded (shaders.h's LFB
 * program); the staging then emptied there. */
static void lfb_flush(void)
{
    int S = g.scale;
    if (!g.on || !g.tw || !g.lsta)
        return;
    for (int k = 0; k < 4; k++) {
        int *d = g.ldirty[k], w = d[2] - d[0], h = d[3] - d[1];
        int up = k < 3 && S >= 2 ? voodoo_backdrop_upscale() : VHD_BD_OFF;
        if (w <= 0 || h <= 0)
            continue;
        gl.ActiveTexture(GL_TEXTURE0);
        gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
        gl.PixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)g.rowpixels);
        if (k < 3) {
            gl.BindTexture(GL_TEXTURE_2D, g.lcol);
            gl.TexSubImage2D(GL_TEXTURE_2D, 0, d[0], d[1], w, h, GL_BGRA,
                             GL_UNSIGNED_INT_8_8_8_8_REV,
                             g.lst[k] + (size_t)d[1] * g.rowpixels + (size_t)d[0]);
        } else {
            gl.BindTexture(GL_TEXTURE_2D, g.laux);
            gl.TexSubImage2D(GL_TEXTURE_2D, 0, d[0], d[1], w, h, GL_RG, GL_FLOAT,
                             g.lsta + 2 * ((size_t)d[1] * g.rowpixels + (size_t)d[0]));
        }
        gl.PixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        if (up == VHD_BD_SMOOTH) {
            /* the pre-filter: the rectangle's staged colour smoothed into lsm at 1x, which the
             * LFB program reads instead */
            gl.UseProgram(g.dprog);
            gl.Uniform2f(g.dloc[O_SIZE], (GLfloat)g.rowpixels, (GLfloat)g.rows);
            gl.Uniform4f(g.dloc[O_RECT], (GLfloat)d[0], (GLfloat)d[1], (GLfloat)d[2],
                         (GLfloat)d[3]);
            gl.BindFramebuffer(GL_FRAMEBUFFER, g.lsmfbo);
            gl.Viewport(0, 0, (GLsizei)g.rowpixels, (GLsizei)g.rows);
            gl.BindVertexArray(g.vao);
            gl.DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            gl.BindTexture(GL_TEXTURE_2D, g.lsm);
        }
        gl.UseProgram(g.lprog);
        gl.Uniform4f(g.lloc[B_RECT], (GLfloat)(d[0] * S), (GLfloat)(d[1] * S),
                     (GLfloat)(d[2] * S), (GLfloat)(d[3] * S));
        gl.Uniform2f(g.lloc[B_SIZE], (GLfloat)g.tw, (GLfloat)g.th);
        gl.Uniform1i(g.lloc[B_SCALE], S);
        gl.Uniform1i(g.lloc[B_AUX], k == 3);
        /* the backdrop upscale (display only): colour only, and only where there are samples
         * to draw an edge in; the depth stays the card's pixel in every sample */
        gl.Uniform1i(g.lloc[B_UP], up);
        gl.BindFramebuffer(GL_FRAMEBUFFER, g.col[k < 3 ? k : 0].fbo);
        gl.Viewport(0, 0, g.tw, g.th);
        gl.ColorMaski(0, k < 3, k < 3, k < 3, k < 3);
        gl.ColorMaski(1, k == 3, k == 3, k == 3, k == 3);
        gl.BindVertexArray(g.vao);
        if (k == 3) { /* the aux blit writes the depth attachment too (its gl_FragDepth) */
            gl.Enable(GL_DEPTH_TEST);
            gl.DepthFunc(GL_ALWAYS);
        }
        gl.DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        gl.Disable(GL_DEPTH_TEST);
        gl.ColorMaski(0, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        gl.ColorMaski(1, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        gl.BindTexture(GL_TEXTURE_2D, 0);
        dirty_add(d[0] * S, d[1] * S, d[2] * S, d[3] * S);
        for (int y = d[1]; y < d[3]; y++) {
            size_t at = (size_t)y * g.rowpixels + (size_t)d[0];
            if (k < 3)
                memset(g.lst[k] + at, 0, (size_t)w * sizeof *g.lst[k]);
            else
                memset(g.lsta + 2 * at, 0, (size_t)w * 2 * sizeof *g.lsta);
        }
        d[0] = d[2] = 0;
    }
}

/* The output target at w x h samples (made again when the frame's size changes). */
static int out_target(int w, int h, char *err, size_t errlen)
{
    static const GLenum draw0 = GL_COLOR_ATTACHMENT0;
    if (g.out.fbo && g.ow == w && g.oh == h)
        return 0;
    if (g.out.fbo)
        gl.DeleteFramebuffers(1, &g.out.fbo);
    drop_tex(&g.out.tex);
    g.out.fbo = 0, g.ow = g.oh = 0;
    if (w > g.max_size || h > g.max_size) {
        snprintf(err, errlen, "a %d x %d frame exceeds the GL limit of %d", w, h, (int)g.max_size);
        return -1;
    }
    g.out.tex = make_tex(w, h, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE);
    gl.GenFramebuffers(1, &g.out.fbo);
    gl.BindFramebuffer(GL_FRAMEBUFFER, g.out.fbo);
    gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g.out.tex, 0);
    gl.DrawBuffers(1, &draw0);
    if (gl.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        snprintf(err, errlen, "the %d x %d output target is incomplete", w, h);
        return -1;
    }
    g.ow = w, g.oh = h;
    return gl_ok("making the output target", err, errlen);
}

/* A retrace: the displayed buffer (the frame's shown_base: the latch the swaps move, as the
 * model reads it at this retrace) drawn through the LUT into the output target, which is read
 * into the slot after the newest. A buffer that is no target (none, or one the layout does not
 * hold) shows value 0 everywhere, as the CPU renderer's does outside the card's memory. */
static void frame(const struct vdraw_frame *fr)
{
    char err[256];
    struct slot *s;
    int i, w, h;
    if (!g.on) /* as in fastfill: never a layout change, or a failure, while off */
        return;
    check_layout(fr->rowpixels, 0, 0);
    if (!g.on)
        return;
    g.newest ^= 1;
    s = &g.slot[g.newest];
    s->pending = 0;
    if (!fr->visible || !fr->vw || !fr->vh)
        return;
    w = (int)(fr->vw * (uint32_t)g.scale);
    h = (int)(fr->vh * (uint32_t)g.scale);
    if (out_target(w, h, err, sizeof err) != 0) {
        fail(err);
        return;
    }
    s->number = fr->number;
    s->w = w, s->h = h;
    i = g.tw ? target_of(fr->shown_base) : -1;
    gl.UseProgram(g.oprog);
    gl.Uniform2f(g.oloc[O_SIZE], (GLfloat)w, (GLfloat)h);
    gl.Uniform4f(g.oloc[O_RECT], 0.0f, 0.0f, (GLfloat)w, (GLfloat)h);
    gl.Uniform2f(g.oloc[O_READ], i < 0 ? 0.0f : (GLfloat)g.tw, i < 0 ? 0.0f : (GLfloat)g.th);
    gl.ActiveTexture(GL_TEXTURE0);
    gl.BindTexture(GL_TEXTURE_2D, i < 0 ? g.notex : g.col[i].tex);
    gl.ActiveTexture(GL_TEXTURE1);
    gl.BindTexture(GL_TEXTURE_2D, g.lut);
    gl.BindFramebuffer(GL_FRAMEBUFFER, g.out.fbo);
    gl.Viewport(0, 0, w, h);
    gl.BindVertexArray(g.vao);
    gl.DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    gl.BindTexture(GL_TEXTURE_2D, 0);
    gl.ActiveTexture(GL_TEXTURE0);
    gl.BindTexture(GL_TEXTURE_2D, 0);
    if (!s->pbo)
        gl.GenBuffers(1, &s->pbo);
    gl.BindFramebuffer(GL_READ_FRAMEBUFFER, g.out.fbo);
    gl.ReadBuffer(GL_COLOR_ATTACHMENT0);
    gl.PixelStorei(GL_PACK_ALIGNMENT, 4);
    gl.PixelStorei(GL_PACK_ROW_LENGTH, 0);
    gl.BindBuffer(GL_PIXEL_PACK_BUFFER, s->pbo);
    gl.BufferData(GL_PIXEL_PACK_BUFFER, (GLsizeiptr)w * h * 4, NULL, GL_STREAM_READ);
    gl.ReadPixels(0, 0, w, h, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, NULL);
    gl.BindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    gl.BindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    gl.Flush();
    if (gl_ok("reading the frame back", err, sizeof err) != 0) {
        fail(err);
        return;
    }
    s->pending = 1;
}

/* --- the interface ------------------------------------------------------------------------ */

int gpu_open(int scale, char *err, size_t errlen)
{
    const char *force = getenv("CARNEVIL_GPU_FORCE_FAIL");
    if (force && strcmp(force, "1") == 0) {
        snprintf(err, errlen, "CARNEVIL_GPU_FORCE_FAIL=1");
        return -1;
    }
    if (is_open())
        return 0;
    if (scale < 1 || scale > MAX_SCALE) {
        snprintf(err, errlen, "scale %d is not 1 to %d", scale, MAX_SCALE);
        return -1;
    }
    if (gl_create(&g.ctx, err, errlen) != 0)
        return -1;
    if (gl_bind(&g.ctx, err, errlen) != 0) {
        gl_destroy(&g.ctx);
        return -1;
    }
    gl.GetIntegerv(GL_MAX_TEXTURE_SIZE, &g.max_size);
    {
        /* the destination read: the texture barrier where the driver has one, else copies
         * (CARNEVIL_GPU_DSTREAD=copy forces the copies, a test's way to cover them) */
        const char *dr = getenv("CARNEVIL_GPU_DSTREAD");
        const char *ex = getenv("CARNEVIL_GPU_EXACT");
        g.dst_copy = !g.ctx.barrier || (dr && strcmp(dr, "copy") == 0);
        g.exact = ex && strcmp(ex, "1") == 0;
    }
    /* the trial targets, so an incomplete framebuffer is found before the run relies on it */
    g.rowpixels = TRIAL_ROWPIXELS;
    g.bufpixels = TRIAL_BUFPIXELS;
    g.scale = scale;
    if (build_targets(scale, 1, err, errlen) != 0 || make_program(err, errlen) != 0) {
        drop_targets();
        gl_destroy(&g.ctx); /* the program and its objects go with the context */
        memset(&g, 0, sizeof g);
        return -1;
    }
    gl.Finish();
    gl_release(&g.ctx); /* for the render thread (ruling R2) */
    g.newest = 1;
    atomic_store_explicit(&opened, 1, memory_order_release); /* last: g is complete */
    return 0;
}

void gpu_replay(const struct vdraw_batch *b)
{
    struct vdraw_event e;
    size_t pos = 0;
    char err[256];
    if (!is_open() || g.failed)
        return;
    if (!g.bound) {
        const char *force = getenv("CARNEVIL_GPU_FORCE_FAIL");
        if (force && strcmp(force, "late") == 0) {
            fail("CARNEVIL_GPU_FORCE_FAIL=late"); /* a test's late GL failure (gpu.h) */
            return;
        }
        if (gl_bind(&g.ctx, err, sizeof err) != 0) {
            fail(err);
            return;
        }
        g.bound = 1;
    }
    /* each event decoded into the local: vdraw_batch_next writes only the members it stores;
     * the staged raw LFB pixels drawn before any event that draws or reads the targets */
    while (!g.failed && vdraw_batch_next(b, &pos, &e)) {
        switch (e.kind) {
        case VD_RESEED: reseed(&e.u.reseed); break; /* the staging emptied with the targets */
        case VD_FASTFILL:
            lfb_flush();
            fastfill(&e.u.fill);
            break;
        case VD_CLUT:
            if (g.on) /* off: the next GPU reseed brings the clut */
                set_clut(e.u.clut.clut);
            break;
        case VD_FRAME:
            lfb_flush();
            frame(&e.u.frame);
            break;
        case VD_TEX_WRITE:
            if (g.on) /* off: the next GPU reseed brings the whole memory */
                texcache_write(&e.u.tex);
            break;
        case VD_TRIANGLE:
            lfb_flush();
            gpu_draw_triangle(&e.u.tri);
            break;
        case VD_LFB_PIXEL:
            if (e.u.lfb.pipeline) {
                lfb_flush();
                lfb_pipeline(&e.u.lfb);
            } else {
                lfb_raw(&e.u.lfb);
            }
            break;
        default: break; /* VD_SWAP: unused (the frame names the displayed buffer) */
        }
    }
}

int gpu_frame(uint32_t *xrgb, int cap, int *w, int *h)
{
    struct slot *s;
    const uint32_t *px;
    size_t n;
    char err[256];
    if (!is_open() || g.failed || !g.bound || !g.on)
        return -1;
    s = &g.slot[g.newest ^ 1]; /* the frame before the newest: one behind */
    if (!s->pending)
        return -1;
    s->pending = 0;
    *w = s->w, *h = s->h;
    n = (size_t)s->w * (size_t)s->h;
    if ((uint64_t)n > (uint64_t)(cap < 0 ? 0 : cap))
        return -1;
    /* the pens as the output pass wrote them, BGRA bytes: 0x00RRGGBB words already */
    gl.BindBuffer(GL_PIXEL_PACK_BUFFER, s->pbo);
    px = gl.MapBufferRange(GL_PIXEL_PACK_BUFFER, 0, (GLsizeiptr)(n * 4), GL_MAP_READ_BIT);
    if (!px) {
        gl.BindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        (void)gl_ok("mapping the read-back", err, sizeof err);
        fail("cannot map the frame's read-back buffer");
        return -1;
    }
    memcpy(xrgb, px, n * 4);
    gl.UnmapBuffer(GL_PIXEL_PACK_BUFFER);
    gl.BindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    return (int)s->number;
}

int gpu_texture_probe(const struct tmu_snapshot *s, int lod, uint8_t *rgba, int *w, int *h,
                      unsigned long stats[2])
{
    char err[256];
    GLuint tex;
    GLint tw = 0, th = 0;
    stats[0] = stats[1] = 0;
    if (!is_open() || g.failed || !g.bound || !g.on)
        return -1;
    tex = texcache_get(s, s->tex_gen, NULL);
    texcache_stats(&stats[0], &stats[1]);
    if (!tex)
        return -1;
    gl.BindTexture(GL_TEXTURE_2D, tex);
    gl.GetTexLevelParameteriv(GL_TEXTURE_2D, lod, GL_TEXTURE_WIDTH, &tw);
    gl.GetTexLevelParameteriv(GL_TEXTURE_2D, lod, GL_TEXTURE_HEIGHT, &th);
    if (rgba && tw > 0 && th > 0) {
        gl.PixelStorei(GL_PACK_ALIGNMENT, 4);
        gl.GetTexImage(GL_TEXTURE_2D, lod, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    }
    gl.BindTexture(GL_TEXTURE_2D, 0);
    *w = tw, *h = th;
    if (gl_ok("reading a cached texture back", err, sizeof err) != 0 || tw <= 0 || th <= 0)
        return -1;
    return 0;
}

int gpu_texture_levels(const struct tmu_snapshot *s, int out[4])
{
    int levels[2] = {-1, -1};
    GLint base = -1, max = -1;
    char err[256];
    GLuint tex;
    if (!is_open() || g.failed || !g.bound || !g.on)
        return -1;
    gl.ActiveTexture(GL_TEXTURE0);
    tex = texcache_get(s, s->tex_gen, levels); /* as gpu_draw_triangle asks */
    if (!tex)
        return -1;
    gl.BindTexture(GL_TEXTURE_2D, tex);
    gl.GetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, &base);
    gl.GetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, &max);
    gl.BindTexture(GL_TEXTURE_2D, 0);
    out[0] = levels[0], out[1] = levels[1], out[2] = (int)base, out[3] = (int)max;
    return gl_ok("reading a cached texture's levels", err, sizeof err) != 0 ? -1 : 0;
}

int gpu_aux_probe(uint16_t *out, int cap, int *w, int *h)
{
    const float *v = (const float *)(void *)g.stage;
    char err[256];
    size_t n;
    if (!is_open() || g.failed || !g.bound || !g.on || !g.tw)
        return -1;
    n = (size_t)g.tw * (size_t)g.th;
    *w = g.tw, *h = g.th;
    if (n > (size_t)(cap < 0 ? 0 : cap))
        return -1;
    lfb_flush();
    gl.BindFramebuffer(GL_READ_FRAMEBUFFER, g.aux.fbo);
    gl.ReadBuffer(GL_COLOR_ATTACHMENT0);
    gl.PixelStorei(GL_PACK_ALIGNMENT, 4);
    gl.ReadPixels(0, 0, g.tw, g.th, GL_RED, GL_FLOAT, g.stage); /* g.stage: tw * th floats */
    gl.BindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    if (gl_ok("reading the aux target back", err, sizeof err) != 0)
        return -1;
    for (size_t k = 0; k < n; k++)
        out[k] = (uint16_t)v[k];
    return 0;
}

void gpu_lfb_staging(uint32_t out[4])
{
    out[0] = g.lpitch, out[1] = g.lrows;
    out[2] = g.rowpixels, out[3] = g.rows;
}

int gpu_drawing(void)
{
    return is_open() && !g.failed && g.on;
}

int gpu_failed(void)
{
    return atomic_load_explicit(&gave_up, memory_order_relaxed);
}

const char *gpu_renderer(void)
{
    return is_open() ? g.ctx.renderer : "";
}

const char *gpu_gl_version(void)
{
    return is_open() ? g.ctx.version : "";
}

int gpu_quadlod_probe(void)
{
    static const GLenum caps[3] = {GL_SCISSOR_TEST, GL_BLEND, GL_DEPTH_TEST};
    uint8_t l0[4 * 4 * 4], l1[2 * 2 * 4], px[4 * 4 * 4];
    GLint loc[O_COUNT], was[3], vp[4];
    GLuint p, src = 0, dst = 0, fbo = 0;
    char err[256];
    int r = 0;
    if (!is_open() || g.failed || !g.bound)
        return -1;
    p = shaders_build_lodprobe(g.ctx.glsl, loc, err, sizeof err);
    if (!p)
        return -1;
    for (int i = 0; i < 3; i++) {
        gl.GetIntegerv(caps[i], &was[i]);
        gl.Disable(caps[i]);
    }
    gl.GetIntegerv(GL_VIEWPORT, vp);
    memset(l0, 0x40, sizeof l0);
    memset(l1, 0x80, sizeof l1);
    gl.GenTextures(1, &src);
    gl.GenTextures(1, &dst);
    gl.GenFramebuffers(1, &fbo);
    gl.ActiveTexture(GL_TEXTURE0);
    /* the texture cache's shape: levels 1 and 2 only, GL_TEXTURE_BASE_LEVEL 1, so the shader's
     * level 0 and 1 are relative to the base, as texel()'s ilod - u_level0 */
    gl.BindTexture(GL_TEXTURE_2D, src);
    gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
    gl.TexImage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, l0);
    gl.TexImage2D(GL_TEXTURE_2D, 2, GL_RGBA8, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, l1);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 1);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 2);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl.BindTexture(GL_TEXTURE_2D, dst);
    gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl.BindFramebuffer(GL_FRAMEBUFFER, fbo);
    gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dst, 0);
    {
        static const GLenum one[1] = {GL_COLOR_ATTACHMENT0};
        gl.DrawBuffers(1, one);
    }
    if (gl.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        r = -1;
    if (r == 0) {
        gl.Uniform2f(loc[O_SIZE], 4.0f, 4.0f);
        gl.Uniform4f(loc[O_RECT], 0.0f, 0.0f, 4.0f, 4.0f);
        gl.BindTexture(GL_TEXTURE_2D, src);
        gl.Viewport(0, 0, 4, 4);
        gl.BindVertexArray(g.vao);
        gl.DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        gl.ReadBuffer(GL_COLOR_ATTACHMENT0);
        gl.PixelStorei(GL_PACK_ALIGNMENT, 4);
        gl.PixelStorei(GL_PACK_ROW_LENGTH, 0);
        gl.ReadPixels(0, 0, 4, 4, GL_RGBA, GL_UNSIGNED_BYTE, px);
        /* per fragment, as GLSL specifies: 0x40 where (x ^ y) & 1 is 0, 0x80 elsewhere */
        for (int y = 0; y < 4; y++)
            for (int x = 0; x < 4; x++)
                if (px[(y * 4 + x) * 4] != (((x ^ y) & 1) ? 0x80 : 0x40))
                    r = 1;
    }
    gl.BindTexture(GL_TEXTURE_2D, 0);
    gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
    gl.DeleteFramebuffers(1, &fbo);
    gl.DeleteTextures(1, &src);
    gl.DeleteTextures(1, &dst);
    gl.DeleteProgram(p);
    gl.UseProgram(g.prog);
    gl.Viewport(vp[0], vp[1], vp[2], vp[3]);
    for (int i = 0; i < 3; i++)
        if (was[i])
            gl.Enable(caps[i]);
    if (gl_ok("the texelFetch LOD probe", err, sizeof err) != 0)
        return -1;
    return r;
}

void gpu_draw_paths(unsigned long out[2])
{
    out[0] = g.paths[0], out[1] = g.paths[1];
}

void gpu_upscale_stats(unsigned long out[5])
{
    texcache_up_stats(out);
}

void gpu_texture_age(uint64_t writes)
{
    texcache_age(writes);
}

void gpu_close(void)
{
    char err[256];
    if (!is_open())
        return;
    atomic_store_explicit(&opened, 0, memory_order_relaxed);
    if (gl_bind(&g.ctx, err, sizeof err) == 0) {
        texcache_close(); /* its textures, with the context current */
        drop_targets();
        for (int i = 0; i < 2; i++)
            if (g.slot[i].pbo)
                gl.DeleteBuffers(1, &g.slot[i].pbo);
        if (g.prog)
            gl.DeleteProgram(g.prog);
        if (g.vao)
            gl.DeleteVertexArrays(1, &g.vao);
        if (g.fogtex)
            gl.DeleteTextures(1, &g.fogtex);
        if (g.notex)
            gl.DeleteTextures(1, &g.notex);
        if (g.lprog)
            gl.DeleteProgram(g.lprog);
        if (g.dprog)
            gl.DeleteProgram(g.dprog);
        if (g.oprog)
            gl.DeleteProgram(g.oprog);
        if (g.out.fbo)
            gl.DeleteFramebuffers(1, &g.out.fbo);
        drop_tex(&g.out.tex);
        drop_tex(&g.lut);
    }
    gl_destroy(&g.ctx);
    free(g.stage);
    for (int i = 0; i < 3; i++)
        free(g.lst[i]);
    free(g.lsta);
    memset(&g, 0, sizeof g);
}
