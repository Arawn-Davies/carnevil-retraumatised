/* shaders.h: the GPU backend's one shader program (shaders.c): the Voodoo's pixel pipeline for a
 * triangle (voodoo_pix.c's draw, through the fog stage, with voodoo_tmu.c's texel path) as GLSL,
 * the layout of its vertex attributes and uniforms, and the build of the program.
 *
 * The vertex attributes (one triangle, three vertices, floats): SH_POS, the vertex in target
 * samples (x, y); SH_COL, the iterated r, g, b, a at the vertex in colour units (the 12.12 raw
 * value / 4096, so floor gives the 12-bit integer clamped_argb reads); SH_ZW, Z (raw / 4096) and
 * the colour path's W (16.32 / 2^32); SH_STW, the TMU's S, T and W (each .32 / 2^32). All are the
 * card's iterated values evaluated at the vertex, linear in screen space, interpolated without
 * perspective.
 *
 * shaders_build (render thread, context current): the program compiled and linked for the
 * context's GLSL version line (gl_ctx.glsl), with the samplers set (the texture on unit 0, the
 * fog table on unit 1) and every uniform's location in loc (indexed by enum sh_uniform; -1 for
 * one the compiler dropped). The program, or 0 with the reason in err.
 */
#ifndef CARNEVIL_GPU_SHADERS_H
#define CARNEVIL_GPU_SHADERS_H

#include <stddef.h>

#include "gl.h"

enum sh_attrib { SH_POS, SH_COL, SH_ZW, SH_STW, SH_ATTRIBS };

enum sh_uniform {
    U_SIZE,     /* vec2: the target's size in samples */
    U_SCALE,    /* int: samples a pixel each way */
    U_FBZ,      /* uint: the mode words (struct pix_modes) */
    U_CP,
    U_ALPHA,
    U_FOG,
    U_ZACOLOR,
    U_COLOR0,
    U_COLOR1,
    U_CHROMAKEY,
    U_FOGCOLOR,
    U_STIPPLE,
    U_TEXTURED, /* int: the colour path takes the TMU's texel (vdraw_tri.textured) */
    U_TEXON,    /* int: a cached texture is bound on unit 0 */
    U_SENDCFG,  /* int: the TMU sends its configuration word instead of a texel */
    U_TEXMODE,  /* uint: textureMode */
    U_LODBASE,  /* int: the triangle's base LOD at this scale (tmu_iter_start_hd's) */
    U_LODMIN,   /* int: tLOD's layout fields (voodoo_tmu.c's layout) */
    U_LODMAX,
    U_LODBIAS,
    U_LODMASK,  /* uint */
    U_WMASK,    /* int */
    U_HMASK,
    U_DETAILMAX,
    U_DETAILBIAS,
    U_DETAILSCALE,
    U_LEVEL0,   /* int: the cached texture's GL base level (its first LOD) */
    U_LEVEL1,   /* int: its last LOD */
    U_TEX,      /* sampler2D, unit 0 */
    U_FOGTAB,   /* sampler2D, unit 1: the 65-entry fog table, GL_RG8 (blend, delta) */
    U_COUNT
};

GLuint shaders_build(const char *glsl, GLint loc[U_COUNT], char *err, size_t errlen);

#endif
