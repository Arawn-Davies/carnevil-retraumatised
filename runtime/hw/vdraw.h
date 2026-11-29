/* vdraw.h: the draw events, the software Voodoo's drawing told in decoded form for renderers
 * that redraw it for display (the CPU ENHANCED renderer, voodoo_hd.c; later the GPU one).
 *
 * The software model stays the machine's only frame buffer and the only interpreter of the
 * card's registers. At the points where its drawing lands (voodoo_fb.c's triangle, fastfill and
 * LFB writes, voodoo_tmu.c's texture writes, the swap, the clut latch and the retrace), it
 * emits an event carrying everything that draw used, already decoded: vertices, iterated
 * starts and gradients, mode words, the TMU's state, the target buffers. A consumer reads
 * only events, never live model state, so it can run elsewhere and later than the draw.
 *
 * Emission is off until a sink is set (or the counter is on): every hook is guarded by
 * vdraw_on(), a load of one flag, so a run without a renderer pays nothing, and an event is
 * built only when someone takes it. Nothing an event does reaches the machine: the card's
 * memory, the frame dumps and the traces are the same with emission on or off.
 *
 * Machine thread only: the model emits on the machine thread and the sink is called there,
 * synchronously; an event and what it points to are valid only during the call.
 */
#ifndef VDRAW_H
#define VDRAW_H

#include <stddef.h>
#include <stdint.h>

#include "hw.h"

enum vdraw_kind {
    VD_TRIANGLE,
    VD_FASTFILL,
    VD_LFB_PIXEL,
    VD_TEX_WRITE,
    VD_SWAP,
    VD_CLUT,
    VD_FRAME,
    VD_RESEED,
    VD_KINDS
};

/* A triangle the card drew (vfb_triangle, after its own pass, and only a drawable one): the
 * vertices sorted by y as vfb_triangle sorts them (pixels), with the edge slopes it computed
 * (d12, d13, d23); vertex A in 12.4 (ax, ay); the iterated starts after the sub-pixel shift
 * and the gradients, exactly as the fill uses them (colours in MAME's sign-extended 24-bit
 * fixed form, Z raw, W in 16.32); the mode words (m); the clip rectangle and the y origin;
 * the target (the draw buffer's and the aux buffer's first pixel, VFB_NO_BUFFER for none, and
 * the row pitch); whether the colour path takes the TMU's texel; TMU0's state (tmu.tex_gen
 * the texture-memory generation the draw saw). */
struct vdraw_tri {
    float v[3][2];
    float d12, d13, d23;
    int32_t ax, ay;
    int32_t sr, sg, sb, sa, sz;
    int32_t drdx, dgdx, dbdx, dadx, dzdx;
    int32_t drdy, dgdy, dbdy, dady, dzdy;
    int64_t sw, dwdx, dwdy;
    struct pix_modes m;
    uint32_t cliplr, cliptb, yorigin;
    uint32_t rgb_base, aux_base, rowpixels;
    int textured;
    struct tmu_snapshot tmu;
};

/* A fastfill the card completed (vfb_fastfill): the rectangle [left, right) x [top, bottom)
 * after its corner sort, fbzMode, the target, the y origin, the undithered colour (color1)
 * and the depth (zaColor's low half). */
struct vdraw_fill {
    int32_t left, right, top, bottom;
    uint32_t fbz, rgb_base, aux_base, rowpixels, yorigin;
    uint8_t rgb[3];
    uint16_t za;
};

/* One LFB pixel write. A raw write is one event per buffer it lands in: has_color with the
 * undithered colour at pixel index p of the colour buffer, or has_depth with the depth at p of
 * the aux buffer. A pipeline write (pipeline 1) is the pixel as it entered the pipeline (in),
 * with the mode words and the target the card drew it with; p and the colour fields are then
 * unused. */
struct vdraw_lfb {
    uint32_t p;
    uint8_t rgb[3];
    uint16_t depth;
    uint8_t has_color, has_depth;
    int pipeline;
    struct pix_in in;
    struct pix_modes m;
    uint32_t rgb_base, aux_base, rowpixels;
};

/* A texture-memory write as placed (tmu_tex_write): four bytes at addr, and the generation it
 * made. */
struct vdraw_tex {
    uint32_t addr;
    uint8_t bytes[4];
    uint32_t tex_gen;
};

/* The buffers after a swap or a latch of the displayed buffer: the indices of the front,
 * back and shown colour buffers, and their first pixels (VFB_NO_BUFFER for none). */
struct vdraw_swap {
    int front, back, shown;
    uint32_t front_base, back_base, shown_base;
};

/* The clut as latched with the shown pens (MAME's m_clut, 33 0xAARRGGBB words). */
struct vdraw_clut {
    uint32_t clut[33];
};

/* A retrace, before the frame hook: the frame's number, whether the video timing shows
 * anything and its visible size, and the displayed buffer's first pixel and row pitch, all as
 * the output stage reads them for this frame. */
struct vdraw_frame {
    uint32_t number;
    int visible;
    uint32_t vw, vh;
    uint32_t shown_base, rowpixels;
};

/* Start again from this state (ruling R3): at the frame boundary when a renderer is switched on
 * or rescaled. A copy of the card's memory (VFB_PIXELS 16-bit pixels) with the aux buffer's
 * pixel range [aux_lo, aux_hi) (depth or alpha there, colour elsewhere); a copy of the texture
 * memory (TMU_TEX_BYTES) and its written-since-reset bitmap; the latched clut; the scale the
 * renderer is asked to draw at (0: off). */
struct vdraw_reseed {
    int scale;
    const uint16_t *fb;
    uint32_t aux_lo, aux_hi;
    const uint8_t *tex, *tex_known;
    uint32_t tex_gen;
    uint32_t clut[33];
};

struct vdraw_event {
    enum vdraw_kind kind;
    union {
        struct vdraw_tri tri;
        struct vdraw_fill fill;
        struct vdraw_lfb lfb;
        struct vdraw_tex tex;
        struct vdraw_swap swap;
        struct vdraw_clut clut;
        struct vdraw_frame frame;
        struct vdraw_reseed reseed;
    } u;
};

typedef void (*vdraw_sink_fn)(const struct vdraw_event *e, void *arg);

/* The sink every event goes to (NULL: none; emission is then off unless counting). */
void vdraw_set_sink(vdraw_sink_fn fn, void *arg);
vdraw_sink_fn vdraw_sink(void);
/* Whether anyone takes events: the hooks' guard. */
extern int vdraw_active;
static inline int vdraw_on(void)
{
    return vdraw_active;
}
void vdraw_emit(const struct vdraw_event *e);

/* The counter (CARNEVIL_VDRAW_COUNT, a diagnostic): with it on, every event emitted is counted
 * by kind, whatever the sink; vdraw_count_line writes the totals as one line. */
void vdraw_count_enable(int on);
uint64_t vdraw_count(enum vdraw_kind kind);
void vdraw_count_line(char *buf, size_t n);

#endif
