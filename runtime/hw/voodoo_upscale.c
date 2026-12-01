/* voodoo_upscale.c: the ENHANCED renderers' texture upscaler (display only, TEXTURE UPSCALE):
 * an edge-directed magnifier run once per texture as it is cached, before its texels are
 * sampled, and the CPU renderer's cache of the upscaled textures (hw.h).
 *
 * The upscaler (tex_upscale) is written for this project. Its edge rules are modelled on
 * Hyllian's xBR, level 2 (the published description of the algorithm: a weighted colour
 * distance along the two diagonals of each pixel corner decides whether an edge runs through
 * that corner; neighbour tests pick a 45-degree, shallow or steep edge), but the code, the
 * distance, the thresholds and the way the result is drawn are this file's own: each edge is
 * a straight line through the corner (x + y = 3/2, x + 2y = 2 or 2x + y = 2 in the pixel's own
 * unit square, y down, the corner at (1, 1)), and every output texel takes the fraction of its
 * area past the line (a 16 x 16 point count, so exact to 1/256) of the neighbour's colour.
 * Under the edges is an edge-aware bilinear base (base()): the texel mixed with its neighbours
 * toward each output texel as bilinear filtering would, a neighbour's weight cut by its colour
 * distance, so gradients stay smooth (the game's textures are mostly rendered art, not pixel
 * art, and a pure pixel-art magnifier would turn them into flat blocks) while strong edges stay
 * for the edge rules. Nothing of xBRZ (GPL-3) is used.
 *
 * What it keeps, so the renderers' discard rules still hold on the result:
 *   - A texel the draw would key away (classes: the chroma key's colour where the draw keys
 *     the texture's colour, or alpha bit 0 clear under the alpha mask on the texture's alpha) is
 *     never mixed with the others: between the two classes an output texel is one or the other
 *     whole (the larger area), its colour copied exactly, so a keyed output texel still matches
 *     the key bit for bit and an opaque one carries no trace of the key colour. A texel the
 *     draw's alpha test fails (where it tests the texture's alpha) is keyed the same way, so a
 *     tested-away halo never tints the sprite's edge. Within the
 *     opaque class colours mix with their alpha as weight (premultiplied), so the RGB of a
 *     transparent texel (alpha 0, which the alpha test or blend hides) never tints its
 *     neighbours; the alpha itself mixes, so an alpha-tested edge follows the smoothed shape.
 *     A mixed texel never becomes a keyed one by accident (its RGB equal to the key, or its
 *     alpha bit 0 clear under the mask): it then takes the larger contributor instead.
 *   - A flat area stays flat: a texel whose neighbours are its own colour and with no edge
 *     through any of its corners is the source texel, in every output texel, exactly.
 *   - The neighbourhood wraps or clamps as the texture is addressed (textureMode bits 6, 7).
 *
 * All integer: the GPU backend's texture cache and the CPU renderer's run the same function on
 * the same decoded level, so both renderers sample the same upscaled texels.
 */
#include <stdlib.h>
#include <string.h>

#include "hw.h"

#define DIST_CLASS 32768 /* any two texels of different classes: past every colour distance */
#define EQ_LIMIT 600     /* below this the distance calls two texels the same colour */
#define MAX_N 4

struct tpx {
    int32_t y, u, v, a;
    int cls;
};

/* The alpha test's function (alphaMode bits 1 to 3) on alpha a against ref. */
static int alpha_pass(uint32_t fn, uint32_t a, uint32_t ref)
{
    switch (fn) {
    case 1: return a < ref;
    case 2: return a == ref;
    case 3: return a <= ref;
    case 4: return a > ref;
    case 5: return a != ref;
    case 6: return a >= ref;
    case 7: return 1;
    default: return 0;
    }
}

static int is_keyed(const struct tex_up_keying *k, const uint8_t *p)
{
    if (k->chroma && ((uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2]) == k->key)
        return 1;
    if (k->atest && !alpha_pass(k->afunc, p[3], k->aref))
        return 1;
    return k->amask && !(p[3] & 1u);
}

/* A texel's luma and two colour differences of its alpha-premultiplied RGB, its alpha and its
 * class. */
static void prep(const struct tex_up_keying *k, const uint8_t *p, struct tpx *o)
{
    int32_t a = p[3];
    int32_t r = (p[0] * a + 127) / 255, g = (p[1] * a + 127) / 255, b = (p[2] * a + 127) / 255;
    o->y = (77 * r + 150 * g + 29 * b + 128) >> 8;
    o->u = b - o->y;
    o->v = r - o->y;
    o->a = a;
    o->cls = is_keyed(k, p);
}

static int32_t iabs(int32_t v)
{
    return v < 0 ? -v : v;
}

/* The colour distance: luma first, the colour differences and the alpha after. */
static int32_t dist(const struct tpx *p, const struct tpx *q)
{
    if (p->cls != q->cls)
        return DIST_CLASS;
    if (p->cls)
        return 0;
    return 48 * iabs(p->y - q->y) + 7 * iabs(p->u - q->u) + 6 * iabs(p->v - q->v) +
           24 * iabs(p->a - q->a);
}

static int eq(const struct tpx *p, const struct tpx *q)
{
    return dist(p, q) < EQ_LIMIT;
}

/* The coverage tables: for an n-times output, the share (0 to 256) of output texel (i, j) of a
 * source texel past each edge line, in the canonical (bottom-right) corner. 0: x + y > 3/2
 * (45 degrees), 1: x + 2y > 2 (shallow), 2: 2x + y > 2 (steep), 3: past either of 1 and 2. */
static void coverage(int n, uint16_t cov[4][MAX_N * MAX_N])
{
    for (int j = 0; j < n; j++)
        for (int i = 0; i < n; i++) {
            int c[4] = {0, 0, 0, 0};
            for (int b = 0; b < 16; b++)
                for (int a = 0; a < 16; a++) {
                    /* the point in units of 1 / (32n) of the source texel (odd coordinates: the
                     * centres of a 16 x 16 grid in the output texel); a point on a line is not
                     * past it */
                    int X = 32 * i + 2 * a + 1, Y = 32 * j + 2 * b + 1;
                    int s = X + 2 * Y > 64 * n, t = 2 * X + Y > 64 * n;
                    c[0] += X + Y > 48 * n;
                    c[1] += s;
                    c[2] += t;
                    c[3] += s || t;
                }
            for (int k = 0; k < 4; k++)
                cov[k][j * n + i] = (uint16_t)c[k];
        }
}

/* Output texel o moved c / 256 of the way to p (the corner's neighbour), as the top explains. */
static void blend(uint8_t *o, const uint8_t *p, int32_t c, const struct tex_up_keying *k)
{
    int ko = is_keyed(k, o), kp = is_keyed(k, p);
    uint8_t m[4];
    int32_t wo, wp, sum;
    if (c <= 0)
        return;
    if (ko || kp) {
        if (!(ko && kp) && c >= 128)
            memcpy(o, p, 4);
        return;
    }
    wo = (256 - c) * o[3];
    wp = c * p[3];
    sum = wo + wp;
    for (int i = 0; i < 3; i++)
        m[i] = sum ? (uint8_t)((o[i] * wo + p[i] * wp + sum / 2) / sum) : (c >= 128 ? p[i] : o[i]);
    m[3] = (uint8_t)((o[3] * (256 - c) + p[3] * c + 128) >> 8);
    if (k->amask)
        m[3] |= 1u;
    if (is_keyed(k, m)) { /* the key's colour by chance: the larger contributor instead */
        if (c >= 128)
            memcpy(o, p, 4);
        return;
    }
    memcpy(o, m, 4);
}

static int wrap_at(int a, int n, uint32_t clamp)
{
    if (clamp)
        return a < 0 ? 0 : a >= n ? n - 1 : a;
    return ((a % n) + n) % n;
}

/* The base of output texel (i, j) of source texel (x, y), before the edges: the bilinear mean
 * of the texel and its three neighbours toward the output texel's centre, each neighbour's
 * weight cut by its colour distance from the texel (linearly, to nothing at SMOOTH_LIMIT, and
 * nothing at all from another class), the weight it loses left to the texel. A gradient so
 * comes out as smooth as the card's own bilinear filter would draw it, where a pixel-art
 * magnifier alone would leave a flat block per texel; a strong edge is left to the edge rules,
 * unblurred. A keyed texel is its own colour exactly. Alpha-premultiplied, in 64 bits. */
#define SMOOTH_LIMIT 2400
static void base(const uint8_t *src, const struct tpx *px, int w, int h, int x, int y, int n,
                 int i, int j, const struct tex_up_keying *k, uint8_t *o)
{
    const uint8_t *e = src + 4 * (y * w + x);
    int a = 2 * i - (n - 1), b = 2 * j - (n - 1), fa = a < 0 ? -a : a, fb = b < 0 ? -b : b;
    int nx = wrap_at(x + (a < 0 ? -1 : 1), w, k->clamp_s);
    int ny = wrap_at(y + (b < 0 ? -1 : 1), h, k->clamp_t), m2 = 2 * n;
    int idx[4] = {y * w + x, y * w + nx, ny * w + x, ny * w + nx};
    int64_t wt[4] = {(int64_t)(m2 - fa) * (m2 - fb), (int64_t)fa * (m2 - fb),
                     (int64_t)(m2 - fa) * fb, (int64_t)fa * fb};
    int64_t ws = 0, wa = 0, c[3] = {0, 0, 0};
    uint8_t m[4];
    if (px[idx[0]].cls) {
        memcpy(o, e, 4);
        return;
    }
    wt[0] *= SMOOTH_LIMIT;
    for (int q = 1; q < 4; q++) {
        int32_t d = dist(&px[idx[0]], &px[idx[q]]), s = d >= SMOOTH_LIMIT ? 0 : SMOOTH_LIMIT - d;
        wt[0] += wt[q] * (SMOOTH_LIMIT - s);
        wt[q] *= s;
    }
    for (int q = 0; q < 4; q++) {
        const uint8_t *p = src + 4 * idx[q];
        ws += wt[q];
        wa += wt[q] * p[3];
        for (int ch = 0; ch < 3; ch++)
            c[ch] += wt[q] * p[3] * p[ch];
    }
    for (int ch = 0; ch < 3; ch++)
        m[ch] = wa ? (uint8_t)((c[ch] + wa / 2) / wa) : e[ch];
    m[3] = (uint8_t)((wa + ws / 2) / ws);
    if (k->amask)
        m[3] |= 1u;
    memcpy(o, is_keyed(k, m) ? e : m, 4);
}

int tex_upscale(const uint8_t *src, int w, int h, int n, const struct tex_up_keying *k,
                uint8_t *dst)
{
    static const int ROT[4][4] = {{1, 0, 0, 1}, {0, -1, 1, 0}, {-1, 0, 0, -1}, {0, 1, -1, 0}};
    uint16_t cov[4][MAX_N * MAX_N];
    struct tpx *px;
    int W;
    if (n != 2 && n != 4)
        return -1;
    if (w < 1 || h < 1 || w > 256 || h > 256)
        return -1;
    px = malloc((size_t)w * (size_t)h * sizeof *px);
    if (!px)
        return -1;
    for (int i = 0; i < w * h; i++)
        prep(k, src + 4 * i, &px[i]);
    coverage(n, cov);
    W = w * n;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            for (int j = 0; j < n; j++)
                for (int i = 0; i < n; i++)
                    base(src, px, w, h, x, y, n, i, j, k,
                         dst + 4 * ((size_t)(y * n + j) * (size_t)W + (size_t)(x * n + i)));
            for (int r = 0; r < 4; r++) {
                /* the corner turned to the canonical bottom-right one: canonical offset (u, v)
                 * is the actual offset (ROT[r][0] u + ROT[r][1] v, ROT[r][2] u + ROT[r][3] v) */
                const struct tpx *nb[5][5];
                const uint8_t *pc;
                int32_t de, di;
                int edge, shallow, steep, type;
                for (int v = -2; v <= 2; v++)
                    for (int u = -2; u <= 2; u++) {
                        int ax = wrap_at(x + ROT[r][0] * u + ROT[r][1] * v, w, k->clamp_s);
                        int ay = wrap_at(y + ROT[r][2] * u + ROT[r][3] * v, h, k->clamp_t);
                        nb[v + 2][u + 2] = &px[ay * w + ax];
                    }
#define P(u, v) nb[(v) + 2][(u) + 2]
                {
                    const struct tpx *E = P(0, 0), *F = P(1, 0), *H = P(0, 1), *I = P(1, 1);
                    const struct tpx *B = P(0, -1), *D = P(-1, 0), *C = P(1, -1), *G = P(-1, 1);
                    const struct tpx *F4 = P(2, 0), *I4 = P(2, 1), *H5 = P(0, 2), *I5 = P(1, 2);
                    /* an edge along F-H (E against I across it) or along E-I */
                    de = dist(E, C) + dist(E, G) + dist(I, F4) + dist(I, H5) + 4 * dist(H, F);
                    di = dist(H, D) + dist(H, I5) + dist(F, I4) + dist(F, B) + 4 * dist(E, I);
                    edge = de < di && !eq(E, F) && !eq(E, H) &&
                           ((!eq(F, B) && !eq(H, D)) || (eq(E, I) && !eq(F, I4) && !eq(H, I5)) ||
                            eq(E, G) || eq(E, C));
                    if (!edge)
                        continue;
                    shallow = 2 * dist(F, G) <= dist(H, C) && !eq(E, G) && !eq(D, G);
                    steep = dist(F, G) >= 2 * dist(H, C) && !eq(E, C) && !eq(B, C);
                    type = shallow && steep ? 3 : shallow ? 1 : steep ? 2 : 0;
                    {
                        /* the neighbour the corner takes: the nearer in colour of F and H */
                        int fx = dist(E, F) <= dist(E, H);
                        int pu = fx ? 1 : 0, pv = fx ? 0 : 1;
                        int ax = wrap_at(x + ROT[r][0] * pu + ROT[r][1] * pv, w, k->clamp_s);
                        int ay = wrap_at(y + ROT[r][2] * pu + ROT[r][3] * pv, h, k->clamp_t);
                        pc = src + 4 * (ay * w + ax);
                    }
                }
#undef P
                for (int j = 0; j < n; j++)
                    for (int i = 0; i < n; i++) {
                        /* actual output texel (i, j) in the canonical frame: centred odd
                         * coordinates a = 2i - (n - 1), turned back by the inverse rotation */
                        int a = 2 * i - (n - 1), b = 2 * j - (n - 1);
                        int ca = ROT[r][0] * a + ROT[r][2] * b, cb = ROT[r][1] * a + ROT[r][3] * b;
                        int ci = (ca + n - 1) / 2, cj = (cb + n - 1) / 2;
                        uint8_t *o =
                            dst + 4 * ((size_t)(y * n + j) * (size_t)W + (size_t)(x * n + i));
                        blend(o, pc, cov[type][cj * n + ci], k);
                    }
            }
        }
    free(px);
    return 0;
}

void tex_up_keying_of(const struct tmu_snapshot *s, const struct pix_modes *m,
                      struct tex_up_keying *k)
{
    memset(k, 0, sizeof *k);
    /* the chroma key compares the colour-combine's other input; the texture's when its RGB
     * select is 1; the alpha mask likewise the texture's alpha when the alpha select is 1 */
    if (m) {
        k->chroma = (m->fbz & 0x2u) && (m->cp & 3u) == 1u;
        k->key = k->chroma ? m->chromakey & 0xFFFFFFu : 0;
        k->amask = (m->fbz & 0x2000u) && ((m->cp >> 2) & 3u) == 1u;
        /* the alpha test likewise, where the alpha it tests is the texture's */
        k->atest = (m->alpha & 1u) && ((m->cp >> 2) & 3u) == 1u;
        k->afunc = k->atest ? (m->alpha >> 1) & 7u : 0;
        k->aref = k->atest ? (m->alpha >> 24) & 0xFFu : 0;
    }
    k->clamp_s = (s->texmode >> 6) & 1u;
    k->clamp_t = (s->texmode >> 7) & 1u;
}

int tex_up_base_level(const struct tmu_snapshot *s)
{
    uint32_t lo = ((s->tlod >> 0) & 0x3Fu) >> 2, hi = ((s->tlod >> 6) & 0x3Fu) >> 2;
    lo = lo < hi ? lo : hi;
    return lo > 8 ? 8 : (int)lo;
}

/* --- the CPU renderer's cache of upscaled textures ----------------------------------------- */

#define VUP_ENTRIES 64
#define VUP_BUDGET (96u << 20) /* bytes of upscaled texels held at most */
#define PAGE_SHIFT 6
#define PAGES (TMU_TEX_BYTES >> PAGE_SHIFT)

struct vup_key {
    uint32_t base[4];
    uint32_t tlod, format, lod, n;
    uint64_t tables;
    struct tex_up_keying keying;
};

struct vup_entry {
    struct vup_key k;
    int used, ok;            /* the slot holds a key; the key's texture could be upscaled */
    uint64_t checked, last;  /* the cache's generation when checked; its use stamp */
    uint32_t range[2];
    size_t bytes;
    uint8_t *buf;
    struct tmu_up up;
};

struct vup_cache {
    uint64_t gen, tick;
    uint64_t *page_gen;
    size_t bytes;
    uint8_t *stage;
    unsigned long builds;
    struct vup_entry e[VUP_ENTRIES];
};

static uint64_t fnv(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * 0x100000001B3ull;
    return h;
}

struct vup_cache *vup_new(void)
{
    struct vup_cache *c = calloc(1, sizeof *c);
    if (!c)
        return NULL;
    c->page_gen = calloc(PAGES, sizeof *c->page_gen);
    c->stage = malloc(4u * 256u * 256u);
    if (!c->page_gen || !c->stage) {
        vup_free(c);
        return NULL;
    }
    return c;
}

static void drop_entry(struct vup_cache *c, struct vup_entry *e)
{
    free(e->buf);
    c->bytes -= e->bytes;
    memset(e, 0, sizeof *e);
}

void vup_clear(struct vup_cache *c)
{
    if (!c)
        return;
    for (int i = 0; i < VUP_ENTRIES; i++)
        drop_entry(c, &c->e[i]);
    memset(c->page_gen, 0, PAGES * sizeof *c->page_gen);
    c->gen = 0;
}

void vup_free(struct vup_cache *c)
{
    if (!c)
        return;
    if (c->page_gen)
        vup_clear(c);
    free(c->page_gen);
    free(c->stage);
    free(c);
}

void vup_write(struct vup_cache *c, uint32_t addr)
{
    if (!c)
        return;
    c->gen++;
    for (uint32_t i = 0; i < 4; i++)
        c->page_gen[((addr + i) & (TMU_TEX_BYTES - 1u)) >> PAGE_SHIFT] = c->gen;
}

unsigned long vup_builds(const struct vup_cache *c)
{
    return c ? c->builds : 0;
}

static void make_key(const struct tmu_snapshot *s, const struct pix_modes *m, int n,
                     struct vup_key *k)
{
    uint32_t lod = s->tlod, fmt = (s->texmode >> 8) & 0xFu;
    memset(k, 0, sizeof *k);
    k->base[0] = s->texbase[0] & 0xFFFFFu;
    if (((lod >> 24) & 1u) && ((lod >> 28) & 0xFu) == 0)
        for (int i = 1; i < 4; i++)
            k->base[i] = s->texbase[i] & 0xFFFFFu;
    k->tlod = lod & 0xF1FC0000u; /* the layout bits, as the GPU cache's key */
    k->format = fmt;
    k->lod = (uint32_t)tex_up_base_level(s);
    k->n = (uint32_t)n;
    if (fmt == 1 || fmt == 9)
        k->tables = fnv(0xCBF29CE484222325ull, &s->ncc[12u * ((s->texmode >> 5) & 1u)], 48);
    else if (fmt == 5 || fmt == 7 || fmt == 14 || fmt == 15)
        k->tables = fnv(0xCBF29CE484222325ull, s->palette[0], sizeof s->palette[0]);
    else if (fmt == 6)
        k->tables = fnv(0xCBF29CE484222325ull, s->palette[1], sizeof s->palette[1]);
    tex_up_keying_of(s, m, &k->keying);
}

static int dirty(const struct vup_cache *c, const struct vup_entry *e)
{
    uint32_t first = e->range[0] >> PAGE_SHIFT;
    uint32_t np = ((e->range[0] & ((1u << PAGE_SHIFT) - 1u)) + e->range[1] +
                   (1u << PAGE_SHIFT) - 1u) >> PAGE_SHIFT;
    for (uint32_t j = 0; j < np && j < PAGES; j++)
        if (c->page_gen[(first + j) & (PAGES - 1u)] > e->checked)
            return 1;
    return 0;
}

int tex_up_levels(const struct tmu_snapshot *s, const struct pix_modes *m, const uint8_t *base,
                  int w, int h, int n, uint8_t *out[2])
{
    struct tex_up_keying k;
    tex_up_keying_of(s, m, &k);
    for (int j = 0; j < (n == 4 ? 2 : 1); j++)
        if (tex_upscale(base, w, h, n >> j, &k, out[j]) != 0)
            return -1;
    return 0;
}

size_t tex_up_bytes(int w, int h, int n)
{
    size_t b0 = 4u * (size_t)w * (size_t)h * (size_t)n * (size_t)n;
    return n == 4 ? b0 + b0 / 4 : b0;
}

/* An entry built for key k: the base level decoded from the caller's memory and, when every
 * texel of it was written, upscaled into a buffer of its own size (ok); else held as not
 * upscalable until a write lands in its range. */
static void build(struct vup_cache *c, struct vup_entry *e, const struct vup_key *k,
                  const struct tmu_snapshot *s, const struct pix_modes *m, const uint8_t *tex,
                  const uint8_t *known)
{
    int n = (int)k->n, w, h;
    size_t bytes;
    memset(e, 0, sizeof *e);
    e->k = *k;
    e->used = 1;
    e->checked = c->gen;
    c->builds++;
    if (tmu_decode_level(s, tex, known, (int)k->lod, c->stage, &w, &h, e->range) != 0)
        return; /* a texel never written (or no texels): sampled as the card samples it */
    bytes = tex_up_bytes(w, h, n);
    /* the budget: the least recently used go first */
    while (c->bytes + bytes > VUP_BUDGET) {
        struct vup_entry *lru = NULL;
        for (int i = 0; i < VUP_ENTRIES; i++)
            if (c->e[i].buf && (!lru || c->e[i].last < lru->last))
                lru = &c->e[i];
        if (!lru)
            break;
        free(lru->buf);
        c->bytes -= lru->bytes;
        lru->buf = NULL, lru->bytes = 0, lru->ok = 0, lru->used = 0;
    }
    e->buf = malloc(bytes);
    if (!e->buf)
        return;
    e->up.lvl[0] = e->buf;
    e->up.lvl[1] = n == 4 ? e->buf + 4u * (size_t)w * (size_t)h * 16u : NULL;
    if (tex_up_levels(s, m, c->stage, w, h, n, (uint8_t **)e->up.lvl) != 0) {
        free(e->buf);
        e->buf = NULL;
        return;
    }
    e->bytes = bytes;
    c->bytes += bytes;
    e->up.k = n == 4 ? 2 : 1;
    e->up.lod = (int)k->lod;
    e->up.w = w, e->up.h = h;
    e->ok = 1;
}

const struct tmu_up *vup_get(struct vup_cache *c, const struct tmu_snapshot *s,
                             const struct pix_modes *m, int n, const uint8_t *tex,
                             const uint8_t *known)
{
    struct vup_key k;
    struct vup_entry *e = NULL, *slot = NULL;
    if (!c || (n != 2 && n != 4) || (s->trexinit1 & (1u << 18)))
        return NULL;
    make_key(s, m, n, &k);
    c->tick++;
    for (int i = 0; i < VUP_ENTRIES; i++) {
        struct vup_entry *x = &c->e[i];
        if (x->used && memcmp(&x->k, &k, sizeof k) == 0) {
            e = x;
            break;
        }
        if (!slot || (slot->used && (!x->used || x->last < slot->last)))
            slot = x; /* a free slot, else the least recently used */
    }
    if (e && e->checked != c->gen) {
        if (dirty(c, e)) {
            slot = e;
            e = NULL;
        } else {
            e->checked = c->gen;
        }
    }
    if (!e) {
        drop_entry(c, slot);
        build(c, slot, &k, s, m, tex, known);
        e = slot;
    }
    e->last = c->tick;
    return e->ok ? &e->up : NULL;
}
