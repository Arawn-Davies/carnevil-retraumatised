/* shaders.c: the GPU backend's uber-shader (shaders.h): the Voodoo's pixel pipeline for one
 * triangle sample (or pipeline LFB sample), as GLSL, transcribed from the CPU ENHANCED
 * renderer's (voodoo_hd.c's hd_triangle, voodoo_pix.c's draw, voodoo_tmu.c's texel), and the
 * build of the program; and the raw LFB pixels' program.
 *
 * One program draws every mode: the stages branch on uniforms set from the event's mode words.
 * The fragment shader runs voodoo_pix.c's draw in its order:
 *   1. stipple, the pattern form only (the shadow renderers never move the rotating one);
 *   2. the depth value (compute_wfloat, compute_depthval) and the depth test (fbzMode bits 4 to
 *      7, the source the depth value or, under bit 20, zaColor's low 16 bits) against the
 *      destination's aux value, read from the aux target at this sample (u_dstaux);
 *   3. combine_color: every fbzColorPath and alphaMode combine field, chroma key, alpha mask;
 *   4. the alpha test;
 *   5. fog (apply_fogging): the table (a 65 x 1 GL_RG8 texture, entry e = {blend, delta}; 65
 *      because the W pseudo-float reaches 0x10000), iterated alpha, Z and W, constant, add and
 *      mult;
 *   6. alpha blending (alpha_blend, blend_factor): every source and destination factor code,
 *      source saturate (15) and destination colour-before-fog (15), the destination colour
 *      read at this sample (u_dst), its alpha 0xFF or, under alpha planes (fbzMode bit 18), the
 *      aux value; the card's (c * s + d * d') >> 8 with its +1 factors, clamped, all integer;
 *   7. the writes: the colour to output 0, and to output 1 the aux value, the blended alpha
 *      under alpha planes or else the depth value; gpu.c masks each (fbzMode bits 9 and 10).
 * The shadow never dithers, so the alpha-blend dither subtraction (bit 19) does nothing here,
 * as in pix_draw_hd. gpu.c makes the destination readable, by a texture barrier or a copy.
 * The texel is voodoo_tmu.c's texel (texel_setup's perspective divide and LOD, point or
 * bilinear fetch with clamp and wrap, combine_texture) on the cache's decoded levels
 * (texcache.h), fetched texel by texel with texelFetch so the card's own addressing, its 4-bit
 * bilinear weights and its rounding are reproduced exactly. The LOD dither is not applied (a
 * display-only renderer, as the brief rules); the base LOD is the scale's (tmu_iter_start_hd).
 * Under the smooth texture filter (u_smooth, voodoo_texfilter) a texel the card would
 * point-sample is taken as its four bilinear taps instead (texel fills g_tap and g_w), and
 * combine_taps replaces combine_color and the alpha test: voodoo_tmu.c's tmu_texel_taps and
 * voodoo_pix.c's combine_taps, in the same integers.
 * Integer arithmetic throughout, as the card's: only the iterated values are floats (their
 * floor is the card's integer), and the S/T/W divide, which the CPU renderer does in double.
 *
 * Clipping is gpu.c's scissor; the masks its colour masks.
 */
#include "shaders.h"

#include <stdio.h>

#include "../dither_filter.h"

#define STR_(x) #x
#define STR(x) STR_(x)

static const char VS[] =
    "uniform vec4 u_vtx[9];\n" /* the vertices, three vec4 each (shaders.h) */
    "uniform vec2 u_size;\n"
    "uniform int u_scale;\n"
    "noperspective out vec4 v_col;\n"
    "noperspective out vec2 v_zw;\n"
    "noperspective out vec3 v_stw;\n"
    "void main() {\n"
    "    vec4 p0 = u_vtx[3 * gl_VertexID], p1 = u_vtx[3 * gl_VertexID + 1];\n"
    "    vec4 p2 = u_vtx[3 * gl_VertexID + 2];\n"
    "    v_col = vec4(p0.zw, p1.xy);\n"
    "    v_zw = p1.zw;\n"
    "    v_stw = p2.xyz;\n"
    "    gl_PointSize = float(u_scale);\n" /* a pipeline LFB pixel: its S x S samples */
    "    gl_Position = vec4(p0.xy / u_size * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

static const char FS[] =
    "noperspective in vec4 v_col;\n"
    "noperspective in vec2 v_zw;\n"
    "noperspective in vec3 v_stw;\n"
    "layout(location = 0) out vec4 o_color;\n"
    "layout(location = 1) out vec4 o_aux;\n"
    "uniform int u_scale;\n"
    "uniform int u_hasaux, u_dstread, u_fast;\n"
    "uniform sampler2D u_dst, u_dstaux;\n"
    "uniform uint u_fbz, u_cp, u_alpha, u_fog, u_zacolor, u_color0, u_color1, u_chromakey;\n"
    "uniform uint u_fogcolor, u_stipple;\n"
    "uniform int u_textured, u_texon, u_sendcfg, u_smooth;\n"
    /* the smooth texture filter's taps (texel() fills them where the card would point-sample;
     * voodoo_tmu.c's tmu_texel_taps): each combined, and their 4-bit weights summing to 256 */
    "bool g_taps = false;\n"
    "ivec4 g_tap[4];\n"
    "int g_w[4];\n"
    "uniform uint u_texmode;\n"
    "uniform int u_lodbase, u_lodmin, u_lodmax, u_lodbias;\n"
    "uniform uint u_lodmask;\n"
    "uniform int u_wmask, u_hmask, u_detailmax, u_detailbias, u_detailscale;\n"
    "uniform int u_level0, u_level1;\n"
    "uniform sampler2D u_tex;\n"
    "uniform sampler2D u_fogtab;\n"
    /* the texture upscale: the bound texture's upscaled base level (texcache.h), and the level
     * of it texel() reads for this sample (-1: the card's own levels) */
    "uniform int u_upk;\n"
    "uniform sampler2D u_uptex;\n"
    "int g_uplv = -1;\n"
    /* MAME's s_log2_table (voodoo_tmu.c's LOG2_TABLE): log2's fraction, 0.8, top 7 bits */
    "const int LOG2[128] = int[128](\n"
    "    0, 2, 5, 8, 11, 14, 16, 19, 22, 25, 27, 30, 33, 35, 38, 40,\n"
    "    43, 46, 48, 51, 53, 56, 58, 61, 63, 65, 68, 70, 73, 75, 77, 80,\n"
    "    82, 84, 87, 89, 91, 93, 96, 98, 100, 102, 104, 106, 109, 111, 113, 115,\n"
    "    117, 119, 121, 123, 125, 127, 129, 132, 134, 136, 138, 140, 141, 143, 145, 147,\n"
    "    149, 151, 153, 155, 157, 159, 161, 162, 164, 166, 168, 170, 172, 173, 175, 177,\n"
    "    179, 181, 182, 184, 186, 188, 189, 191, 193, 194, 196, 198, 200, 201, 203, 205,\n"
    "    206, 208, 209, 211, 213, 214, 216, 218, 219, 221, 222, 224, 225, 227, 229, 230,\n"
    "    232, 233, 235, 236, 238, 239, 241, 242, 244, 245, 247, 248, 250, 251, 253, 254);\n"
    "int fld(uint v, int lo, int n) { return int((v >> uint(lo)) & ((1u << uint(n)) - 1u)); }\n"
    "bool bit(uint v, int b) { return ((v >> uint(b)) & 1u) != 0u; }\n"
    /* a mode word's 0xAARRGGBB as (r, g, b, a) */
    "ivec4 argb(uint c) {\n"
    "    return ivec4(int((c >> 16) & 0xFFu), int((c >> 8) & 0xFFu), int(c & 0xFFu),\n"
    "                 int(c >> 24));\n"
    "}\n"
    "int sext16(uint v) { int r = int(v & 0xFFFFu); return r >= 0x8000 ? r - 0x10000 : r; }\n"
    /* clamped_argb of one iterated component, v its raw 12.12 value / 4096: the 12-bit integer
     * (raw >> 12 & 0xFFF, voodoo_fb.c's iter_clamp after the event's << 8), clamped under
     * fbzColorPath bit 28, else pseudo-clamped */
    "int iter_clamp(float v) {\n"
    "    int u = int(floor(clamp(v, -524288.0, 524287.0))) & 0xFFF;\n"
    "    if (bit(u_cp, 28)) return u > 255 ? 255 : u;\n"
    "    if (u == 0xFFF) return 0;\n"
    "    if (u == 0x100) return 0xFF;\n"
    "    return u & 0xFF;\n"
    "}\n"
    /* clamped_z on iterz >> 12 (z12) */
    "int clamped_z(int z12) {\n"
    "    if (bit(u_cp, 28)) return clamp(z12, 0, 0xFFFF);\n"
    "    int r = z12 & 0xFFFFF;\n"
    "    if (r == 0xFFFFF) return 0;\n"
    "    if (r == 0x10000) return 0xFFFF;\n"
    "    return r & 0xFFFF;\n"
    "}\n"
    /* clamped_w on the colour path's W (16.32 / 2^32): its integer part is iterw >> 48 */
    "int clamped_w(float wf) {\n"
    "    int w = int(floor(clamp(wf, -32768.0, 32767.0)));\n"
    "    if (bit(u_cp, 28)) return clamp(w, 0, 0xFF);\n"
    "    int r = w & 0xFFFF;\n"
    "    if (r == 0xFFFF) return 0;\n"
    "    if (r == 0x100) return 0xFF;\n"
    "    return r & 0xFF;\n"
    "}\n"
    /* compute_wfloat on iterw = W << 16: W in [2^-(1+exp), 2^-exp) gives exp (clz64 - 16), and
     * the 13 bits below the leading one of iterw >> (35 - exp) are the float's top 12 fraction
     * bits under the implicit one */
    "int wfloat(float wf) {\n"
    "    if (wf < 0.0 || wf >= 1.0) return 0;\n"
    "    if (wf == 0.0) return 0xFFFF;\n"
    "    uint b = floatBitsToUint(wf);\n"
    "    int e = -1 - (int((b >> 23) & 0xFFu) - 127);\n"
    "    if (e >= 16) return 0xFFFF;\n"
    "    int mant = int(0x1000u | ((b >> 11) & 0xFFFu));\n"
    "    return ((e << 12) | (mant ^ 0x1FFF)) + 1;\n"
    "}\n"
    "int clz32(uint v) {\n"
    "    for (int i = 31; i >= 0; i--)\n"
    "        if (((v >> uint(i)) & 1u) != 0u) return 31 - i;\n"
    "    return 32;\n"
    "}\n"
    /* compute_depthval: Z, or the W pseudo-float, or (fbzMode bit 21) the Z pseudo-float of the
     * raw 20.12 Z, with the depth bias of bit 16 (not on the Z pseudo-float, as the card) */
    "int depthval(int wfl, int z12, float zf) {\n"
    "    int r;\n"
    "    if (bit(u_fbz, 3)) {\n"
    "        if (!bit(u_fbz, 21)) r = wfl;\n"
    "        else {\n"
    "            int iz = int(clamp(floor(zf * 4096.0), -2147483648.0, 2147483520.0));\n"
    "            if ((iz & int(0xF0000000u)) != 0) r = 0;\n"
    "            else if ((iz & 0x0FFFF000) == 0) r = 0xFFFF;\n"
    "            else {\n"
    "                int e = clz32(uint(iz)) - 4;\n"
    "                return ((e << 12) | ((iz >> (15 - e)) ^ 0x1FFF)) + 1;\n"
    "            }\n"
    "        }\n"
    "    } else {\n"
    "        r = clamped_z(z12);\n"
    "    }\n"
    "    if (bit(u_fbz, 16)) r = clamp(r + sext16(u_zacolor), 0, 0xFFFF);\n"
    "    return r;\n"
    "}\n"
    /* fast_log2 (24.8) of the TMU's W: the exponent and the top 7 fraction bits */
    "int fast_log2(float x) {\n"
    "    if (x < 0.0) return 0;\n"
    "    if (x == 0.0) return -1055 * 256;\n"
    "    uint b = floatBitsToUint(x);\n"
    "    return (int((b >> 23) & 0xFFu) - 127) * 256 + LOG2[int((b >> 16) & 0x7Fu)];\n"
    "}\n"
    /* a double to s32 as x86-64 MAME converts it: truncation, INT_MIN out of range */
    "int to_s32(float v) {\n"
    "    if (!(v > -2147483648.0 && v < 2147483648.0)) return int(0x80000000u);\n"
    "    return int(v);\n"
    "}\n"
    "ivec4 fetch(int s, int t, int ilod) {\n"
    "    if (u_texon == 0) return ivec4(0);\n"
    "    if (g_uplv >= 0) return ivec4(round(texelFetch(u_uptex, ivec2(s, t), g_uplv) * 255.0));\n"
    "    return ivec4(round(texelFetch(u_tex, ivec2(s, t), ilod - u_level0) * 255.0));\n"
    "}\n"
    /* bilinear_filter_rgbaint (MAME's x86-64 path): X full precision, one rounding in Y */
    "ivec4 bilinear(ivec4 c00, ivec4 c01, ivec4 c10, ivec4 c11, int u, int v) {\n"
    "    ivec4 a = c01 * u + c00 * (256 - u);\n"
    "    ivec4 b = c11 * u + c10 * (256 - u);\n"
    "    return (((b >> 1) * v + (a >> 1) * (256 - v)) >> 15) & 0xFF;\n"
    "}\n"
    "int detail_factor(int lod) {\n"
    "    if (u_detailbias <= lod) return 0;\n"
    "    int v = ((u_detailbias - lod) << u_detailscale) >> 8;\n"
    "    return v > u_detailmax ? u_detailmax : v;\n"
    "}\n"
    /* combine_texture with c_other zero (one TMU) */
    "ivec4 combine_texture(ivec4 lc, int lod) {\n"
    "    uint m = u_texmode;\n"
    "    ivec4 bl = ivec4(0), bf, ad;\n"
    "    if (bit(m, 13)) bl.rgb -= lc.rgb;\n"
    "    if (bit(m, 22)) bl.a -= lc.a;\n"
    "    int rs = fld(m, 14, 3), as = fld(m, 23, 3), ra = fld(m, 18, 2);\n"
    "    bf.rgb = rs == 1 ? lc.rgb : rs == 3 ? ivec3(lc.a) : rs == 4 ? ivec3(detail_factor(lod))\n"
    "           : rs == 5 ? ivec3(lod & 0xFF) : ivec3(0);\n"
    "    bf.a = (as == 1 || as == 3) ? lc.a : as == 4 ? detail_factor(lod)\n"
    "         : as == 5 ? (lod & 0xFF) : 0;\n"
    "    if (!bit(m, 17)) bf.rgb ^= ivec3(0xFF);\n"
    "    if (!bit(m, 26)) bf.a ^= 0xFF;\n"
    "    bf += 1;\n"
    "    ad.rgb = ra == 1 ? lc.rgb : ra == 2 ? ivec3(lc.a) : ivec3(0);\n"
    "    ad.a = fld(m, 27, 2) != 0 ? lc.a : 0;\n"
    "    bl = clamp(((bl * bf) >> 8) + ad, 0, 255);\n"
    "    if (bit(m, 20)) bl.rgb ^= ivec3(0xFF);\n"
    "    if (bit(m, 29)) bl.a ^= 0xFF;\n"
    "    return bl;\n"
    "}\n"
    /* the TMU's texel (voodoo_tmu.c's texel, texel_setup without the LOD dither) */
    "ivec4 texel() {\n"
    "    if (u_sendcfg != 0) return ivec4(0, 0, 0x11, 0);\n"
    "    uint m = u_texmode;\n"
    "    float ts = v_stw.x, tt = v_stw.y, tw = v_stw.z;\n"
    "    int s, t, lod = u_lodbase;\n"
    "    if (bit(m, 0)) {\n"
    "        float recip = 256.0 / tw;\n"
    "        s = to_s32(ts * recip);\n"
    "        t = to_s32(tt * recip);\n"
    "        lod -= fast_log2(tw);\n"
    "    } else {\n"
    "        s = to_s32(ts * 256.0);\n"
    "        t = to_s32(tt * 256.0);\n"
    "    }\n"
    "    if (bit(m, 3) && tw < 0.0) { s = 0; t = 0; }\n"
    "    lod += u_lodbias;\n"
    "    int lodraw = lod;\n"
    "    lod = lod < u_lodmin ? u_lodmin : lod > u_lodmax ? u_lodmax : lod;\n"
    "    int ilod = lod >> 8;\n"
    "    ilod += int((~u_lodmask >> uint(ilod)) & 1u);\n"
    "    bool point = (lod == u_lodmin && !bit(m, 2)) || (lod != u_lodmin && !bit(m, 1));\n"
    "    bool taps = point && u_smooth != 0;\n"
    "    if (taps) point = false;\n"
    /* the cached levels are the card's LOD range; a level past it (an lodmax field past 8) the
     * card's own model does not define */
    "    ilod = clamp(ilod, u_level0, u_level1);\n"
    "    int smax = u_wmask >> ilod, tmax = u_hmask >> ilod;\n"
    "    s >>= ilod;\n"
    "    t >>= ilod;\n"
    /* the texture upscale (voodoo_tmu.c's texel with tmu_up): a sample magnifying the upscaled
     * level reads its level of factor 2^e, S and T first brought into one period or just past
     * the clamped edges, then scaled */
    "    if (u_upk > 0 && ilod == u_level0 && lodraw <= ilod * 256) {\n"
    "        int e = min(((ilod * 256 - lodraw) >> 8) + 1, u_upk);\n"
    "        if (bit(m, 6)) s = clamp(s, -512, (smax + 2) * 256); else s &= (smax + 1) * 256 - 1;\n"
    "        if (bit(m, 7)) t = clamp(t, -512, (tmax + 2) * 256); else t &= (tmax + 1) * 256 - 1;\n"
    "        s *= 1 << e;\n"
    "        t *= 1 << e;\n"
    "        smax = (smax + 1) * (1 << e) - 1;\n"
    "        tmax = (tmax + 1) * (1 << e) - 1;\n"
    "        g_uplv = u_upk - e;\n"
    "    }\n"
    "    ivec4 raw;\n"
    "    if (point) {\n"
    "        s >>= 8;\n"
    "        t >>= 8;\n"
    "        if (bit(m, 6)) s = clamp(s, 0, smax);\n"
    "        if (bit(m, 7)) t = clamp(t, 0, tmax);\n"
    "        raw = fetch(s & smax, t & tmax, ilod);\n"
    "    } else {\n"
    "        s -= 0x80;\n"
    "        t -= 0x80;\n"
    "        int sf = s & 0xF0, tf = t & 0xF0;\n"
    "        s >>= 8;\n"
    "        t >>= 8;\n"
    "        int s1 = s + 1, t1 = t + 1;\n"
    "        if (bit(m, 6)) {\n"
    "            if (s < 0) { s = 0; s1 = 0; }\n"
    "            else if (s >= smax) { s = smax; s1 = smax; }\n"
    "        }\n"
    "        s &= smax;\n"
    "        s1 &= smax;\n"
    "        if (bit(m, 7)) {\n"
    "            if (t < 0) { t = 0; t1 = 0; }\n"
    "            else if (t >= tmax) { t = tmax; t1 = tmax; }\n"
    "        }\n"
    "        t &= tmax;\n"
    "        t1 &= tmax;\n"
    "        ivec4 c00 = fetch(s, t, ilod), c01 = fetch(s1, t, ilod), c10 = fetch(s, t1, ilod);\n"
    "        ivec4 c11 = fetch(s1, t1, ilod);\n"
    "        if (taps) {\n"
    "            int u = sf >> 4, v = tf >> 4;\n"
    "            g_tap[0] = combine_texture(c00, lod);\n"
    "            g_tap[1] = combine_texture(c01, lod);\n"
    "            g_tap[2] = combine_texture(c10, lod);\n"
    "            g_tap[3] = combine_texture(c11, lod);\n"
    "            g_w[0] = (16 - u) * (16 - v);\n"
    "            g_w[1] = u * (16 - v);\n"
    "            g_w[2] = (16 - u) * v;\n"
    "            g_w[3] = u * v;\n"
    "            g_taps = true;\n"
    "            return g_tap[(v >= 8 ? 2 : 0) + (u >= 8 ? 1 : 0)];\n"
    "        }\n"
    "        raw = bilinear(c00, c01, c10, c11, sf, tf);\n"
    "    }\n"
    "    return combine_texture(raw, lod);\n"
    "}\n"
    /* combine_color: false where chroma key or the alpha mask discards the pixel */
    "bool combine_color(ivec4 iter, ivec4 tx, int z12, float wf, out ivec4 outc) {\n"
    "    uint cp = u_cp;\n"
    "    ivec4 c0 = argb(u_color0), c1 = argb(u_color1), co, cl, bl, f, ad;\n"
    "    int rs = fld(cp, 0, 2), as = fld(cp, 2, 2), ls = fld(cp, 5, 2);\n"
    "    int ms = fld(cp, 10, 3), ams = fld(cp, 19, 3), adds = fld(cp, 14, 2);\n"
    "    outc = ivec4(0);\n"
    "    co = rs == 0 ? iter : rs == 1 ? tx : rs == 2 ? c1 : ivec4(0);\n"
    "    if (bit(u_fbz, 1) && co.rgb == argb(u_chromakey).rgb) return false;\n"
    "    co.a = as == 0 ? iter.a : as == 1 ? tx.a : as == 2 ? c1.a : 0;\n"
    "    if (bit(u_fbz, 13) && (co.a & 1) == 0) return false;\n"
    "    if (!bit(cp, 7)) cl = bit(cp, 4) ? c0 : iter;\n"
    "    else cl = (tx.a & 0x80) != 0 ? c0 : iter;\n"
    "    cl.a = ls == 1 ? c0.a : ls == 2 ? (clamped_z(z12) >> 8) : ls == 3 ? clamped_w(wf)\n"
    "         : iter.a;\n"
    "    bl = bit(cp, 8) ? ivec4(0) : co;\n"
    "    bl.a = bit(cp, 17) ? 0 : co.a;\n"
    "    if (bit(cp, 9) || bit(cp, 18)) {\n"
    "        ivec4 sub = bit(cp, 9) ? cl : ivec4(0);\n"
    "        sub.a = bit(cp, 18) ? cl.a : 0;\n"
    "        bl -= sub;\n"
    "    }\n"
    "    f = ms == 1 ? cl : ms == 2 ? ivec4(co.a) : ms == 3 ? ivec4(cl.a) : ms == 4 ? ivec4(tx.a)\n"
    "      : ms == 5 ? tx : ivec4(0);\n"
    "    f.a = (ams == 1 || ams == 3) ? cl.a : ams == 2 ? co.a : ams == 4 ? tx.a : 0;\n"
    "    if (!bit(cp, 13)) f.rgb ^= ivec3(0xFF);\n"
    "    if (!bit(cp, 22)) f.a ^= 0xFF;\n"
    "    ad = adds == 1 ? cl : adds == 2 ? ivec4(cl.a) : ivec4(0);\n"
    "    ad.a = fld(cp, 23, 2) != 0 ? cl.a : 0;\n"
    "    f += 1;\n"
    "    bl = clamp(((bl * f) >> 8) + ad, 0, 255);\n"
    "    if (bit(cp, 25)) bl.a ^= 0xFF;\n"
    "    if (bit(cp, 16)) bl.rgb ^= ivec3(0xFF);\n"
    "    outc = bl;\n"
    "    return true;\n"
    "}\n"
    /* depth_test: source against the destination's value, fbzMode bits 5 to 7 */
    "bool depth_test(int dest, int src) {\n"
    "    int fn = fld(u_fbz, 5, 3);\n"
    "    return fn == 1 ? src < dest : fn == 2 ? src == dest : fn == 3 ? src <= dest\n"
    "         : fn == 4 ? src > dest : fn == 5 ? src != dest : fn == 6 ? src >= dest : fn == 7;\n"
    "}\n"
    /* blend_factor: a factor code's four-lane scale; other is the destination (a source
     * factor) or the source (a destination factor); 15 is the source saturate */
    "ivec4 blend_factor(int code, ivec4 other, int sa, int da) {\n"
    "    return code == 1 ? ivec4(sa + 1) : code == 2 ? other + 1 : code == 3 ? ivec4(da + 1)\n"
    "         : code == 4 ? ivec4(256) : code == 5 ? ivec4(256 - sa) : code == 6 ? 256 - other\n"
    "         : code == 7 ? ivec4(256 - da) : code == 15 ? ivec4(min(sa, 256 - da) + 1)\n"
    "         : ivec4(0);\n"
    "}\n"
    /* alpha_blend (the shadow's: an undithered destination, so no dither subtraction) */
    "ivec4 alpha_blend(ivec4 color, ivec4 dst, int destdepth, ivec4 prefog) {\n"
    "    int sa = color.a, da = 0xFF;\n"
    "    dst.a = 0xFF;\n"
    "    if (bit(u_fbz, 18)) { da = destdepth; dst.a = destdepth; }\n"
    "    ivec4 ss = blend_factor(fld(u_alpha, 8, 4), dst, sa, da), ds;\n"
    "    ss.a = fld(u_alpha, 16, 4) == 4 ? 256 : 0;\n"
    "    int dc = fld(u_alpha, 12, 4);\n"
    "    ds = dc == 15 ? prefog + 1 : blend_factor(dc, color, sa, da);\n"
    "    ds.a = fld(u_alpha, 20, 4) == 4 ? 256 : 0;\n"
    "    return clamp((color * ss + dst * ds) >> 8, 0, 255);\n"
    "}\n"
    "bool alpha_test(int a, int ref) {\n"
    "    int fn = fld(u_alpha, 1, 3);\n"
    "    return fn == 1 ? a < ref : fn == 2 ? a == ref : fn == 3 ? a <= ref : fn == 4 ? a > ref\n"
    "         : fn == 5 ? a != ref : fn == 6 ? a >= ref : fn == 7;\n"
    "}\n"
    /* the smooth texture filter's key-aware bilinear (voodoo_pix.c's combine_taps, the same
     * integer arithmetic): every tap through combine_color and the alpha test, the discarded
     * ones left out, the sample drawn when the kept taps weigh at least 128 of 256, its colour
     * their mean by weight (the RGB also by alpha under a source-alpha or saturate blend) */
    "bool combine_taps(ivec4 iter, int z12, float wf, out ivec4 outc) {\n"
    "    ivec4 col[4];\n"
    "    bool ok[4];\n"
    "    int cov = 0, wsum = 0, sf = fld(u_alpha, 8, 4);\n"
    "    bool pm = bit(u_alpha, 4) && (sf == 1 || sf == 15);\n"
    "    ivec4 acc = ivec4(0);\n"
    "    outc = ivec4(0);\n"
    "    for (int i = 0; i < 4; i++) {\n"
    "        ok[i] = combine_color(iter, g_tap[i], z12, wf, col[i]) &&\n"
    "                (!bit(u_alpha, 0) || alpha_test(col[i].a, fld(u_alpha, 24, 8)));\n"
    "        if (ok[i]) cov += g_w[i];\n"
    "    }\n"
    "    if (cov < 128) return false;\n"
    "    for (int i = 0; i < 4; i++)\n"
    "        if (ok[i] && pm) wsum += g_w[i] * col[i].a;\n"
    "    if (wsum == 0) pm = false;\n"
    "    for (int i = 0; i < 4; i++) {\n"
    "        if (!ok[i]) continue;\n"
    "        int wc = pm ? g_w[i] * col[i].a : g_w[i];\n"
    "        if (!pm) wsum += wc;\n"
    "        acc.rgb += wc * col[i].rgb;\n"
    "        acc.a += g_w[i] * col[i].a;\n"
    "    }\n"
    "    outc.rgb = (acc.rgb + wsum / 2) / wsum;\n"
    "    outc.a = (acc.a + cov / 2) / cov;\n"
    "    return true;\n"
    "}\n"
    /* apply_fogging (the Voodoo 1's: no fog dither, no zones) */
    "ivec4 apply_fog(ivec4 color, int wfl, int z12, float wf, int itera) {\n"
    "    uint fog = u_fog;\n"
    "    ivec4 fc = argb(u_fogcolor);\n"
    "    if (bit(fog, 5)) {\n"
    "        if (!bit(fog, 2)) fc = clamp(fc + color, 0, 255);\n"
    "    } else {\n"
    "        int fogblend;\n"
    "        if (bit(fog, 1)) fc = ivec4(0);\n"
    "        if (!bit(fog, 2)) fc -= color;\n"
    "        int za = fld(fog, 3, 2);\n"
    "        if (za == 0) {\n"
    "            int d = wfl;\n"
    "            if (bit(u_fbz, 16)) d = clamp(d + sext16(u_zacolor), 0, 0xFFFF);\n"
    "            ivec2 e = ivec2(round(texelFetch(u_fogtab, ivec2(d >> 10, 0), 0).rg * 255.0));\n"
    "            fogblend = e.x + ((e.y * ((d >> 2) & 0xFF)) >> 10);\n"
    "        } else if (za == 1) {\n"
    "            fogblend = itera;\n"
    "        } else if (za == 2) {\n"
    "            fogblend = clamped_z(z12) >> 8;\n"
    "        } else {\n"
    "            fogblend = clamped_w(wf);\n"
    "        }\n"
    "        fogblend++;\n"
    "        fc = clamp((fc * fogblend) >> 8, 0, 255);\n"
    "        if (!bit(fog, 2)) fc = clamp(fc + color, 0, 255);\n"
    "    }\n"
    "    fc.a = color.a;\n"
    "    return fc;\n"
    "}\n"
    "void main() {\n"
    "    int x = int(gl_FragCoord.x) / u_scale, row = int(gl_FragCoord.y) / u_scale;\n"
    "    if (bit(u_fbz, 2) && bit(u_fbz, 12)) {\n"
    "        int i = ((row & 3) << 3) | (~x & 7);\n"
    "        if (((u_stipple >> uint(i)) & 1u) == 0u) discard;\n"
    "    }\n"
    "    ivec4 iter = ivec4(iter_clamp(v_col.r), iter_clamp(v_col.g), iter_clamp(v_col.b),\n"
    "                       iter_clamp(v_col.a));\n"
    "    int z12 = int(floor(clamp(v_zw.x, -524288.0, 524287.0)));\n"
    "    float wf = v_zw.y;\n"
    "    int wfl = wfloat(wf);\n"
    "    int dv = depthval(wfl, z12, v_zw.x);\n"
    "    ivec2 sp = ivec2(gl_FragCoord.xy);\n"
    "    int destdepth = 0;\n"
    "    if (u_dstread != 0 && u_hasaux != 0)\n"
    "        destdepth = int(texelFetch(u_dstaux, sp, 0).r) & 0xFFFF;\n"
    "    int zsrc = bit(u_fbz, 20) ? int(u_zacolor & 0xFFFFu) : dv;\n"
    "    if (u_fast == 0 && bit(u_fbz, 4) && !depth_test(destdepth, zsrc)) discard;\n"
    "    ivec4 tx = u_textured != 0 ? texel() : ivec4(0);\n"
    "    ivec4 color;\n"
    "    if (g_taps) {\n"
    "        if (!combine_taps(iter, z12, wf, color)) discard;\n"
    "    } else {\n"
    "        if (!combine_color(iter, tx, z12, wf, color)) discard;\n"
    "        if (bit(u_alpha, 0) && !alpha_test(color.a, fld(u_alpha, 24, 8))) discard;\n"
    "    }\n"
    "    ivec4 prefog = color;\n"
    "    if (bit(u_fog, 0)) color = apply_fog(color, wfl, z12, wf, iter.a);\n"
    "    if (u_fast == 0 && bit(u_alpha, 4)) {\n"
    "        ivec4 dst = ivec4(round(texelFetch(u_dst, sp, 0) * 255.0));\n"
    "        color = alpha_blend(color, dst, destdepth, prefog);\n"
    "    }\n"
    "    int auxv = bit(u_fbz, 18) ? color.a : dv;\n"
    "    o_color = vec4(color) / 255.0;\n" /* alpha: the source alpha GL's blend reads */
    "    o_aux = vec4(float(auxv), 0.0, 0.0, 0.0);\n"
    /* the depth attachment: the aux value written (exact as a float), or on the fast path the
     * depth test's source (gpu.c makes them the same whenever the depth is written) */
    "    gl_FragDepth = float(u_fast != 0 && bit(u_fbz, 4) ? zsrc : auxv) * (1.0 / 65536.0);\n"
    "}\n";

static const char LFB_VS[] =
    "uniform vec2 u_size;\n"
    "uniform vec4 u_rect;\n" /* x0, y0, x1, y1: the quad's corners by gl_VertexID (a strip) */
    "void main() {\n"
    "    vec2 p = vec2((gl_VertexID & 1) != 0 ? u_rect.z : u_rect.x,\n"
    "                  (gl_VertexID & 2) != 0 ? u_rect.w : u_rect.y);\n"
    "    gl_Position = vec4(p / u_size * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

/* The raw LFB pixels' program. Under the backdrop upscale (u_up, colour only) a sample's colour
 * is its pixel's after voodoo_upscale.c's edge rules (modelled on xBR level 2, the same
 * distance, thresholds and corner tests), each detected edge's line (x + y = 3/2, x + 2y = 2,
 * 2x + y = 2 in the pixel's square, turned to the corner) drawn at the sample's own position
 * with a ramp one sample wide across it, so the picture is resolved at the target's scale
 * whatever it is. Only the pixels written in this flush's rectangle count as neighbours (the
 * staging texture keeps older pixels outside it); any other neighbour is the pixel itself, so
 * no edge is found against it. SMOOTH (u_up 2) reads the pixels the pre-filter (DF_FS) smoothed
 * by the window's dither filter's rule (the backdrop art is 16-bit, and its rounding shows as
 * one-step grain once magnified), takes steps under about 25 levels of luma as one colour, and
 * mixes the base over a step of up to four times that, so the art's texture noise makes few
 * edges and smooth gradients: in frame 3790's backdrop the corners the rules call edges fall
 * from 9,270 to 3,261, the weak ones (under about 50 levels) from 8,312 to 2,352 and the strong
 * ones kept (909 against 958). A threshold of 2,400 (no weak edge left) let the art's own
 * anti-aliased outlines fall back to blocks. */
static const char LFB_FS[] =
    "layout(location = 0) out vec4 o_color;\n"
    "layout(location = 1) out vec4 o_aux;\n"
    "uniform int u_scale, u_aux, u_up;\n"
    "uniform vec4 u_rect;\n"
    "uniform sampler2D u_src;\n"
    "vec4 g_c[25];\n"  /* the 5 x 5 neighbourhood, (dy + 2) * 5 + dx + 2 */
    "ivec3 g_y[25];\n" /* their luma and colour differences */
    "ivec3 yuv(vec4 c) {\n"
    "    ivec3 v = ivec3(round(c.rgb * 255.0));\n"
    "    int y = (77 * v.r + 150 * v.g + 29 * v.b + 128) >> 8;\n"
    "    return ivec3(y, v.b - y, v.r - y);\n"
    "}\n"
    "int dist(ivec3 p, ivec3 q) { ivec3 d = abs(p - q); return 48 * d.x + 7 * d.y + 6 * d.z; }\n"
    /* the distance under which two pixels are one colour to the edge rules: sharp's (as the
     * texture upscaler's), or under smooth one about a 25-level luma step; the base mixes over
     * four times it (2,400 and 4,800, written out below so sharp's arithmetic is unchanged) */
    "int g_eq = 600;\n"
    "bool eqc(ivec3 p, ivec3 q) { return dist(p, q) < g_eq; }\n"
    /* the actual offset of canonical offset d for corner r (r 0 the bottom-right corner, then
     * bottom-left, top-left, top-right), and a canonical position from an actual one */
    "ivec2 rot(int r, ivec2 d) {\n"
    "    return r == 0 ? d : r == 1 ? ivec2(-d.y, d.x) : r == 2 ? -d : ivec2(d.y, -d.x);\n"
    "}\n"
    "vec2 unrot(int r, vec2 a) {\n"
    "    return r == 0 ? a : r == 1 ? vec2(a.y, -a.x) : r == 2 ? -a : vec2(-a.y, a.x);\n"
    "}\n"
    "int at(int r, int u, int v) { ivec2 d = rot(r, ivec2(u, v)); return (d.y + 2) * 5 + d.x + 2; }\n"
    "ivec3 Y(int r, int u, int v) { return g_y[at(r, u, v)]; }\n"
    "float ramp(float d, float w) { return clamp(d / w + 0.5, 0.0, 1.0); }\n"
    "vec4 upscale(vec4 e, ivec2 p, vec2 pos) {\n"
    "    ivec4 rc = ivec4(u_rect + 0.5) / u_scale;\n"
    "    if (u_up == 2) g_eq = 1200;\n"
    "    for (int j = 0; j < 25; j++) {\n"
    "        ivec2 q = p + ivec2(j % 5 - 2, j / 5 - 2);\n"
    "        vec4 c = e;\n"
    "        if (q.x >= rc.x && q.y >= rc.y && q.x < rc.z && q.y < rc.w) {\n"
    "            vec4 t = texelFetch(u_src, q, 0);\n"
    "            if (t.a != 0.0) c = t;\n"
    "        }\n"
    "        g_c[j] = c;\n"
    "        g_y[j] = yuv(c);\n"
    "    }\n"
    /* the edge-aware bilinear base (voodoo_upscale.c's base): the pixel and its three
     * neighbours toward the sample, each neighbour's weight cut by its colour distance */
    "    vec2 o = pos - 0.5, f = abs(o);\n"
    "    int sx = o.x < 0.0 ? -1 : 1, sy = o.y < 0.0 ? -5 : 5;\n"
    "    int nq[3] = int[3](12 + sx, 12 + sy, 12 + sx + sy);\n"
    "    float wq[3] = float[3](f.x * (1.0 - f.y), (1.0 - f.x) * f.y, f.x * f.y);\n"
    "    vec4 col = e;\n"
    "    if (u_up == 2) {\n"
    "        for (int q = 0; q < 3; q++) {\n"
    "            float s = wq[q] * max(0.0, float(4800 - dist(g_y[12], g_y[nq[q]]))) / 4800.0;\n"
    "            col += s * (g_c[nq[q]] - e);\n"
    "        }\n"
    "    } else {\n"
    "        for (int q = 0; q < 3; q++) {\n"
    "            float s = wq[q] * max(0.0, float(2400 - dist(g_y[12], g_y[nq[q]]))) / 2400.0;\n"
    "            col += s * (g_c[nq[q]] - e);\n"
    "        }\n"
    "    }\n"
    "    float h = 1.0 / float(u_scale);\n"
    "    for (int r = 0; r < 4; r++) {\n"
    "        ivec3 E = Y(r, 0, 0), F = Y(r, 1, 0), H = Y(r, 0, 1), I = Y(r, 1, 1);\n"
    "        ivec3 B = Y(r, 0, -1), D = Y(r, -1, 0), C = Y(r, 1, -1), G = Y(r, -1, 1);\n"
    "        ivec3 F4 = Y(r, 2, 0), I4 = Y(r, 2, 1), H5 = Y(r, 0, 2), I5 = Y(r, 1, 2);\n"
    "        int de = dist(E, C) + dist(E, G) + dist(I, F4) + dist(I, H5) + 4 * dist(H, F);\n"
    "        int di = dist(H, D) + dist(H, I5) + dist(F, I4) + dist(F, B) + 4 * dist(E, I);\n"
    "        bool edge = de < di && !eqc(E, F) && !eqc(E, H) &&\n"
    "                    ((!eqc(F, B) && !eqc(H, D)) || (eqc(E, I) && !eqc(F, I4) && !eqc(H, I5))\n"
    "                     || eqc(E, G) || eqc(E, C));\n"
    "        if (!edge) continue;\n"
    "        bool sh = 2 * dist(F, G) <= dist(H, C) && !eqc(E, G) && !eqc(D, G);\n"
    "        bool st = dist(F, G) >= 2 * dist(H, C) && !eqc(E, C) && !eqc(B, C);\n"
    "        vec4 nb = dist(E, F) <= dist(E, H) ? g_c[at(r, 1, 0)] : g_c[at(r, 0, 1)];\n"
    "        vec2 q = unrot(r, pos - 0.5) + 0.5;\n"
    "        float cv;\n"
    "        if (sh || st)\n"
    "            cv = max(sh ? ramp(q.x + 2.0 * q.y - 2.0, 3.0 * h) : 0.0,\n"
    "                     st ? ramp(2.0 * q.x + q.y - 2.0, 3.0 * h) : 0.0);\n"
    "        else\n"
    "            cv = ramp(q.x + q.y - 1.5, 2.0 * h);\n"
    "        col = mix(col, nb, cv);\n"
    "    }\n"
    "    return col;\n"
    "}\n"
    "void main() {\n"
    "    ivec2 f = ivec2(gl_FragCoord.xy), p = f / u_scale;\n"
    "    vec4 t = texelFetch(u_src, p, 0);\n"
    "    if ((u_aux == 0 ? t.a : t.g) == 0.0) discard;\n"
    "    if (u_aux == 0 && u_up != 0)\n"
    "        t = upscale(t, p, (vec2(f - p * u_scale) + 0.5) / float(u_scale));\n"
    "    o_color = vec4(t.rgb, 0.0);\n"
    "    o_aux = vec4(t.r, 0.0, 0.0, 0.0);\n"
    "    gl_FragDepth = t.r * (1.0 / 65536.0);\n" /* the aux blit keeps the depth in step */
    "}\n";

/* The smooth backdrop's pre-filter (gpu.c's lfb_flush, before the LFB program under
 * VHD_BD_SMOOTH): dither_filter.c's rule (its constants, dither_filter.h) on the 1x staging over
 * the flush's rectangle (u_rect, in pixels; the vertex shader is LFB_VS's quad at 1x): each
 * written pixel's channels the 1 2 1 / 2 4 2 / 1 2 1 weighted mean of its written neighbours
 * within the threshold of it, the unwritten pixels left unwritten (alpha 0). The staging holds
 * the 565 colour expanded, where green's step is 4 levels and not the 8 of the window's pens the
 * threshold is written for, so green's threshold is half: 1.5 steps in every channel. */
static const char DF_FS[] =
    "layout(location = 0) out vec4 o_color;\n"
    "uniform vec4 u_rect;\n"
    "uniform sampler2D u_src;\n"
    "const int DF_THRESH = " STR(DITHER_FILTER_THRESH) ";\n"
    "void main() {\n"
    "    ivec2 p = ivec2(gl_FragCoord.xy);\n"
    "    ivec4 rc = ivec4(u_rect + 0.5);\n"
    "    vec4 c = texelFetch(u_src, p, 0);\n"
    "    if (c.a == 0.0) { o_color = vec4(0.0); return; }\n"
    "    ivec3 v = ivec3(round(c.rgb * 255.0)), s = ivec3(0), w = ivec3(0);\n"
    "    ivec3 th = ivec3(DF_THRESH, DF_THRESH / 2, DF_THRESH);\n"
    "    for (int dy = -1; dy <= 1; dy++)\n"
    "        for (int dx = -1; dx <= 1; dx++) {\n"
    "            ivec2 q = p + ivec2(dx, dy);\n"
    "            if (q.x < rc.x || q.y < rc.y || q.x >= rc.z || q.y >= rc.w) continue;\n"
    "            vec4 t = texelFetch(u_src, q, 0);\n"
    "            if (t.a == 0.0) continue;\n"
    "            ivec3 n = ivec3(round(t.rgb * 255.0));\n"
    "            ivec3 in3 = ivec3(lessThanEqual(abs(n - v), th));\n"
    "            int k = (2 - abs(dx)) * (2 - abs(dy));\n"
    "            s += in3 * k * n;\n"
    "            w += in3 * k;\n"
    "        }\n"
    "    o_color = vec4(vec3((s + w / 2) / w) / 255.0, 1.0);\n"
    "}\n";

static const char *const DF_NAMES[O_COUNT] = {"u_size", "u_rect", "u_read", "u_src", "u_lut"};

/* The output pass: the displayed target's samples through the clut's pens (voodoo_screen_hd's
 * rule, the 256 x 1 LUT's texel v holding the pens of channel value v in r, g and b); a sample
 * past the readable part (u_read, in samples) is value 0, as the CPU renderer's outside the
 * card's memory. The vertex shader is LFB_VS's quad. */
static const char OUT_FS[] =
    "layout(location = 0) out vec4 o_color;\n"
    "uniform vec2 u_read;\n"
    "uniform sampler2D u_src, u_lut;\n"
    "void main() {\n"
    "    ivec2 p = ivec2(gl_FragCoord.xy);\n"
    "    ivec3 c = ivec3(0);\n"
    "    if (float(p.x) < u_read.x && float(p.y) < u_read.y)\n"
    "        c = ivec3(texelFetch(u_src, p, 0).rgb * 255.0 + 0.5);\n"
    "    o_color = vec4(texelFetch(u_lut, ivec2(c.r, 0), 0).r, texelFetch(u_lut, ivec2(c.g, 0), 0).g,\n"
    "                   texelFetch(u_lut, ivec2(c.b, 0), 0).b, 0.0);\n"
    "}\n";

static const char *const OUT_NAMES[O_COUNT] = {"u_size", "u_rect", "u_read", "u_src", "u_lut"};

static const char *const NAMES[U_COUNT] = {
    "u_size",      "u_scale",      "u_fbz",       "u_cp",         "u_alpha",    "u_fog",
    "u_zacolor",   "u_color0",     "u_color1",    "u_chromakey",  "u_fogcolor", "u_stipple",
    "u_textured",  "u_texon",      "u_sendcfg",   "u_texmode",    "u_lodbase",  "u_lodmin",
    "u_lodmax",    "u_lodbias",    "u_lodmask",   "u_wmask",      "u_hmask",    "u_detailmax",
    "u_detailbias", "u_detailscale", "u_level0",  "u_level1",     "u_tex",      "u_fogtab",
    "u_hasaux",    "u_dstread",    "u_dst",       "u_dstaux",   "u_fast",     "u_smooth",
    "u_upk",       "u_uptex",      "u_vtx",
};

static const char *const LFB_NAMES[B_COUNT] = {"u_size", "u_scale", "u_aux", "u_src", "u_rect",
                                               "u_up"};

static GLuint compile(GLenum kind, const char *glsl, const char *body, char *err, size_t errlen)
{
    const GLchar *src[3] = {glsl, "\n", body};
    GLuint sh = gl.CreateShader(kind);
    GLint ok = 0;
    char log[512] = "";
    if (!sh) {
        snprintf(err, errlen, "cannot create a shader");
        return 0;
    }
    gl.ShaderSource(sh, 3, src, NULL);
    gl.CompileShader(sh);
    gl.GetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        gl.GetShaderInfoLog(sh, (GLsizei)sizeof log, NULL, log);
        snprintf(err, errlen, "the %s shader does not compile: %s",
                 kind == GL_VERTEX_SHADER ? "vertex" : "fragment", log);
        gl.DeleteShader(sh);
        return 0;
    }
    return sh;
}

/* A program of vertex source vsrc and fragment source fsrc, with the n uniform locations of
 * names in loc; 0 with the reason. */
static GLuint link(const char *glsl, const char *vsrc, const char *fsrc, const char *const *names,
                   int n, GLint *loc, char *err, size_t errlen)
{
    GLuint vs, fs, prog;
    GLint ok = 0;
    char log[512] = "";
    vs = compile(GL_VERTEX_SHADER, glsl, vsrc, err, errlen);
    if (!vs)
        return 0;
    fs = compile(GL_FRAGMENT_SHADER, glsl, fsrc, err, errlen);
    if (!fs) {
        gl.DeleteShader(vs);
        return 0;
    }
    prog = gl.CreateProgram();
    gl.AttachShader(prog, vs);
    gl.AttachShader(prog, fs);
    gl.LinkProgram(prog);
    gl.DeleteShader(vs); /* freed with the program */
    gl.DeleteShader(fs);
    gl.GetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        gl.GetProgramInfoLog(prog, (GLsizei)sizeof log, NULL, log);
        snprintf(err, errlen, "the shader program does not link: %s", log);
        gl.DeleteProgram(prog);
        return 0;
    }
    for (int i = 0; i < n; i++)
        loc[i] = gl.GetUniformLocation(prog, names[i]);
    gl.UseProgram(prog);
    return prog;
}

GLuint shaders_build(const char *glsl, GLint loc[U_COUNT], char *err, size_t errlen)
{
    GLuint prog = link(glsl, VS, FS, NAMES, U_COUNT, loc, err, errlen);
    if (!prog)
        return 0;
    gl.Uniform1i(loc[U_TEX], 0);
    gl.Uniform1i(loc[U_FOGTAB], 1);
    gl.Uniform1i(loc[U_DST], 2);
    gl.Uniform1i(loc[U_DSTAUX], 3);
    gl.Uniform1i(loc[U_UPTEX], 4);
    return prog;
}

GLuint shaders_build_lfb(const char *glsl, GLint loc[B_COUNT], char *err, size_t errlen)
{
    GLuint prog = link(glsl, LFB_VS, LFB_FS, LFB_NAMES, B_COUNT, loc, err, errlen);
    if (!prog)
        return 0;
    gl.Uniform1i(loc[B_SRC], 0);
    return prog;
}

GLuint shaders_build_dfilter(const char *glsl, GLint loc[O_COUNT], char *err, size_t errlen)
{
    GLuint prog = link(glsl, LFB_VS, DF_FS, DF_NAMES, O_COUNT, loc, err, errlen);
    if (!prog)
        return 0;
    gl.Uniform1i(loc[O_SRC], 0);
    return prog;
}

GLuint shaders_build_out(const char *glsl, GLint loc[O_COUNT], char *err, size_t errlen)
{
    GLuint prog = link(glsl, LFB_VS, OUT_FS, OUT_NAMES, O_COUNT, loc, err, errlen);
    if (!prog)
        return 0;
    gl.Uniform1i(loc[O_SRC], 0);
    gl.Uniform1i(loc[O_LUT], 1);
    return prog;
}

/* The LOD probe's fragment shader: one texelFetch whose level alternates between the
 * neighbours of every 2 x 2 quad (a checkerboard), each fragment's coordinates in range for
 * its own level only (level 0 is 4 x 4, level 1 2 x 2): the uber-shader's texel() form, one
 * call site with a per-fragment level. */
static const char LODPROBE_FS[] =
    "layout(location = 0) out vec4 o_color;\n"
    "uniform sampler2D u_src;\n"
    "void main() {\n"
    "    ivec2 p = ivec2(gl_FragCoord.xy);\n"
    "    int lv = (p.x ^ p.y) & 1;\n"
    "    o_color = texelFetch(u_src, lv == 0 ? ivec2(3, 3) : ivec2(1, 1), lv);\n"
    "}\n";

static const char *const LODPROBE_NAMES[O_COUNT] = {"u_size", "u_rect", "u_read", "u_src",
                                                    "u_lut"};

GLuint shaders_build_lodprobe(const char *glsl, GLint loc[O_COUNT], char *err, size_t errlen)
{
    GLuint prog = link(glsl, LFB_VS, LODPROBE_FS, LODPROBE_NAMES, O_COUNT, loc, err, errlen);
    if (!prog)
        return 0;
    gl.Uniform1i(loc[O_SRC], 0);
    return prog;
}
