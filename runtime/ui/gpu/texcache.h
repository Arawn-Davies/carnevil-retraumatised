/* texcache.h: the GPU backend's texture cache (texcache.c): the Voodoo's textures as GL
 * textures, decoded by the TMU's own rules (tmu_decode_level) from the backend's own copy of
 * the texture memory, and rebuilt when texture writes land in them.
 *
 * Everything here runs on the render thread, with the backend's GL context current (gpu.c).
 * The copy of the texture memory (ruling R11) is the cache's: texcache_reseed seeds it from a
 * VD_RESEED's copy and texcache_write keeps it current with each VD_TEX_WRITE, exactly as
 * voodoo_hd.c keeps its own; the live TMU memory is never read.
 *
 *   texcache_reseed: the memory copied from tex and known (TMU_TEX_BYTES and its bitmap), as of
 *     texture generation tex_gen, and every cached texture dropped. 0, or -1 with no memory.
 *   texcache_write: one texture write (four bytes) into the copy; the cached textures whose
 *     bytes it lands in are rebuilt at their next texcache_get.
 *   texcache_get: a mip-complete GL_RGBA8 texture for snapshot s, which a draw saw at texture
 *     generation tex_gen: GL level n is the Voodoo's LOD n, for n over the snapshot's LOD range
 *     (GL_TEXTURE_BASE_LEVEL and GL_TEXTURE_MAX_LEVEL set to it). The key is the base address
 *     (and the other three under multi-base), the layout bits of tLOD, the LOD range, the
 *     format and a hash of the tables the format reads (the selected NCC table, or a palette).
 *     The texture combine is not applied. 0 when the TMU sends its configuration word instead
 *     of texels (no texture), or before a reseed. At most TEXCACHE_ENTRIES textures are held;
 *     the least recently used goes first.
 *     levels (not NULL) gets the texture's level range [base, max] as built: its
 *     GL_TEXTURE_BASE_LEVEL and GL_TEXTURE_MAX_LEVEL, the Voodoo LODs it holds. A draw takes
 *     the range from here (the shader's texelFetch level is relative to the base), never
 *     re-derives it from tLOD.
 *     tex_gen is not relied on: the cache counts the writes its copy has taken in 64 bits of
 *     its own, which never wrap (texcache.c), and texcache_reseed's tex_gen likewise.
 *   texcache_age: a test hook: the copy's generation moved on by `writes`, as if that many
 *     writes had landed outside every cached texture.
 *   texcache_stats: the textures built since the cache was made, and the entries held.
 *   texcache_close: every texture deleted and the copy freed.
 */
#ifndef CARNEVIL_GPU_TEXCACHE_H
#define CARNEVIL_GPU_TEXCACHE_H

#include <stdint.h>

#include "../../hw/hw.h"
#include "../../hw/vdraw.h"
#include "gl.h"

#define TEXCACHE_ENTRIES 512

int texcache_reseed(const uint8_t *tex, const uint8_t *known, uint32_t tex_gen);
void texcache_write(const struct vdraw_tex *tw);
GLuint texcache_get(const struct tmu_snapshot *s, uint32_t tex_gen, int levels[2]);
/* texcache_get_up: texcache_get for a draw of modes m under the texture upscale of factor up_n
 * (2 or 4; else none, exactly texcache_get). The key then also holds the factor and what the
 * draw keys (tex_up_keying), and the entry an upscaled texture of its base level: tex_up_levels'
 * levels (the CPU renderer's function, on the same decoded texels) as GL levels 0 to k - 1,
 * level j 2^(k - j) times the base level, in *up with k in *upk (0 and 0 when there is none:
 * a texel of the base level never written, or the upscale off). Built at the entry's first
 * get and again after a write into its texels. The upscaled textures are held to a budget of
 * 384 MB, the least recently used giving theirs up first (made again at their next get).
 * texcache_up_stats: {upscaled builds, upscaled textures given up to the budget, MB held, the
 * host milliseconds the upscales and uploads took, the longest one in microseconds}, as of
 * the last upscaled build; any thread may ask. */
GLuint texcache_get_up(const struct tmu_snapshot *s, uint32_t tex_gen, int levels[2],
                       const struct pix_modes *m, int up_n, GLuint *up, int *upk);
void texcache_up_stats(unsigned long out[5]);
void texcache_age(uint64_t writes);
void texcache_stats(unsigned long *builds, unsigned long *entries);
void texcache_close(void);

#endif
