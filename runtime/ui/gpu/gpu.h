/* gpu.h: the GPU renderer backend (gpu.c, built with WINDOW=1; window_none.c's stubs without):
 * the Voodoo's buffers as off-screen GL render targets, redrawn from the draw events
 * (runtime/hw/vdraw.h) at a whole-number scale, and read back for the window.
 *
 * No GL or SDL header is included here: the rest of the program (carnevil.c's render thread,
 * the test driver) reaches the backend through these four calls only (and the test driver
 * through gpu_texture_probe, below).
 *
 * Threads (ruling R2): gpu_open runs on the main thread, where SDL wants its windows made; it
 * creates a hidden window and a GL context and releases the context there. It may run before
 * the render thread starts (a GPU renderer asked for at the start) or while it runs (the menu
 * switching to one): the backend counts as open only once gpu_open has finished, published to
 * the render thread through an atomic, and until then gpu_replay and gpu_frame do nothing.
 * gpu_replay and gpu_frame run on the render thread (vdraw_consumer_start), which makes the
 * context current at its first call after the open and keeps it. If that, or anything later,
 * fails, the backend prints one line, `carnevil: GPU renderer unavailable: <reason>; using the
 * accurate picture`, asks for the accurate picture (voodoo_render_request(0, 0)) and from then
 * on ignores its batches; gpu_failed then says so to any thread (the window's menu).
 *
 *   gpu_open: the window, the context (GL 3.3 core; on macOS 4.1 core, forward-compatible), the
 *     function table (gl.h), and trial render targets at scale (the brief's three RGBA8 colour
 *     targets and the GL_R32F aux target), so an incomplete framebuffer is found here. 0, or -1
 *     with the reason in err; 0 at once when already open. CARNEVIL_GPU_FORCE_FAIL=1 makes it
 *     fail (a test's stand-in for a host without GL); CARNEVIL_GPU_FORCE_FAIL=late lets it
 *     succeed and makes the render thread fail at its first batch instead (a test's stand-in
 *     for a late GL failure). CARNEVIL_GPU_DSTREAD=copy makes a draw read its destination through a
 *     copy even where the driver has a texture barrier (gpu.c; a test's way to cover both).
 *     CARNEVIL_GPU_EXACT=1 takes the exact shader-read path for every draw that blends or
 *     depth-tests, instead of GL's blend and depth test (gpu.c's fast path, ruling R16).
 *   gpu_replay: a batch's events in order. A VD_RESEED for the GPU (gpu 1, scale > 0) turns the
 *     backend on at that scale and seeds its targets from the reseed's copy of the card's memory
 *     and the texture cache (texcache.h) from its copy of the texture memory; any other
 *     VD_RESEED turns it off. While on: VD_FASTFILL is a scissored clear, VD_CLUT remakes the
 *     pen LUT, at each VD_FRAME the displayed buffer (the frame's shown_base) is drawn through
 *     the LUT and read into a pixel buffer object, and
 *     VD_TEX_WRITE goes into the texture cache's copy, VD_TRIANGLE is drawn
 *     (gpu_draw_triangle); a raw LFB write is staged and drawn before the next event that draws
 *     or reads the targets, a pipeline LFB write is drawn through the pipeline (gpu.c).
 *   gpu_frame: the frame read at the VD_FRAME before the last one (one frame behind, so the
 *     read-back never waits on the GPU), through that frame's clut as 8-bit pens (the rule of
 *     voodoo_screen_hd), as 0x00RRGGBB, w by h (scale times the visible size each way). Returns
 *     the frame's number, or -1 when there is none (off, failed, not visible, more than cap,
 *     or none read yet since the last reseed).
 *   gpu_drawing (render thread): 1 while the backend is open, has not failed, and a GPU
 *     VD_RESEED is in force, so a gpu_frame of -1 is only a frame not read back yet (the one
 *     after a reseed), not the backend stopping.
 *   gpu_failed (any thread): 1 once the backend has given up on the render thread.
 *   gpu_close: everything released (the thread calling it must be the only one using the
 *     context; the program itself ends without it).
 */
#ifndef CARNEVIL_GPU_H
#define CARNEVIL_GPU_H

#include <stddef.h>
#include <stdint.h>

struct vdraw_batch;

struct tmu_snapshot;

int gpu_open(int scale, char *err, size_t errlen);
void gpu_replay(const struct vdraw_batch *b);
/* gpu_draw_triangle (render thread, from gpu_replay): one VD_TRIANGLE drawn into its colour
 * target and the aux target through the Voodoo pixel pipeline as one shader (shaders.c): the
 * depth test, blending, clipping and the colour and aux write masks included. Nothing while the
 * backend is off. */
struct vdraw_tri;
void gpu_draw_triangle(const struct vdraw_tri *t);
int gpu_frame(uint32_t *xrgb, int cap, int *w, int *h);
int gpu_drawing(void);
int gpu_failed(void);
void gpu_close(void);
/* gpu_say_unavailable (any thread): the one fallback line on stderr ("carnevil: GPU renderer
 * unavailable: REASON; using the accurate picture", design decision 6), for an open that failed
 * (window.c, from gpu_open's err) and a render-thread failure (gpu.c) alike. */
void gpu_say_unavailable(const char *reason);
/* gpu_renderer (after gpu_open, before gpu_close): the context's GL_RENDERER string, "" while
 * the backend is not open. For a test to name the GL implementation it ran on. */
const char *gpu_renderer(void);
/* gpu_gl_version: the context's GL_VERSION string, likewise. */
const char *gpu_gl_version(void);
/* A test hook (render thread, before the first gpu_replay): whether this GL reads texelFetch at
 * one level of detail per 2 x 2 fragment quad instead of per fragment, as GLSL specifies.
 * Draws a 4 x 4 checkerboard of fetches whose level (relative to GL_TEXTURE_BASE_LEVEL 1, as
 * the texture cache's) alternates between a quad's neighbours, each in range for its own
 * level, and reads it back: 0 every fragment read its own level, 1 some did not, -1 the probe
 * could not run. The pipeline program, viewport and enables are restored. */
int gpu_quadlod_probe(void);

/* A test hook (tests/harness/gpu_driver.c; render thread, after gpu_replay): the texture cache's
 * (texcache.h) texture for snapshot s, as a draw seeing s would get it, with its mip level lod
 * read back as [r, g, b, a] bytes into rgba (none read for NULL) and its size in *w and *h;
 * stats gets the textures the cache has built so far and the entries it holds. 0, or -1 when
 * the backend is off or failed, or the cache has no texture for s or no such level. */
int gpu_texture_probe(const struct tmu_snapshot *s, int lod, uint8_t *rgba, int *w, int *h,
                      unsigned long stats[2]);
/* A test hook (render thread): the level range the texture cache reports for snapshot s's
 * texture, the one gpu_draw_triangle hands the shader as its base and last level (out[0],
 * out[1]), and that texture's own GL_TEXTURE_BASE_LEVEL and GL_TEXTURE_MAX_LEVEL (out[2],
 * out[3]); the shader's texelFetch is right only while the two agree. 0, or -1 (no texture). */
int gpu_texture_levels(const struct tmu_snapshot *s, int out[4]);
/* A test hook (render thread, after gpu_replay): the aux target read back, w by h samples (the
 * target's whole size, row 0 first, as the colour read-back), each the 16-bit depth or alpha it
 * holds. 0, or -1 when the backend is off or failed or the target is more than cap samples. */
int gpu_aux_probe(uint16_t *out, int cap, int *w, int *h);
/* A test hook (render thread): the pipeline draws so far that took the fast path (GL's depth
 * test and blend, or neither needed; out[0]) and the shader-read path (out[1]) (gpu.c). */
void gpu_draw_paths(unsigned long out[2]);
/* A test hook (render thread): the texture cache's generation moved on by `writes`, as if that
 * many texture writes had landed outside every cached texture (texcache_age). */
void gpu_texture_age(uint64_t writes);
/* The texture upscale's figures (any thread; texcache_up_stats): textures upscaled, upscaled
 * textures given up to the budget, MB held, milliseconds the upscales took, the longest in
 * microseconds. All 0 without the GPU backend. */
void gpu_upscale_stats(unsigned long out[5]);
/* A test hook (render thread): the row pitch and rows the raw LFB staging was made for (out[0],
 * out[1]; 0 with none) and the layout's (out[2], out[3]), which it must hold. */
void gpu_lfb_staging(uint32_t out[4]);

#endif
