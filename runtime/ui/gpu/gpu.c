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
 * the colour target under bit 9 and the aux target under bit 10; VD_CLUT is kept; VD_FRAME
 * starts the read-back; VD_TEX_WRITE goes into the texture cache's copy; VD_TRIANGLE is drawn
 * (below). LFB writes are consumed and ignored until Task 6 draws them; VD_SWAP too (the frame
 * names the displayed buffer).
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
 * unless flipped). Clipping, blending and the depth test are Task 6's; a triangle whose colour
 * write is masked off (fbzMode bit 9) writes only depth or alpha, Task 6's too, and is not
 * drawn yet.
 *
 * The read-back (design decision 4): at a VD_FRAME the displayed buffer's visible rectangle is
 * read with glReadPixels into one of two pixel buffer objects, and gpu_frame maps the other,
 * filled at the frame before, so the map finds a read the GPU finished a frame ago and the
 * render thread never waits on the GPU for it. The pixels go through that frame's clut as the
 * 8-bit pens voodoo_screen_hd builds (voodoo_screen.c's rule).
 *
 * Every GL call here runs on the thread holding the context: gpu_open and gpu_close on theirs,
 * everything else on the render thread, which binds the context at its first batch.
 */
#include "gpu.h"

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

struct target {
    GLuint tex, fbo;
};

struct slot {               /* one read-back */
    GLuint pbo;
    int pending;            /* read into pbo, not yet taken by gpu_frame */
    int blank;              /* nothing to read: the displayed buffer is no target */
    uint32_t number;
    int w, h;               /* the frame's size in samples */
    int rw, rh;             /* the part read from the target (the rest is pen 0) */
    uint32_t clut[33];
};

static struct {
    struct gl_ctx ctx;
    int opened;   /* gpu_open succeeded (main thread, before the render thread starts) */
    int bound;    /* the render thread holds the context */
    int failed;   /* the backend gave up (render thread) */
    int on;       /* a VD_RESEED for the GPU is in force */
    int scale;
    uint32_t rgb_base[3], aux_base, bufpixels, rowpixels, rows;
    struct target col[3], aux;
    int tw, th;   /* the targets' size in samples (0: none) */
    GLint max_size;
    uint32_t clut[33];
    struct slot slot[2];
    int newest;   /* the slot the last VD_FRAME read into */
    uint32_t *stage; /* tw * th upload staging, 4 bytes a sample */
    GLuint prog, vao, vbo, fogtex; /* the triangle program (shaders.c), its vertices, fog table */
    GLuint notex;   /* a complete 1 x 1 texture on unit 0 for a draw without one */
    GLint loc[U_COUNT];
    uint8_t fogtab[65][2];  /* the fog table fogtex holds */
    int fog_loaded;
} g;

/* --- failure ------------------------------------------------------------------------------ */

/* Give up on the render thread (design decision 6): one line, the accurate picture asked for,
 * every later batch ignored. */
static void fail(const char *reason)
{
    if (g.failed)
        return;
    g.failed = 1;
    g.on = 0;
    fprintf(stderr, "carnevil: GPU renderer unavailable: %s; using the accurate picture\n",
            reason);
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

static void drop_targets(void)
{
    for (int i = 0; i < 4; i++) {
        struct target *t = i < 3 ? &g.col[i] : &g.aux;
        if (t->fbo)
            gl.DeleteFramebuffers(1, &t->fbo);
        if (t->tex)
            gl.DeleteTextures(1, &t->tex);
        t->fbo = t->tex = 0;
    }
    free(g.stage);
    g.stage = NULL;
    g.tw = g.th = 0;
}

static int make_target(struct target *t, GLint ifmt, GLenum fmt, GLenum type, char *err,
                       size_t errlen)
{
    static const GLenum draw0 = GL_COLOR_ATTACHMENT0;
    GLenum status;
    gl.GenTextures(1, &t->tex);
    gl.BindTexture(GL_TEXTURE_2D, t->tex);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    gl.TexImage2D(GL_TEXTURE_2D, 0, ifmt, g.tw, g.th, 0, fmt, type, NULL);
    gl.BindTexture(GL_TEXTURE_2D, 0);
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

/* The targets for scale and the layout in g, all cleared to 0 (no work when they already have
 * that size: then only cleared if clear is set). 0, or -1 with the reason. */
static int build_targets(int scale, int clear, char *err, size_t errlen)
{
    static const GLfloat zero[4] = {0, 0, 0, 0};
    uint32_t rows = g.rowpixels ? (g.bufpixels + g.rowpixels - 1) / g.rowpixels : 0;
    int tw = (int)(g.rowpixels * (uint32_t)scale), th = (int)(rows * (uint32_t)scale);
    g.rows = rows;
    if (tw == g.tw && th == g.th && g.col[0].fbo) {
        if (!clear)
            return 0;
    } else {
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
        if (make_target(&g.aux, GL_R32F, GL_RED, GL_FLOAT, err, errlen) != 0) {
            drop_targets();
            return -1;
        }
    }
    gl.Disable(GL_SCISSOR_TEST);
    for (int i = 0; i < 4; i++) {
        gl.BindFramebuffer(GL_FRAMEBUFFER, i < 3 ? g.col[i].fbo : g.aux.fbo);
        gl.ClearBufferfv(GL_COLOR, 0, zero);
    }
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
    if (is_aux)
        gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, g.tw, g.th, GL_RED, GL_FLOAT, g.stage);
    else
        gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, g.tw, g.th, GL_BGRA,
                         GL_UNSIGNED_INT_8_8_8_8_REV, g.stage);
    gl.BindTexture(GL_TEXTURE_2D, 0);
}

static void drop_reads(void)
{
    g.slot[0].pending = g.slot[1].pending = 0;
}

/* A VD_RESEED: on at its scale with its layout and memory, or off. */
static void reseed(const struct vdraw_reseed *rs)
{
    char err[256];
    drop_reads();
    vhd_gpu_shows(0);
    g.on = 0;
    if (!rs->gpu || rs->scale < 1 || !rs->fb)
        return;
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
    memcpy(g.clut, rs->clut, sizeof g.clut);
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
    gl.Disable(GL_SCISSOR_TEST);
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

/* The program, its vertex buffer and the fog table's texture (gpu_open, context current). */
static int make_program(char *err, size_t errlen)
{
    static const uint8_t zero[65 * 2];
    static const struct {
        GLint size;
        size_t at;
    } ATTR[SH_ATTRIBS] = {{2, 0}, {4, 2}, {2, 6}, {3, 8}};
    g.prog = shaders_build(g.ctx.glsl, g.loc, err, errlen);
    if (!g.prog)
        return -1;
    gl.GenVertexArrays(1, &g.vao);
    gl.BindVertexArray(g.vao);
    gl.GenBuffers(1, &g.vbo);
    gl.BindBuffer(GL_ARRAY_BUFFER, g.vbo);
    gl.BufferData(GL_ARRAY_BUFFER, 3 * VERTEX_FLOATS * sizeof(float), NULL, GL_DYNAMIC_DRAW);
    for (GLuint a = 0; a < SH_ATTRIBS; a++) {
        gl.VertexAttribPointer(a, ATTR[a].size, GL_FLOAT, GL_FALSE, VERTEX_FLOATS * sizeof(float),
                               (const void *)(ATTR[a].at * sizeof(float)));
        gl.EnableVertexAttribArray(a);
    }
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
    return gl_ok("making the triangle program", err, errlen);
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
    GLuint tex = 0;
    int levels[2] = {0, 0}; /* the bound texture's [base, max] (none: unread, u_texon 0) */
    if (!g.on || !g.prog)
        return;
    check_layout(t->rowpixels, 1, t->aux_base);
    if (!g.on || !g.tw)
        return;
    if (!(m->fbz & 0x200u) || (i = target_of(t->rgb_base)) < 0)
        return;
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
    sendcfg = (t->tmu.trexinit1 & (1u << 18)) != 0;
    gl.ActiveTexture(GL_TEXTURE0);
    if (t->textured && !sendcfg)
        tex = texcache_get(&t->tmu, t->tmu.tex_gen, levels); /* binds, unbinds unit 0 */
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
    gl.Uniform1i(g.loc[U_TEXTURED], t->textured != 0);
    gl.Uniform1i(g.loc[U_TEXON], tex != 0);
    if (t->textured)
        tmu_uniforms(&t->tmu, levels);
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
    gl.BindFramebuffer(GL_FRAMEBUFFER, g.col[i].fbo);
    gl.Viewport(0, 0, g.tw, g.th);
    gl.BindVertexArray(g.vao);
    gl.BindBuffer(GL_ARRAY_BUFFER, g.vbo);
    gl.BufferSubData(GL_ARRAY_BUFFER, 0, sizeof vb, vb);
    gl.DrawArrays(GL_TRIANGLES, 0, 3);
    gl.BindTexture(GL_TEXTURE_2D, 0);
    gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
}

/* A retrace: the displayed buffer's visible rectangle read into the slot after the newest. */
static void frame(const struct vdraw_frame *fr)
{
    char err[256];
    struct slot *s;
    int i;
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
    s->number = fr->number;
    s->w = (int)(fr->vw * (uint32_t)g.scale);
    s->h = (int)(fr->vh * (uint32_t)g.scale);
    memcpy(s->clut, g.clut, sizeof s->clut);
    i = g.tw ? target_of(fr->shown_base) : -1;
    s->blank = i < 0;
    s->rw = s->blank ? 0 : (s->w < g.tw ? s->w : g.tw);
    s->rh = s->blank ? 0 : (s->h < g.th ? s->h : g.th);
    if (!s->blank) {
        if (!s->pbo)
            gl.GenBuffers(1, &s->pbo);
        gl.BindFramebuffer(GL_READ_FRAMEBUFFER, g.col[i].fbo);
        gl.ReadBuffer(GL_COLOR_ATTACHMENT0);
        gl.PixelStorei(GL_PACK_ALIGNMENT, 4);
        gl.PixelStorei(GL_PACK_ROW_LENGTH, 0);
        gl.BindBuffer(GL_PIXEL_PACK_BUFFER, s->pbo);
        gl.BufferData(GL_PIXEL_PACK_BUFFER, (GLsizeiptr)s->rw * s->rh * 4, NULL, GL_STREAM_READ);
        gl.ReadPixels(0, 0, s->rw, s->rh, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, NULL);
        gl.BindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        gl.BindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        gl.Flush();
        if (gl_ok("reading the frame back", err, sizeof err) != 0) {
            fail(err);
            return;
        }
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
    if (g.opened)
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
    g.opened = 1;
    g.newest = 1;
    return 0;
}

void gpu_replay(const struct vdraw_batch *b)
{
    struct vdraw_event e;
    size_t pos = 0;
    char err[256];
    if (!g.opened || g.failed)
        return;
    if (!g.bound) {
        if (gl_bind(&g.ctx, err, sizeof err) != 0) {
            fail(err);
            return;
        }
        g.bound = 1;
    }
    /* each event decoded into the local: vdraw_batch_next writes only the members it stores */
    while (!g.failed && vdraw_batch_next(b, &pos, &e)) {
        switch (e.kind) {
        case VD_RESEED: reseed(&e.u.reseed); break;
        case VD_FASTFILL: fastfill(&e.u.fill); break;
        case VD_CLUT:
            if (g.on)
                memcpy(g.clut, e.u.clut.clut, sizeof g.clut);
            break;
        case VD_FRAME: frame(&e.u.frame); break;
        case VD_TEX_WRITE:
            if (g.on) /* off: the next GPU reseed brings the whole memory */
                texcache_write(&e.u.tex);
            break;
        case VD_TRIANGLE: gpu_draw_triangle(&e.u.tri); break;
        default: break; /* LFB writes: Task 6; VD_SWAP: unused */
        }
    }
}

int gpu_frame(uint32_t *xrgb, int cap, int *w, int *h)
{
    struct slot *s;
    uint8_t r8[256], g8[256], b8[256];
    const uint32_t *px = NULL;
    char err[256];
    if (!g.opened || g.failed || !g.bound || !g.on)
        return -1;
    s = &g.slot[g.newest ^ 1]; /* the frame before the newest: one behind */
    if (!s->pending)
        return -1;
    s->pending = 0;
    *w = s->w, *h = s->h;
    if ((uint64_t)s->w * (uint64_t)s->h > (uint64_t)(cap < 0 ? 0 : cap))
        return -1;
    for (uint32_t v = 0; v < 256; v++) { /* voodoo_screen_hd's pens */
        uint32_t lo = v >> 3, f = v & 7u;
#define CH(c, sh) (((c) >> (sh)) & 0xFFu)
        r8[v] = (uint8_t)((CH(s->clut[lo], 16) * (8 - f) + CH(s->clut[lo + 1], 16) * f) >> 3);
        g8[v] = (uint8_t)((CH(s->clut[lo], 8) * (8 - f) + CH(s->clut[lo + 1], 8) * f) >> 3);
        b8[v] = (uint8_t)((CH(s->clut[lo], 0) * (8 - f) + CH(s->clut[lo + 1], 0) * f) >> 3);
#undef CH
    }
    if (!s->blank) {
        gl.BindBuffer(GL_PIXEL_PACK_BUFFER, s->pbo);
        px = gl.MapBufferRange(GL_PIXEL_PACK_BUFFER, 0, (GLsizeiptr)s->rw * s->rh * 4,
                               GL_MAP_READ_BIT);
        if (!px) {
            gl.BindBuffer(GL_PIXEL_PACK_BUFFER, 0);
            (void)gl_ok("mapping the read-back", err, sizeof err);
            fail("cannot map the frame's read-back buffer");
            return -1;
        }
    }
    for (int y = 0; y < s->h; y++) {
        uint32_t *out = xrgb + (size_t)y * (size_t)s->w;
        const uint32_t *in = px && y < s->rh ? px + (size_t)y * (size_t)s->rw : NULL;
        for (int x = 0; x < s->w; x++) {
            uint32_t c = in && x < s->rw ? in[x] : 0;
            out[x] = (uint32_t)r8[(c >> 16) & 0xFFu] << 16 | (uint32_t)g8[(c >> 8) & 0xFFu] << 8 |
                     b8[c & 0xFFu];
        }
    }
    if (px) {
        gl.UnmapBuffer(GL_PIXEL_PACK_BUFFER);
        gl.BindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    }
    return (int)s->number;
}

int gpu_texture_probe(const struct tmu_snapshot *s, int lod, uint8_t *rgba, int *w, int *h,
                      unsigned long stats[2])
{
    char err[256];
    GLuint tex;
    GLint tw = 0, th = 0;
    stats[0] = stats[1] = 0;
    if (!g.opened || g.failed || !g.bound || !g.on)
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
    if (!g.opened || g.failed || !g.bound || !g.on)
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

void gpu_texture_age(uint64_t writes)
{
    texcache_age(writes);
}

void gpu_close(void)
{
    char err[256];
    if (!g.opened)
        return;
    if (gl_bind(&g.ctx, err, sizeof err) == 0) {
        texcache_close(); /* its textures, with the context current */
        drop_targets();
        for (int i = 0; i < 2; i++)
            if (g.slot[i].pbo)
                gl.DeleteBuffers(1, &g.slot[i].pbo);
        if (g.prog)
            gl.DeleteProgram(g.prog);
        if (g.vbo)
            gl.DeleteBuffers(1, &g.vbo);
        if (g.vao)
            gl.DeleteVertexArrays(1, &g.vao);
        if (g.fogtex)
            gl.DeleteTextures(1, &g.fogtex);
        if (g.notex)
            gl.DeleteTextures(1, &g.notex);
    }
    gl_destroy(&g.ctx);
    free(g.stage);
    memset(&g, 0, sizeof g);
}
