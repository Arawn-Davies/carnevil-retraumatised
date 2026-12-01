/* hw.h: the hardware GAME.EXE touches directly, behind bus_read and bus_write (bus.c): the
 * Voodoo Graphics card (voodoo.c, voodoo_video.c, voodoo_fb.c, voodoo_tmu.c) and its PCI
 * configuration (voodoo_pci.c), the gun registers (gun.c), the sound FIFO and the register at
 * 0x17F00000 (misc.c); and the DCS sound board's responder (dcs.c), which the `ioasic:`
 * sound ioctls reach.
 *
 * runtime/hw includes runtime/core's headers and never runtime/loader's (the layering rule,
 * machine.h). What a device needs of the loader comes through a function declared here: the
 * CMOS bytes the bus reads (cmos_byte, which the loader provides), and the reason a
 * sound-board request is refused (dcs_ioctl returns it, and the loader stops with the call).
 *
 * docs/analysis/hardware-usage.md is the reference: "GAME.EXE", the two "Dynamic check"
 * sections, "Measured values the runtime answers with" and "Decisions for the runtime",
 * items 1 to 4. Every value a device answers with is one that section quotes from the MAME
 * measurements; whatever they do not show stops (hw_stop) rather than being guessed.
 *
 * Addresses here are physical (bus.c folds kseg0 and kseg1 away). The devices see the
 * access size (1, 2 or 4) and, for a write, the value masked to it.
 */
#ifndef CARNEVIL_HW_H
#define CARNEVIL_HW_H

#include <stddef.h>
#include <stdint.h>

#include "recomp.h"
#include "adsp2115.h"

/* hw_reset: every device here to its power-on state (the values hardware-usage.md gives for
 * the hand-off), every counter to 0. For tests and for the start of a run, which must call
 * it before the first access (until then the state is all zero, which is not the board's);
 * machine_reset and loader_reset do not call it. */
void hw_reset(void);
/* The parts of it, one per file with state (hw_reset is in misc.c). dcs_reset: the sound
 * board as at the game's entry (dcs.c). */
void voodoo_reset(void);
void misc_reset(void);
void dcs_reset(void);

/* hw_stop: the stop of an access no device models: names the physical address, the size,
 * read or write (with the value of a write), c->pc (the pc as last stored, exact only in a
 * --trace-pc build) and why. Defined in bus.c. */
_Noreturn void hw_stop(cpu_t *c, uint32_t phys, int size, int write, uint32_t value,
                       const char *fmt, ...) __attribute__((format(printf, 6, 7)));

/* The CMOS (the loader's `cmos:` NVRAM, CMOS_SIZE bytes), which the bus reads one byte per
 * word at physical 0x16100000: cmos_byte is the byte at offset (0 to 0x7FFF; others stop).
 * Provided by the loader (runtime/loader/dev_cmos.c), which owns the CMOS. */
#define CMOS_SIZE 0x8000u
uint8_t cmos_byte(uint32_t offset);

/* --- the Voodoo Graphics card (voodoo.c, voodoo_video.c, voodoo_pci.c, voodoo_fb.c,
 * voodoo_tmu.c) ---------------------------------------------------------------------------- */

/* Physical 0x08000000 to 0x08FFFFFF: registers (offset 0 to 0x3FFFFF), the linear frame
 * buffer (0x400000 to 0x7FFFFF) and texture memory (0x800000 to 0xFFFFFF). off is the
 * offset into the 16 MB. */
#define VOODOO_PHYS 0x08000000u
#define VOODOO_SIZE 0x01000000u
#define VOODOO_LFB 0x00400000u
#define VOODOO_TEX 0x00800000u
uint32_t voodoo_read(cpu_t *c, uint32_t off, int size);
void voodoo_write(cpu_t *c, uint32_t off, int size, uint32_t value);

/* The card holding its writer (hardware-usage.md, "The Voodoo model", "Holding the writer";
 * from MAME's model): a queued write that takes the memory FIFO to its high-water mark, or
 * the PCI FIFO to its low-water mark, with fbiInit0 bit 4 set, holds the writer until the card
 * has drained below the mark (or is idle). A CPU store returns only then: virtual time passes
 * (vclock_advance) while the card runs its queue. The GT64010's DMA (runtime/loader's
 * dev_sysctrl.c) marks its writes with voodoo_dma_writer(1) and is held instead: it asks
 * voodoo_holding after each word, and while held polls the card (voodoo_poll, which brings it
 * up to the virtual time now) at voodoo_hold_check_ns, the next time the hold may end. */
void voodoo_dma_writer(int on);
int voodoo_holding(void);
uint64_t voodoo_hold_check_ns(void);
void voodoo_poll(cpu_t *c);
/* voodoo_hold_counts: holds of the CPU, the virtual time they took (ns), holds of the DMA,
 * since hw_reset; for the report. */
void voodoo_hold_counts(uint64_t *cpu, uint64_t *cpu_ns, uint64_t *dma);

/* Writes per register number (offset & 0x3FC, / 4) by the standard map, and through the
 * alternate map (address bit 21, counted by the raw number before it is renumbered);
 * texture memory writes. For the later report. */
uint32_t voodoo_reg_writes(uint32_t regnum);
uint32_t voodoo_alt_writes(uint32_t regnum);
uint64_t voodoo_tex_writes(void);

/* The card's vertical retrace, which is also the board's VBLANK interrupt (voodoo_video.c;
 * hardware-usage.md, "The Voodoo model", "Video timing and retrace"). Times are picoseconds
 * since power-on: the runtime's virtual time 0 is GAME.EXE's entry, VOODOO_ENTRY_PS after
 * power-on (measured: the entry at CPU cycle 750,535,450 at 150 MHz, tools/mame/README.md,
 * "M2 facts"). voodoo_vsync: 1 with the next retrace start after the time last processed,
 * the retrace's length and the frame period once the video timing is programmed, else 0. */
#define VOODOO_ENTRY_PS 5003569666667ull
int voodoo_vsync(uint64_t *next_ps, uint64_t *len_ps, uint64_t *period_ps);

/* The output stage (voodoo_screen.c; hardware-usage.md, "The DAC colour table and the pens",
 * from MAME's model). voodoo_screen fills the visible area of the displayed buffer as
 * 0x00RRGGBB, each RGB 565 pixel through the DAC's pen table, up to `cap` pixels, with the
 * visible width and height in *w and *h; it returns the frame's number, or -1 before the
 * video timing is programmed. voodoo_frame_dropped: whether the displayed buffer holds
 * drawing the model counted and dropped. voodoo_set_frame_hook: a function called once per
 * frame, at the card's retrace, for the frame dumps and the replay harness.
 * voodoo_frame_time_ps: the card time (ps since power-on) of the last such frame. voodoo_pen:
 * the pen a 16-bit RGB 565 value maps to (for the pen-table test). */
int voodoo_screen(uint32_t *xrgb, int cap, int *w, int *h);
int voodoo_frame_dropped(void);
void voodoo_set_frame_hook(void (*fn)(void *), void *arg);
uint64_t voodoo_frame_time_ps(void);
uint32_t voodoo_pen(uint16_t px);
/* The ENHANCED renderer (voodoo_hd.c): a display-only shadow of the card's memory at S x S
 * samples a pixel, 24-bit, undithered, drawn from the draw events (vdraw.h) on the render
 * thread. voodoo_render_request: ask, from any thread, for the renderer the window shows: gpu 0
 * the ENHANCED one at scale 2 or 4 (0: none, the card's own picture), gpu 1 the GPU backend at
 * scale 1 to 8; voodoo_hd_request(s) is voodoo_render_request(0, s). It is taken at the next
 * retrace (vhd_apply, machine thread) when the render thread runs (vdraw_consumer_start):
 * the batching sink is installed and a VD_RESEED sent down the queue. vhd_replay (render
 * thread): a batch's events into the ENHANCED renderer. voodoo_screen_hd (render thread): the
 * displayed buffer from the shadow as the last VD_FRAME described it, S times the card's frame
 * each way (cap pixels at most); -1 as voodoo_screen when nothing is visible or the shadow is
 * off. vhd_shows (machine thread): whether the ENHANCED renderer, or with the GPU backend
 * applied that backend, hands the window its frames (from the render thread), so the machine
 * thread must not hand it the card's. vhd_gpu_shows (render thread): whether the GPU backend
 * is handing the window frames now (it says 0 until its first frame, and when it fails). */
struct vdraw_batch;
void voodoo_render_request(int gpu, int scale);
void voodoo_hd_request(int scale);
int voodoo_hd_requested(void);
void vhd_replay(const struct vdraw_batch *b);
int voodoo_screen_hd(uint32_t *xrgb, int cap, int *w, int *h);
int vhd_shows(void);
void vhd_gpu_shows(int on);
void vhd_apply(void);
/* The ENHANCED renderers' texture filter (display only: the CPU one here and the GPU backend;
 * the card's own picture and everything the machine does never read it). VHD_TEX_AUTHENTIC
 * samples every texture as the card does. VHD_TEX_SMOOTH samples the textures the card
 * point-samples bilinearly instead, key-aware: the four taps each go through the combine, the
 * chroma key, the alpha mask and the alpha test, the taps those would discard give no colour,
 * and the sample is drawn where the kept taps weigh at least half (tmu_texel_taps,
 * pix_draw_hd_taps). voodoo_texfilter_set: from any thread (the window's menu, at the start
 * CARNEVIL_TEXTURE_FILTER); voodoo_texfilter: read by the render thread once a triangle. */
#define VHD_TEX_AUTHENTIC 0
#define VHD_TEX_SMOOTH 1
void voodoo_texfilter_set(int filter);
int voodoo_texfilter(void);
/* The ENHANCED renderers' texture upscale (display only, as the texture filter): 0 off, or 2
 * or 4, the factor every texture's base level is magnified by when it is cached, through
 * tex_upscale (voodoo_upscale.c), before the renderers sample it (tmu_texel_up; shaders.c).
 * voodoo_texupscale_set: from any thread (the window's menu, at the start
 * CARNEVIL_TEXTURE_UPSCALE), anything else than 2 or 4 is 0; voodoo_texupscale: read by the
 * render thread once a triangle. voodoo_backdrop_upscale_set / voodoo_backdrop_upscale: the GPU
 * backend's edge-directed magnifier for the raw LFB pixels (the backdrops and movies the game
 * writes straight into the frame buffer; the CPU renderer replicates them): VHD_BD_OFF,
 * VHD_BD_SHARP (the magnifier alone) or VHD_BD_SMOOTH (the art's 16-bit rounding noise first
 * smoothed by the dither filter's rule, and only stronger steps taken as edges);
 * voodoo_backdrop_upscale_parse: CARNEVIL_BACKDROP_UPSCALE's value as one of them (off, sharp
 * or its older name on, smooth; anything else off). */
#define VHD_BD_OFF 0
#define VHD_BD_SHARP 1
#define VHD_BD_SMOOTH 2
void voodoo_texupscale_set(int n);
int voodoo_texupscale(void);
void voodoo_backdrop_upscale_set(int mode);
int voodoo_backdrop_upscale(void);
int voodoo_backdrop_upscale_parse(const char *s);
/* Inside the model: the clut and the pens (voodoo_screen.c). vscr_reset: the power-on clut.
 * vscr_clut_write: a clutData write. vscr_vblank: the card's retrace, at card time `at`.
 * vscr_shown_clut: the clut as last latched with the shown pens (for a VD_RESEED). */
void vscr_reset(void);
void vscr_clut_write(uint32_t data);
void vscr_vblank(uint64_t at);
void vscr_shown_clut(uint32_t clut[33]);

/* --- inside the Voodoo model (voodoo*.c) ------------------------------------------------- */

#define NREGS_VOODOO 256
/* The FBI's copy of register n, as last executed. */
uint32_t voodoo_reg(uint32_t n);
/* The FBI's iterated W (start and d/dX, d/dY) as MAME keeps it: 16.32, set by the fixed W
 * registers (startW, dWdX, dWdY) or their float twins (fstartW, fdWdX, fdWdY). The triangle
 * set-up (voodoo_fb.c) needs the real per-pixel W for depth and fog, which a float-only write
 * leaves out of the fixed registers. */
void voodoo_fbi_w(int64_t *startw, int64_t *dwdx, int64_t *dwdy);

/* The virtual time (ns) at or after a card time (ps since power-on). */
static inline uint64_t voodoo_ps_to_ns(uint64_t ps)
{
    return ps <= VOODOO_ENTRY_PS ? 0 : (ps - VOODOO_ENTRY_PS + 999u) / 1000u;
}

/* The video registers (register numbers), which voodoo.c executes through vvid_timing. */
#define VREG_BACKPORCH 0x82u
#define VREG_VIDEODIM 0x83u
#define VREG_HSYNC 0x88u
#define VREG_VSYNC 0x89u

/* The video timing, the retrace and the swaps (voodoo_video.c), for voodoo.c. vvid_reset:
 * MAME's default screen, no retrace, no swap. vvid_timing: a video register (n, value)
 * executed at card time now. vvid_in_retrace: the card's retrace at now. vvid_armed and
 * vvid_retrace_next: whether the video timing is programmed, and the next retrace start.
 * vvid_vblank_start: that retrace start reached: the next one a frame on, and 1 when a
 * waiting swap's interval has passed (the caller then swaps). vvid_swap_queued and
 * vvid_swaps_pending: a swapbufferCMD write, and those not yet done. vvid_swapbuffer: its
 * execution, which leaves the swap waiting and returns its interval. vvid_swap_waiting: one
 * is waiting. vvid_swap: the buffers rotate and the waiting swap is done. */
void vvid_reset(void);
void vvid_timing(cpu_t *c, uint64_t now, uint32_t n, uint32_t value);
int vvid_in_retrace(uint64_t now);
int vvid_armed(void);
uint64_t vvid_retrace_next(void);
int vvid_vblank_start(void);
void vvid_swap_queued(void);
uint32_t vvid_swaps_pending(void);
uint32_t vvid_swapbuffer(uint32_t value);
int vvid_swap_waiting(void);
void vvid_swap(void);
/* vvid_visible: the visible width and height once the video timing is programmed (0 before,
 * leaving *w and *h untouched). vvid_frame_number: the card's frame number, as MAME counts
 * the screen's frames from power-on (approximate before the first swap). */
int vvid_visible(uint32_t *w, uint32_t *h);
uint32_t vvid_frame_number(void);

/* The PCI configuration (voodoo_pci.c), for voodoo.c: vpci_reset, every word 0 and BAR0 not
 * mapped; vpci_init_enable, the initEnable word (byte offset 0x40) as last written. */
void vpci_reset(void);
uint32_t vpci_init_enable(void);

/* Why a triangle (or an LFB write) was dropped: the first pipeline feature its modes enable
 * that the model does not implement (vfb_capability, tmu_capability). */
enum {
    DROP_SUBPIXEL,
    DROP_GOURAUD,
    DROP_COLOR_COMBINE,
    DROP_CHROMA,
    DROP_STIPPLE,
    DROP_DEPTH,
    DROP_ALPHA_MASK,
    DROP_AUX_WRITE,
    DROP_ALPHA_TEST,
    DROP_ALPHA_BLEND,
    DROP_FOG,
    DROP_TMUS_DISABLED,
    DROP_TMU_OFF,
    DROP_PERSPECTIVE,
    DROP_TRILINEAR,
    DROP_MIPMAP,
    DROP_BILINEAR,
    DROP_TEX_FORMAT,
    DROP_TEX_COMBINE,
    DROP_LFB_MODE,
    DROP_NO_BUFFER,
    DROP_COUNT
};
#define VFB_DRAWABLE (-1)

/* The frame buffer (voodoo_fb.c). vfb_layout: recompute_video_memory from fbiInit1 and 2.
 * vfb_lfb_read: 0 with the value, or -1 with the reason the caller stops on (a pixel the
 * model cannot answer for). vfb_lfb_write, vfb_fastfill and vfb_triangle return NULL, or set
 * *why, for an access MAME's model leaves undefined (outside the memory); vfb_fastfill and
 * vfb_triangle return the card's clocks for the command. vfb_capability: VFB_DRAWABLE or the
 * DROP_ reason for the current mode registers. vfb_dropped: triangles (and, for
 * DROP_LFB_MODE, LFB writes) dropped for a reason; a dropped draw flags its buffer, and an
 * LFB read of a flagged buffer gives -1. */
void vfb_reset(void);
void vfb_layout(uint32_t fbiinit1, uint32_t fbiinit2);
int vfb_lfb_read(uint32_t off, int size, uint32_t *value, const char **why);
const char *vfb_lfb_write(uint32_t off, int size, uint32_t value);
uint32_t vfb_fastfill(const char **why);
uint32_t vfb_triangle(const char **why);
int vfb_capability(void);
void vfb_swap(void);
int vfb_front(void);
/* Latch the displayed buffer to the current front at a frame boundary, before that retrace's
 * swap, so a swap is first shown on the next frame (as on the card). */
void vfb_latch_shown(void);
uint32_t vfb_dropped(int reason);
const char *vfb_drop_name(int reason);
/* vfb_front_pixels: the displayed (front) buffer's pixels, with the row pitch in *rowpixels
 * and the pixels from its base to the end of the memory in *npix; NULL (and *npix 0) before a
 * layout gives it a base. vfb_front_dropped: whether the front buffer holds dropped drawing. */
const uint16_t *vfb_front_pixels(uint32_t *rowpixels, uint32_t *npix);
/* vfb_front_base: the displayed buffer's first pixel index (VFB_NO_BUFFER for none) and the
 * row pitch; vfb_aux_range: the aux buffer's pixel indices [lo, hi), empty when there is none
 * (for the draw events' VD_FRAME and VD_RESEED, vdraw.h). */
uint32_t vfb_front_base(uint32_t *rowpixels);
void vfb_aux_range(uint32_t *lo, uint32_t *hi);
/* vfb_buffers: the layout as it stands, for a VD_RESEED: the colour buffers' first pixels
 * (VFB_NO_BUFFER for none), a buffer's size in pixels and the row pitch. */
void vfb_buffers(uint32_t rgb_base[3], uint32_t *bufpixels, uint32_t *rowpixels);
int vfb_front_dropped(void);
/* Pure helpers of the triangle fill, shared with the shadow renderer (voodoo_hd.c), which
 * redraws a triangle from its event by the same rules: poly.h's round_coordinate and
 * clamped_argb of one iterated colour component. */
int32_t vfb_round_coord(float v);
int32_t vfb_iter_clamp(int32_t iter, uint32_t fbzcp);

/* The frame-buffer memory for the pixel pipeline (voodoo_pix.c): VFB_PIXELS is the 2 MB in
 * 16-bit pixels, VFB_NO_BUFFER a buffer base that is not mapped. vfb_peek reads pixel p;
 * vfb_poke writes it and marks it a known (modelled) write. vfb_dither is the card's dither of
 * an 8-bit RGB colour at (x, y) under fbzMode (shared with fastfill and LFB writes). */
#define VFB_PIXELS (1u << 20)
#define VFB_NO_BUFFER 0xFFFFFFFFu
uint16_t vfb_peek(uint32_t p);
void vfb_poke(uint32_t p, uint16_t v);
uint16_t vfb_dither(uint32_t fbzmode, int64_t x, int64_t y, const uint8_t rgb[3]);

/* The per-pixel pipeline (voodoo_pix.c; docs/analysis/hardware-usage.md, "The Voodoo model",
 * "The pixel pipeline", from MAME's model: voodoo_render.cpp's rasterizer, combine_color,
 * depth_test, alpha_test, chroma_key_test, apply_fogging, alpha_blend, write_pixel). Internal
 * to runtime/hw. pix_in is one pixel's iterated inputs, prepared by vfb_triangle: its position
 * (x, and y the screen row already flipped about the y origin by the caller), the clamped
 * iterated colour (r, g, b, a in 0 to 255: clamped_argb's result), the raw iterated Z and W
 * (for the depth value, the Z/W colour-combine locals and W-mode fog), and the TMU's texel
 * (r, g, b, a) when has_texel. pix_draw runs the pixel through stipple, the depth value and
 * test, the colour and alpha combine of fbzColorPath (with chroma key and the alpha mask
 * inside it, where the card applies them), the alpha test, fog, alpha blending, dither and the
 * RGB, depth and alpha writes with their masks; it returns 1 if it reached the writes, 0 if a
 * test discarded the pixel. pix_target sets the draw target once per triangle: the colour and
 * aux buffers' base pixel offsets and the row pitch (VFB_NO_BUFFER for no aux). pix_scanline
 * reseeds the per-scanline rotating stipple from the register, once per scanline. pix_stop is
 * the reason the last pixel's write fell outside the memory (NULL if none), on which the
 * caller stops. */
struct pix_in {
    int x, y;
    int32_t r, g, b, a;
    int32_t z;
    int64_t w;
    uint8_t texel[4];
    int has_texel;
};
void pix_target(uint32_t rgb_base, uint32_t aux_base, uint32_t rowpixels);
void pix_scanline(void);
int pix_draw(const struct pix_in *in);
const char *pix_stop(void);
/* The mode words the pipeline reads for a pixel, as a draw event carries them (vdraw.h), so a
 * consumer runs the pipeline on a draw's own state rather than on the live registers:
 * fbzMode, fbzColorPath, alphaMode, fogMode, zaColor, color0, color1, chromaKey, fogColor,
 * stipple and the fog table, entry e as {blend, delta} (fogTable register e / 2, its high
 * half for an odd e). The table has a 65th entry because the W pseudo-float reaches 0x10000
 * (compute_wfloat), whose entry 64 the card's draw reads from the register after the table. */
struct pix_modes {
    uint32_t fbz, cp, alpha, fog, zacolor, color0, color1, chromakey, fogcolor, stipple;
    uint8_t fogtable[65][2];
};
/* pix_modes_live: the mode words as the registers hold them now (machine thread). */
void pix_modes_live(struct pix_modes *m);
/* pix_draw_hd: a pixel through the pipeline in the shadow renderer's mode (voodoo_hd.c), on
 * modes m and the target (rgb_base, aux_base, rowpixels) instead of the live state: sample
 * `sub` of pixel (in->x, in->y) in `mem` (n samples a pixel, pixel p's sample k at p * n + k),
 * reading and writing its 24-bit colour and 16-bit depth, with no dither, no stop and the
 * stipple's pattern form only. It touches no state of the card's own draw, so it may run on
 * another thread than the machine's. */
struct pix_hd {
    const struct pix_modes *m;
    uint32_t rgb_base, aux_base, rowpixels;
    uint32_t *mem;
    uint32_t n;
};
int pix_draw_hd(const struct pix_hd *t, const struct pix_in *in, int sub);
/* The four bilinear taps of a sample the smooth texture filter takes (tmu_texel_taps): n is 0
 * when there are none (the texel is the one returned, as tmu_texel_hd's), else 4, c[i] tap i's
 * [r, g, b, a] after the texture combine (taps (s, t), (s + 1, t), (s, t + 1), (s + 1, t + 1))
 * and w[i] its weight, the card's 4-bit bilinear fractions per axis, so the four sum to 256. */
struct tmu_taps {
    int n;
    uint8_t c[4][4];
    uint16_t w[4];
};
/* pix_draw_hd_taps: pix_draw_hd with the texel given as taps (taps NULL or taps->n 0: the
 * texel in in->texel, pix_draw_hd's draw). With taps, the combine, the chroma key, the alpha
 * mask and the alpha test run on each tap; a tap any of them discards is left out; the sample
 * is discarded when the taps kept weigh under 128 of the 256, and otherwise its colour is the
 * kept taps' combined colours averaged by weight (the RGB also by alpha when the blend's source
 * factor is the source alpha or saturate: premultiplied), the alpha by weight, and the pipeline
 * goes on to fog, the blend and the writes as for any pixel. */
int pix_draw_hd_taps(const struct pix_hd *t, const struct pix_in *in, int sub,
                     const struct tmu_taps *taps);
/* vfb_pix_setup points the pipeline at the current draw buffer (voodoo_fb.c), for a test that
 * drives pix_draw directly (tests/harness/hw_driver.c). */
void vfb_pix_setup(void);

/* The feature census (voodoo_fb.c; docs/analysis/frame-capture.md, "The feature census"):
 * off unless vfb_census_enable(1), and then it only counts, so the model draws and drops
 * exactly as without it. Each draw (a triangle, a fastfill, an LFB write) gets the mask of
 * every feature its modes need that the model does not implement, not only the first: bits
 * 1 << DROP_* for triangles (DROP_NO_BUFFER alone for draw buffer 2 or 3), and for LFB writes
 * the CENSUS_LFB_* bits (and, with the pixel pipeline enabled, the pipeline's DROP_* bits from
 * chroma key to fog). A mask of 0 is drawable today. vfb_census_take: the counts of the
 * draws since the last call (one frame's), cleared; vfb_census_total: draws, and of them the
 * drawable ones; vfb_census_reason: draws needing a feature; vfb_census_combo and
 * vfb_census_mode: the i-th distinct mask, or mode register value (reg as a register number;
 * textureMode, tLOD and tDetail TMU0's), with its draws, 0 past the last;
 * vfb_census_errors: triangles whose first failing feature in pipeline order is not
 * vfb_capability's, and draws a full table could not hold (expected 0). */
enum {
    CENSUS_LFB_FORMAT = DROP_COUNT, /* a write format other than 0 (RGB 565) and 15 (depth) */
    CENSUS_LFB_PIPELINE,            /* lfbMode bit 8, the pixel pipeline */
    CENSUS_LFB_LANES,               /* lfbMode bits 9 and 10, an RGBA lane order other than 0 */
    CENSUS_LFB_WORD_SWAP,           /* lfbMode bit 11 */
    CENSUS_LFB_BYTE_SWAP,           /* lfbMode bit 12 */
    CENSUS_BITS
};
enum { CENSUS_TRIANGLE, CENSUS_FASTFILL, CENSUS_LFB, CENSUS_KINDS };
struct vfb_census_frame {
    uint64_t draws[CENSUS_KINDS], drawable[CENSUS_KINDS];
    uint32_t mask[CENSUS_KINDS]; /* the union of the frame's draws' masks */
};
void vfb_census_enable(int on);
const char *vfb_census_name(int bit);
int vfb_census_bit(int i); /* the i-th feature in pipeline order, -1 past the last */
void vfb_census_take(struct vfb_census_frame *fr);
uint64_t vfb_census_total(int kind, int drawable);
uint64_t vfb_census_reason(int kind, int bit);
int vfb_census_combo(int kind, int i, uint32_t *mask, uint64_t *n);
int vfb_census_mode(int i, int *kind, uint32_t *reg, uint32_t *value, uint64_t *n);
uint64_t vfb_census_errors(void);

/* The texture unit (voodoo_tmu.c). tmu_reg_write: TMU0's copy of a register (the S, T and W
 * registers in MAME's internal formats). tmu_tex_write: a texture-memory word, NULL or the
 * reason it cannot be placed. tmu_capability: as vfb_capability, for the texture path;
 * tmu_census: every such feature as bits (the census, above) and textureMode, tLOD, tDetail.
 * tmu_iter_start, tmu_iter_step and tmu_texel: S, T and W at a pixel dx, dy from vertex A,
 * and its texel; tmu_texel returns -1 for a texel never written since reset. */
struct tmu_iter {
    /* S and T, W and their d/dX steps as doubles: MAME computes each scanline's start in 64-bit
     * fixed point, casts it to double, and then accumulates the X step in double across the
     * scanline (voodoo_render.cpp's rasterizer), so the model does the same. */
    double s, t, w, ds, dt, dw;
    int32_t lodbase; /* the triangle's base LOD, from the S/T gradients (compute_lodbase) */
};
void tmu_reset(void);
void tmu_reg_write(uint32_t n, uint32_t value);
const char *tmu_tex_write(uint32_t off, uint32_t value);
int tmu_config_send(void);
int tmu_capability(void);
uint32_t tmu_census(uint32_t modes[3]);
void tmu_iter_start(struct tmu_iter *it, int32_t dx, int32_t dy);
void tmu_iter_step(struct tmu_iter *it);
/* TMU0's state as a draw saw it, for a draw event (vdraw.h): the registers the texel path
 * reads (textureMode, tLOD, tDetail, the four texBaseAddr, trexInit1, the 24 nccTable words),
 * S, T and W with their gradients and this triangle's sub-pixel shift (MAME's internal
 * formats), the two palettes, and tex_gen, the texture-memory generation (tmu_tex_generation)
 * the draw saw. The texel functions below take one, so a consumer samples a draw's own state. */
struct tmu_snapshot {
    uint32_t texmode, tlod, tdetail, texbase[4], trexinit1, ncc[24];
    int64_t starts, startt, startw, dsdx, dtdx, dwdx, dsdy, dtdy, dwdy;
    int64_t subs, subt, subw;
    uint32_t palette[2][256];
    uint32_t tex_gen;
};
/* The texture memory's size, and the memory with its written-since-reset bitmap (one bit a
 * byte), for a VD_RESEED's copy. tmu_tex_generation: bumped by every texture-memory write. */
#define TMU_TEX_BYTES (4u << 20)
const uint8_t *tmu_memory(const uint8_t **known);
uint32_t tmu_tex_generation(void);
void tmu_snapshot(struct tmu_snapshot *out);
/* tmu_iter_start_hd: S, T and W of snapshot s at a fractional offset dx, dy (pixels) from
 * vertex A, stepping 1/scale pixel a sample, with the base LOD log2(scale) finer (the shadow
 * renderer). tmu_texel_hd: tmu_texel on snapshot s and texture memory mem/known (a consumer's
 * copy); it touches no live state. */
void tmu_iter_start_hd(struct tmu_iter *it, const struct tmu_snapshot *s, double dx, double dy,
                       int scale);
int tmu_texel_hd(const struct tmu_snapshot *s, const uint8_t *mem, const uint8_t *known,
                 const struct tmu_iter *it, uint8_t rgba[4], int32_t x, int32_t y);
/* tmu_texel_taps: tmu_texel_hd for the smooth texture filter (VHD_TEX_SMOOTH). Where the card
 * would point-sample (its min or mag filter off for the LOD), the sample is fetched bilinearly
 * instead, by the card's own bilinear addressing, clamp and wrap, and returned as its four
 * taps in *taps, each through the texture combine (rgba then holds the nearest tap, the texel
 * the card would have point-sampled); a texel the card filters itself, or the configuration
 * word, is tmu_texel_hd's, with taps->n 0. -1 when the texel the card would sample (the
 * nearest tap) was never written since reset; the other taps are read as the memory holds
 * them, as the GPU's cached levels hold them. */
int tmu_texel_taps(const struct tmu_snapshot *s, const uint8_t *mem, const uint8_t *known,
                   const struct tmu_iter *it, uint8_t rgba[4], int32_t x, int32_t y,
                   struct tmu_taps *taps);
/* tmu_decode_level: mip level `lod` (0 to 8) of the texture snapshot s describes, from the
 * texture memory tex and its written-since-reset bitmap known (a consumer's copy, ruling R11;
 * no live state is read, so any thread may call it on its own copy), as [r, g, b, a] bytes row
 * by row into rgba (room for 256 x 256 texels), with its size in *w and *h, and (range not
 * NULL) the bytes its texels are read from: range[0] the first (an offset into the 4 MB) and
 * range[1] their count, the range wrapping past the end of the memory. The texture combine is
 * not applied (it is per pixel). Returns the number of texels holding a byte never written since
 * reset (decoded from whatever the memory holds), or -1 for a lod past 8 or a TMU sending its
 * configuration word instead of texels. */
int tmu_decode_level(const struct tmu_snapshot *s, const uint8_t *tex, const uint8_t *known,
                     int lod, uint8_t *rgba, int *w, int *h, uint32_t range[2]);
/* The texture upscale (voodoo_upscale.c; display only).
 *
 * struct tex_up_keying: what a draw discards of a texture, as the upscaler must keep it: the
 * chroma key's colour (0x00RRGGBB) when the draw keys the texture's colour (fbzMode bit 1, the
 * colour combine's RGB select the texture), the alpha mask when it masks the texture's alpha
 * (bit 13, the alpha select the texture), the alpha test's function and reference when it
 * tests the texture's alpha (alphaMode bit 0, the alpha select the texture: a texel it fails
 * is keyed as well), and the texture's clamp per axis (textureMode bits 6
 * and 7: the neighbourhood clamps there, else wraps). tex_up_keying_of: a draw's, from its TMU
 * snapshot and modes (m NULL: nothing keyed). Plain words, so it compares and hashes whole.
 *
 * tex_upscale: the w x h [r, g, b, a] image src (1 to 256 each way) magnified n times (2 or 4)
 * into dst ((w n) x (h n)) by the edge-directed rules at the top of voodoo_upscale.c (modelled
 * on xBR level 2): a texel with no edge through a corner is copied whole, an edge's line takes
 * the area past it from the neighbour, alpha-premultiplied; a keyed texel (k) never mixes with
 * an unkeyed one. 0, or -1 for a bad size or factor, or no memory.
 *
 * struct tmu_up: an upscaled texture as the sampler reads it: Voodoo LOD `lod` (the texture's
 * base level, tex_up_base_level), w x h, held at 2^k times (lvl[0]) and, for k 2, also at 2
 * times (lvl[1]); lvl[j] is (w << (k - j)) x (h << (k - j)) texels of [r, g, b, a].
 * tex_up_levels: lvl[0..k-1] of a decoded base level, n 2 (k 1) or 4 (k 2); tex_up_bytes their
 * size.
 *
 * tmu_texel_up: tmu_texel_taps with an upscaled texture (up NULL: tmu_texel_taps). Where the
 * texel's level is the upscaled one and the sample magnifies it (the unclamped LOD below the
 * level), the fetch reads the upscaled level of the largest factor 2^e (e up to k) that keeps
 * the magnified texture at least one texel a sample, as the card's own level choice does
 * (e = floor(magnification) + 1); the coordinates are the card's, times 2^e, through the card's
 * own point, bilinear and smooth-filter paths, clamp and wrap. Elsewhere the card's own texel.
 *
 * The CPU renderer's cache of upscaled textures (vup_*; one owner thread): vup_new, vup_free;
 * vup_clear drops every entry (a reseed); vup_write: a texture write of four bytes at addr
 * into the memory the caller samples (entries reading it are rebuilt at their next get);
 * vup_get: the upscaled texture for a draw (snapshot s, modes m) at factor n from the memory
 * tex/known, built if needed, NULL when it cannot be (a texel of its base level never written,
 * no memory, or the TMU sending its configuration word); valid until the next vup_get.
 * At most 64 entries and 96 MB of upscaled texels, the least recently used dropped first.
 * vup_builds: the builds so far. */
struct tex_up_keying {
    uint32_t chroma, key, amask, atest, afunc, aref, clamp_s, clamp_t;
};
void tex_up_keying_of(const struct tmu_snapshot *s, const struct pix_modes *m,
                      struct tex_up_keying *k);
int tex_upscale(const uint8_t *src, int w, int h, int n, const struct tex_up_keying *k,
                uint8_t *dst);
int tex_up_base_level(const struct tmu_snapshot *s);
struct tmu_up {
    int k, lod, w, h;
    const uint8_t *lvl[2];
};
int tex_up_levels(const struct tmu_snapshot *s, const struct pix_modes *m, const uint8_t *base,
                  int w, int h, int n, uint8_t *out[2]);
size_t tex_up_bytes(int w, int h, int n);
int tmu_texel_up(const struct tmu_snapshot *s, const uint8_t *mem, const uint8_t *known,
                 const struct tmu_iter *it, uint8_t rgba[4], int32_t x, int32_t y,
                 struct tmu_taps *taps, const struct tmu_up *up);
struct vup_cache;
struct vup_cache *vup_new(void);
void vup_free(struct vup_cache *c);
void vup_clear(struct vup_cache *c);
void vup_write(struct vup_cache *c, uint32_t addr);
const struct tmu_up *vup_get(struct vup_cache *c, const struct tmu_snapshot *s,
                             const struct pix_modes *m, int n, const uint8_t *tex,
                             const uint8_t *known);
unsigned long vup_builds(const struct vup_cache *c);
/* The sub-pixel adjustment (fbzColorPath bit 26) applied to the TMU's S, T and W starts, for
 * vfb_triangle; dxs and dys are 8 - (Ax & 15) and 8 - (Ay & 15). */
void tmu_subpixel(int32_t dxs, int32_t dys);
/* x and y are the pixel's screen column and frame-buffer row, for the per-pixel LOD dither
 * (textureMode bit 4). */
int tmu_texel(const struct tmu_iter *it, uint8_t rgba[4], int32_t x, int32_t y);
/* A test hook (tests/harness/hw_driver.c): the perspective-corrected S and T (24.8), the LOD
 * and the integer LOD at a pixel, without the fetch. out is {s, t, lod, ilod}; x and y feed the
 * LOD dither. */
void tmu_probe(const struct tmu_iter *it, int32_t out[4], int32_t x, int32_t y);
/* MAME's float_to_int64: a raw IEEE single to fixed point with `bits` fraction bits. */
int64_t voodoo_float_fixed(uint32_t data, int bits);

/* The card's PCI configuration space (voodoo_pci.c): device VOODOO_PCI_DEV (measured), word
 * = register number (byte offset / 4, 0 to 63). voodoo_cfg_read returns 0 with the word in
 * *out, or -1 with the reason in *why when the word's value is not one MAME showed;
 * voodoo_cfg_write returns 0 having stored the value of one of the words the game wrote in
 * MAME, or -1 with the reason for any other word, BAR0 included. The loader's PCI slots
 * (runtime/loader/slots.c) turn a -1 into their stop. voodoo_cfg_map_bar0: BAR0 = base, as
 * slot 0x110 maps the card (the only BAR0 write the game makes). */
#define VOODOO_PCI_DEV 8u
int voodoo_cfg_read(uint32_t word, uint32_t *out, const char **why);
int voodoo_cfg_write(uint32_t word, uint32_t value, const char **why);
void voodoo_cfg_map_bar0(uint32_t base);

/* --- the gun (gun.c) --------------------------------------------------------------------- */

#define GUN_PHYS 0x16800000u
#define GUN_SIZE 0x20u
uint32_t gun_read(cpu_t *c, uint32_t off, int size);
void gun_write(cpu_t *c, uint32_t off, int size, uint32_t value);
/* SPIKE (mouse light-gun, out-of-milestone): the UI thread injects a P1 aim in GAME SCREEN
 * coordinates (screen_x 1..400, screen_y 1..256); the machine thread reads it in gun_read through
 * an atomic (no data race). The screen position is turned into the raw 12-bit X / 10-bit Y the
 * gun ADC reports, under the known linear calibration carnevil.c injects into the game's calib
 * constants each frame (GUN_CAL_SCL_X/Y): the game then recovers exactly screen_x/screen_y, so the
 * crosshair tracks the mouse. onscreen 0 forces an off-screen aim (clears the 0x40 on-screen bit =
 * reload); trigger 1 = firing (X-high bit 0x10). Never called in a headless run (stays no-input).
 *
 * The raw span is wider than the screen (X 12-bit, Y 10-bit), so the scale is the raw units per
 * screen pixel: X*10 fits 400*10<4096, Y*4 fits 256*4<1024. carnevil.c injects matching floats. */
#define GUN_CAL_SCL_X 10
#define GUN_CAL_SCL_Y 4
void gun_set_aim(int screen_x, int screen_y, int onscreen, int trigger);
/* machine thread, once per frame: take the UI's latest aim as the live one; returns it packed */
uint32_t gun_latch(void);
/* machine thread: set the live aim directly (an input replay) */
void gun_set_live(uint32_t packed);

/* --- the sound FIFO and 0x17F00000 (misc.c) --------------------------------------------- */

#define SNDFIFO_PHYS 0x13000000u
#define ARST_PHYS 0x17F00000u
void sndfifo_write(cpu_t *c, int size, uint32_t value);
uint64_t sndfifo_writes(void);
uint32_t arst_read(cpu_t *c, int size);
void arst_write(cpu_t *c, int size, uint32_t value);

/* --- the DCS sound board's responder and the IOASIC's sound state (dcs.c) ------------ */

/* docs/analysis/dcs-handshake.md is the reference. The `ioasic:` sound commands
 * (runtime/loader/dev_ioasic.c) reach it through dcs_ioctl, the sound FIFO's words through
 * sndfifo_write, which calls dcs_fifo_write.
 *
 * dcs_ioctl: the sound-board commands 0x6906 to 0x690A and 0x6911 (loader-services.md section
 * 3), with the guest state of the call. It returns 0 for a command done, 1 for a read whose
 * word (*out) the caller stores through arg, or -1 with the reason in *why for a request the
 * model refuses (one whose answer was never measured, or one the game was never seen to
 * make), on which the caller stops; the model returns from the point of refusal, so it does
 * nothing more than it did when it stopped there itself. The reason stays valid until the
 * next call.
 *
 * dcs_intstat: IOASIC INTSTAT (bus word 7) now. dcs_irq_update:
 * IP3 to the level INTSTAT and INTCTL (machine_t's) give, with vclock_reload(c) when it rises
 * (c is NULL from a clock event). For reports and tests: dcs_queued, the board's words not
 * yet acknowledged; dcs_data_words, the words taken as block data since dcs_reset;
 * dcs_ip3_raises, how often the model raised IP3 since then. */
int dcs_ioctl(cpu_t *c, uint32_t cmd, uint32_t arg, uint32_t *out, const char **why);
void dcs_fifo_write(cpu_t *c, uint32_t value);
uint32_t dcs_intstat(cpu_t *c);
void dcs_irq_update(cpu_t *c);
int dcs_queued(void);
uint64_t dcs_data_words(void);
uint32_t dcs_ip3_raises(void);

/* --- the live clocked board (dcs.c, M5 Task 9) --------------------------------------------
 *
 * With a `--sound-rom`, carnevil.c calls dcs_activate after dcs_load_bootrom: the live DCS ioctl
 * path (dcs_ioctl) switches from the stub to the real dcs_host_* responder, and the board is
 * clocked from the virtual clock on the machine thread -- advanced to instr = floor(now_ns *
 * 16e6/1e9) each host sound access and on a 1 ms clock event, so SPORT1 streams into the PCM ring.
 * Without a `--sound-rom` the board stays inactive and the stub serves the run (trace-neutral).
 *
 * dcs_activate: mark the just-booted board clocked in and start the periodic catch-up event.
 * dcs_active: whether the live board is clocked in. dcs_clock_advance_ns: advance the board to a
 * virtual time directly (the clock event and the harness/determinism test). dcs_instr_done: the
 * DSP instruction counter (a pure function of virtual time), for the determinism test. */
void     dcs_activate(void);
int      dcs_active(void);
void     dcs_clock_advance_ns(uint64_t now_ns);
uint64_t dcs_instr_done(void);

/* --- the REAL host-latch responder (dcs.c, M5 Task 7) --------------------------------------
 *
 * The DSP+SDRC-driven host interface, adapted from MAME's dcs.cpp "DCS COMMUNICATIONS" and
 * "DATA TRANSFER HLE" sections, operating on the SAME booted board (dcs_core + the SDRC map +
 * the 2 MB DRAM). SOUNDOUT goes into the DSP input latch and raises its IRQ2; the HLE download
 * protocol computes the 0x001A/0x55D0/0x55D1 block checksums host-side; the booted DSP posts
 * 0x000A/0x000C/0x0223 through the output latch (DM 0x0400-0x0402, wired into the SDRC data
 * map). SOUNDSTAT, INTSTAT and the sound FIFO status DERIVE from the real latch + FIFO, and the
 * FIFO DRAINS as the board consumes it.
 *
 * TRACE-NEUTRAL (ruling R1-refined): these are NEW entry points reached ONLY through
 * tests/harness/dcs_driver.c. The live `carnevil --disk` path (dev_ioasic.c -> dcs_ioctl) still
 * runs the synthesised stub above, so the 150 s trace is unchanged until Task 9 switches it.
 *
 * dcs_host_soundctl: SOUNDCTL (bit 0 to the board's reset_w; bit 2 clear empties the sound FIFO,
 * the IOASIC's fifo_reset_w); takes any value and returns NULL. dcs_host_data_w: SOUNDOUT. dcs_host_data_r: SOUNDIN.
 * dcs_host_ack: the SOUNDIN acknowledge (0x6911). dcs_host_soundstat / dcs_host_intstat: the
 * derived status words. dcs_host_fifo_write / dcs_host_fifo_read / dcs_host_fifo_fill: the
 * drainable sound FIFO. dcs_host_irq2: the ADSP IRQ2 line state. The latch is reset by
 * dcs_mem_reset and by a SOUNDCTL reset-release. */
const char *dcs_host_soundctl(uint16_t v);
void        dcs_host_data_w(uint16_t w);
uint16_t    dcs_host_data_r(void);
void        dcs_host_ack(void);
uint16_t    dcs_host_soundstat(void);
uint16_t    dcs_host_intstat(void);
void        dcs_host_fifo_write(uint16_t data);
uint16_t    dcs_host_fifo_read(void);
uint32_t    dcs_host_fifo_fill(void);
int         dcs_host_irq2(void);

/* --- the SPORT1 -> ring buffer -> audio_push output path (dcs.c, M5 Task 8) -----------------
 *
 * The ADSP-2115 core (Task 3) invokes the board's SPORT transmit callback with one word per
 * SPORT1 TX write; the board pairs the stream's consecutive words into interleaved stereo S16
 * frames and pushes each into a lock-free single-producer/single-consumer ring. The window frame
 * tick (carnevil.c, --window) drains the ring to audio_push; headless the ring stays empty (the
 * board is not clocked into the live run until Task 9), so the 150 s trace is unchanged.
 *
 * dcs_pcm_drain: pop up to max_frames interleaved stereo frames into out (2*n int16), returning n;
 * lock-free, never blocking, 0 on an empty ring. Called on the consumer (UI) thread.
 * dcs_pcm_stats: the frames accepted, the frames dropped on a full ring, and the greatest fill
 * ever observed -- for the report and the ring test.
 * dcs_pcm_rate: the stereo-frame output rate in Hz, reconciled to the core's hardware timer factor
 * (clk / (2*(TSCALE+1)*(TCOUNT+1))), defaulting to the external nominal 31250 Hz when unconfigured.
 * dcs_pcm_reset: empty the ring and zero its counters (also run by dcs_mem_reset).
 * dcs_pcm_set_full_hook: fn(arg) is called on the PRODUCER's thread when a frame finds the ring
 * full, before it would be dropped; if fn drained the ring the frame is kept. Only for a consumer
 * that runs on the producer's thread (a --wav run's capture, which drains on the machine thread):
 * the sound board streams before the card's first retrace, the capture's only other drain, and
 * would otherwise overrun the ring at the start of every run. NULL removes it (the default).
 * dcs_sport_feed: feed one SPORT word as the core's callback would (harness only; the live run
 * reaches the handler through the core). The producer side (push) is reached only this way or
 * through the core -- never exposed directly -- keeping the single-producer discipline. */
/* The ring holds DCS_PCM_RING_FRAMES stereo frames; one slot is kept empty to tell full from
 * empty, so DCS_PCM_RING_CAP frames fit before an overrun. */
#define DCS_PCM_RING_FRAMES 8192u
#define DCS_PCM_RING_CAP    (DCS_PCM_RING_FRAMES - 1u)
size_t   dcs_pcm_drain(int16_t *out, size_t max_frames);
void     dcs_pcm_stats(uint64_t *produced, uint64_t *dropped, uint32_t *high_water);
uint32_t dcs_pcm_rate(void);
void     dcs_pcm_reset(void);
void     dcs_pcm_set_full_hook(void (*fn)(void *arg), void *arg);
void     dcs_sport_feed(int port, uint32_t word);

/* --- the SDRC ASIC and the DCS2 bank/RAM mapping: the board's memory system (dcs.c) -------
 *
 * The DCS2 (CarnEvil) sound board's SDRC (Sound DRAM Control) ASIC and the memory it pages
 * into the ADSP-2115's external Harvard spaces, adapted from MAME's src/mame/shared/dcs.cpp.
 * The board owns the ADSP-2115 core (allocated once, never copied -- see adsp2115.h), the four
 * SDRC registers, the 2 MB DRAM, the SRAM and a pointer to the loaded bootrom (the sound ROM).
 * The bus vtable (dcs_bus) backs the core's EXTERNAL addresses -- the paged ROM/DRAM banks, the
 * SRAM map and the SDRC control registers -- per the current SDRC map; the core serves its own
 * internal PM (0x000-0x3ff) and internal DM (0x3800-0x3fff).
 *
 * This is the memory system only: no host latch (0x0400-0x0407) and no boot yet (Tasks 6-7),
 * and the board is NOT clocked into the live run here (hw_reset does not touch it), so the live
 * trace is unchanged. Driven by tests/harness/dcs_driver.c for tests/test_sdrc.py. */

/* the 2 MB DRAM as 16-bit words (set_dram_in_mb(2)), and the SDRC SRAM backing (MAME m_sram,
 * 0x8000*4/2 words) */
#define DCS_DRAM_WORDS 0x100000u
#define DCS_SRAM_WORDS 0x10000u
/* Program-space SRAM (ADSP addresses 0x0800-0x3fff) is 24-bit-wide, unlike the 16-bit data SRAM:
 * MAME installs it as a 24-bit program RAM (m_program->install_ram(0x0800,0x3fff,...)), and the
 * boot loader relocates and EXECUTES its 24-bit main routine there, so the top 8 bits matter. */
#define DCS_PM_SRAM_WORDS 0x3800u

/* the four SDRC control registers (reg[0]=ROM map, reg[1]=mute/LED/DM_ST, reg[2]=DM_PG/EPM_PG,
 * reg[3]=security) and the security seed, exactly as dcs.cpp's sdrc_state. */
struct sdrc_state {
    uint16_t reg[4];
    uint8_t  seed;
};

/* Reset the board's memory system: bind `bootrom` (`bootrom_words` 16-bit words, the loaded
 * sound ROM) as the ROM-page source, clear the 2 MB DRAM and the SRAM, reset the owned core
 * onto the SDRC bus (allocated once, never moved), and sdrc_reset. Not called by hw_reset. */
void dcs_mem_reset(const uint16_t *bootrom, uint32_t bootrom_words);

/* The SDRC control registers (DCS2 data map 0x0480-0x0483). sdrc_reset zeroes the registers and
 * remaps. sdrc_w: offset 0 ROM mapping (a change in bits 0x1833 remaps memory, bits 0x0380
 * update the bank pointers), offset 1 mute/LED/DM start, offset 2 DM/EPROM page, offset 3 the
 * security seed. sdrc_r: the register, with the security result for offset 3. */
void     sdrc_reset(void);
uint16_t sdrc_r(uint32_t offset);
void     sdrc_w(uint32_t offset, uint16_t data);

/* The owned core and the SDRC-backed Harvard bus, for the run and for the test driver. */
adsp2115_t            *dcs_core(void);
const struct adsp_bus *dcs_bus(void);

/* The backing store (for the loader that fills it and for the tests that check it): the 2 MB
 * DRAM (DCS_DRAM_WORDS words), the SRAM (DCS_SRAM_WORDS words) and the SDRC state. */
uint16_t                *dcs_dram(void);
uint16_t                *dcs_sram(void);
const struct sdrc_state *dcs_sdrc(void);

/* The reason the last SDRC bus access hit an address the map does not model (NULL when none);
 * a value an unmodelled SDRC map produces, which the live wiring (Task 7) escalates to hw_stop.
 * Cleared by dcs_mem_reset. */
const char *dcs_mem_fault(void);

/* --- the boot EPROM and the power-on boot (dcs.c, M5 Task 6) -------------------------------
 *
 * sound102.u95, the DCS2 ADSP-2115 boot EPROM, is the measured 32 KB. MAME holds it in the
 * 0x10000-byte ROM_REGION16_LE "dcs" region as 0x8000 16-bit words -- each EPROM byte the low
 * byte of a word, the high byte 0 (ROM_LOAD16_BYTE; seattle.cpp carnevil). The ~4 s power-on
 * wait is not a constant: it emerges from running the EPROM's own loader to its host-command
 * poll loop (the DM mailbox at seattle.cpp's set_polling_offset(0x0af7)).
 *
 * The board is NOT clocked into the live run at Task 6, so the boot is exercised in the harness
 * (tests/harness/dcs_driver.c); a plain `carnevil --disk` run without --sound-rom stays
 * trace-neutral. */
#define DCS_BOOTROM_BYTES 0x8000u   /* sound102.u95: the measured size */
#define DCS_BOOTROM_WORDS 0x8000u   /* the "dcs" region as 16-bit words (0x10000 bytes / 2) */

/* Load and bind the boot EPROM. `data` must be exactly DCS_BOOTROM_BYTES or -1 is returned with
 * the reason in err (up to errlen) and nothing is bound; 0 on success, after which the board's
 * memory system is reset, the EPROM bound as the bootrom and the ADSP booted from it (dcs_boot). */
int dcs_load_bootrom(const uint8_t *data, size_t len, char *err, size_t errlen);

/* The REV_DCS2 boot (dcs.cpp dcs_boot): read the 0x1000-word bootrom page the SDRC ROM-page
 * register selects, convert 16->8 bit (the low byte of each word) and adsp2115_load_boot_data it
 * into internal PM, leaving the core at PC 0. For a reset-release / power-on with a bootrom bound. */
void dcs_boot(void);

/* Test hooks (tests/harness/dcs_driver.c), inert in the live run: watch DM reads at `addr` (the
 * polling offset) and count them; dcs_run_to_watch runs the booted core forward in `quantum`
 * steps until the first such read or `max` instructions pass, returning the instructions run and
 * setting *reached. A deterministic, integer-only function of the booted state and the ROM. */
void     dcs_mem_watch(uint32_t addr);
uint64_t dcs_mem_watch_reads(void);
uint64_t dcs_run_to_watch(uint32_t quantum, uint64_t max, int *reached);

#endif
