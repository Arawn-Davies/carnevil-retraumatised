/* shaders.h: the GPU backend's shader programs (shaders.c): the Voodoo's pixel pipeline for a
 * triangle or a pipeline LFB pixel (voodoo_pix.c's draw, every stage, with voodoo_tmu.c's texel
 * path) as GLSL, the layout of its vertex attributes and uniforms, and the build of the program;
 * and the raw LFB pixels' program.
 *
 * The vertices (one triangle, three of them, floats), passed as the uniform array u_vtx (U_VTX,
 * three vec4 a vertex, indexed by gl_VertexID: no vertex buffer is rewritten a draw), in the
 * order SH_POS, the vertex in target samples (x, y); SH_COL, the iterated r, g, b, a at the
 * vertex in colour units (the 12.12 raw value / 4096, so floor gives the 12-bit integer
 * clamped_argb reads); SH_ZW, Z (raw / 4096) and the colour path's W (16.32 / 2^32); SH_STW,
 * the TMU's S, T and W (each .32 / 2^32). All are the card's iterated values evaluated at the
 * vertex, linear in screen space, interpolated without perspective.
 *
 * A pipeline LFB pixel is one point of these, gl_PointSize the scale, so it covers its pixel's
 * S x S samples.
 *
 * The outputs: 0 the colour (the target's RGBA8; alpha the source alpha GL's blend reads), 1 the
 * aux value (the GL_R32F aux target, the 16-bit depth or alpha as a float), and gl_FragDepth
 * (gpu.c's depth attachment, value / 65536); gpu.c masks each by fbzMode bits 9 and 10.
 *
 * shaders_build (render thread, context current): the program compiled and linked for the
 * context's GLSL version line (gl_ctx.glsl), with the samplers set (the texture on unit 0, the
 * fog table on unit 1, the destination colour and aux on units 2 and 3, the upscaled texture
 * on unit 4) and every uniform's
 * location in loc (indexed by enum sh_uniform; -1 for one the compiler dropped). The program,
 * or 0 with the reason in err.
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
    U_HASAUX,   /* int: the draw's aux buffer is the aux target (else its depth reads 0) */
    U_DSTREAD,  /* int: the draw reads the destination (blending or the depth test) */
    U_DST,      /* sampler2D, unit 2: the destination colour, the sample at gl_FragCoord */
    U_DSTAUX,   /* sampler2D, unit 3: the destination aux value (depth or alpha) */
    U_FAST,     /* int: GL does the depth test (depth attachment) and the blend; the shader
                 * skips both and writes the depth test's source as gl_FragDepth */
    U_SMOOTH,   /* int: the smooth texture filter (voodoo_texfilter): a texel the card would
                 * point-sample is taken as four key-aware bilinear taps (combine_taps) */
    U_UPK,      /* int: the bound texture's upscaled levels (texture upscale): 0 none, else k,
                 * the upscaled texture's level j 2^(k - j) times the base level */
    U_UPTEX,    /* sampler2D, unit 4: the upscaled base level (tmu_up's lvl as GL levels) */
    U_VTX,     /* vec4[9]: the vertices (SH_*, three vec4 a vertex, gl_VertexID's) */
    U_COUNT
};

GLuint shaders_build(const char *glsl, GLint loc[U_COUNT], char *err, size_t errlen);

/* The raw LFB program (shaders_build_lfb): a quad over a dirty rectangle of a target, each
 * sample taking its pixel of a 1x staging texture (unit 0) where that pixel was written
 * (colour: alpha 1; aux: green 1), else discarded. B_AUX 0 writes the colour to output 0, 1
 * the staged aux value to output 1 and value / 65536 to the depth. No attribute: B_RECT, the
 * quad's x0, y0, x1, y1 in target samples, gives the four corners of a strip by gl_VertexID.
 * B_UP 1 or 2 (the backdrop upscale, VHD_BD_SHARP or VHD_BD_SMOOTH, colour only, scale 2 or
 * more): each sample's colour is its
 * pixel's after the edge-directed magnifier (shaders.c's LFB_FS: voodoo_upscale.c's corner
 * rules, each edge line drawn at the sample's own position with a one-sample-wide ramp), over
 * the written pixels of the staging only (an unwritten neighbour counts as the pixel itself);
 * under 2 the staging read is the pre-filter's (shaders_build_dfilter, gpu.c) and the edge rules
 * take a larger step as one colour. */
enum lfb_uniform { B_SIZE, B_SCALE, B_AUX, B_SRC, B_RECT, B_UP, B_COUNT };

GLuint shaders_build_lfb(const char *glsl, GLint loc[B_COUNT], char *err, size_t errlen);

/* The output program (shaders_build_out): the raw LFB program's quad (O_SIZE, O_RECT as B_SIZE
 * and B_RECT) over the frame's output target, each sample the displayed colour target's
 * (unit 0) at the same position through the clut's 256 x 1 pen LUT (unit 1: texel v holds the
 * pens of channel value v in r, g and b), a sample at or past O_READ (x, y in samples: the part
 * of the frame the target holds) taking value 0. */
enum out_uniform { O_SIZE, O_RECT, O_READ, O_SRC, O_LUT, O_COUNT };

GLuint shaders_build_out(const char *glsl, GLint loc[O_COUNT], char *err, size_t errlen);

/* The smooth backdrop's pre-filter (shaders_build_dfilter): the output program's quad (O_SIZE,
 * O_RECT, here in 1x pixels) over a 1x target, each written pixel of the staging (unit 0)
 * through the dither filter's rule (dither_filter.h) within O_RECT, alpha 1; an unwritten one
 * 0. O_READ and O_LUT are unused (-1). */
GLuint shaders_build_dfilter(const char *glsl, GLint loc[O_COUNT], char *err, size_t errlen);

/* The LOD probe program (shaders_build_lodprobe, gpu_quadlod_probe): the output program's quad
 * (O_SIZE, O_RECT), each fragment texelFetch-ing unit 0 at level (x ^ y) & 1, at (3, 3) on
 * level 0 and (1, 1) on level 1. O_READ and O_LUT are unused (-1). */
GLuint shaders_build_lodprobe(const char *glsl, GLint loc[O_COUNT], char *err, size_t errlen);

#endif
