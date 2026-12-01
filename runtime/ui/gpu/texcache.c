/* texcache.c: the GPU backend's texture cache (texcache.h): the Voodoo's textures as GL
 * textures, decoded from the backend's own copy of the texture memory by the TMU's own rules,
 * held in a least-recently-used set of at most TEXCACHE_ENTRIES, rebuilt when written.
 *
 * The decode. Every level is tmu_decode_level's (voodoo_tmu.c): the card's own layout, its
 * own addressing and its own format tables, point-fetched texel by texel, so a cached texel is
 * the texel the card's point sample reads (tests/test_gpu.py, test_texture_decode_matches_tmu).
 * GL level n is the Voodoo's LOD n. The texture combine is per pixel and is not applied.
 *
 * The key. What the decode reads, and only that: the base address (texBaseAddr; the other three
 * too under multi-base, tLOD bit 24 with bits 28 to 31 clear), tLOD's layout bits (18 to 24,
 * 28 to 31: the odd/even split, the aspect, multi-base), the LOD range as whole levels, the
 * format, and a 64-bit FNV-1a hash of the table the format reads (the NCC table textureMode
 * bit 5 selects for formats 1 and 9, palette 0 for 5, 7, 14 and 15, palette 1 for 6; none for
 * the rest). The range is [lodmin, lodmax] in whole levels, one more at the top under the
 * odd/even split (the fetch moves an absent level to the next one), capped at LOD 8.
 *
 * Invalidation. The copy counts its own generations: one a texture write, 64 bits wide, so
 * they never wrap (the card's 32-bit tex_gen would, after 2^32 writes, and an entry unused
 * for 2^31 of them would then look current: review finding, fix round 1). The texture memory
 * is kept as 64-byte pages, each with the generation of the last write into it. An entry
 * records the bytes each of its levels reads (tmu_decode_level's range) and the generation it
 * was last known current at;
 * at a get, if any write has come since, its pages are looked at, and if any of them was
 * written after that generation the texture is decoded again. A write to a page an entry's
 * range only shares, outside the range itself, rebuilds it too: a wasted decode, never a stale
 * texel. A frame with no texture writes costs one comparison a get.
 */
#include "texcache.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PAGE_SHIFT 6
#define PAGE_BYTES (1u << PAGE_SHIFT)
#define PAGES (TMU_TEX_BYTES >> PAGE_SHIFT)
#define BUCKETS 1024 /* a power of two, twice the entries */
#define NONE (-1)
#define SEND_CONFIG (1u << 18) /* trexInit1: the TMU sends its configuration word */
#define LAYOUT_BITS 0xF1FC0000u /* tLOD bits 18 to 24 and 28 to 31 */
#define MAX_TEXELS (256 * 256)
#define UP_BUDGET ((size_t)384 << 20) /* the upscaled textures' bytes held at most */
/* The copy's generations: a count of the writes it has taken, wide enough never to wrap. */
typedef uint64_t gen_t;
#define NEWER(a, b) ((a) > (b))

struct key {
    uint32_t base[4];
    uint32_t tlod;
    uint32_t format, lo, hi;
    uint64_t tables;
    /* the texture upscale: the factor (0 none) and what the draw keys (tex_up_keying), so one
     * texture drawn keyed and unkeyed is two entries; all zero with the upscale off */
    uint32_t up_n;
    struct tex_up_keying keying;
};

struct entry {
    struct key k;
    uint64_t hash;
    GLuint tex;
    GLuint up;               /* the upscaled base level (0: none), its levels and bytes */
    int upk;
    size_t upbytes;
    gen_t checked;           /* the copy's generation the texture was last known current at */
    uint32_t range[9][2];    /* the bytes level lo + i reads: first, count */
    int bnext, prev, next;   /* the bucket's chain; the LRU list (prev: more recent) */
};

static struct {
    uint8_t *tex, *known;    /* the copy of the texture memory (NULL: no reseed yet) */
    gen_t *page_gen;         /* each page's generation: the copy's at its last write */
    gen_t gen;               /* the copy's generation: the writes it has taken since made */
    uint8_t *stage;          /* one level's texels for the upload */
    uint8_t *upsrc, *upstage; /* the base level decoded, and its upscaled levels */
    size_t upbytes;          /* the upscaled textures' bytes held */
    unsigned long up_builds, up_evictions;
    uint64_t up_ns, up_max_ns; /* the host time the upscales took, all and the longest */
    struct entry e[TEXCACHE_ENTRIES];
    int bucket[BUCKETS];
    int head, tail, count, used; /* the LRU list (head the most recent); slots ever taken */
    int freed[TEXCACHE_ENTRIES], nfreed; /* taken slots given back */
    unsigned long builds;
} c;

/* The upscale's figures as texcache_up_stats reports them, published by the render thread
 * after each upscaled build so another thread (the end of a run's frame stats) can read them. */
static _Atomic unsigned long up_stat[5];

static void publish_up_stats(void)
{
    unsigned long v[5] = {c.up_builds, c.up_evictions, (unsigned long)(c.upbytes >> 20),
                          (unsigned long)(c.up_ns / 1000000u), (unsigned long)(c.up_max_ns / 1000u)};
    for (int i = 0; i < 5; i++)
        atomic_store_explicit(&up_stat[i], v[i], memory_order_relaxed);
}

static uint64_t fnv(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * 0x100000001B3ull;
    return h;
}
#define FNV_BASIS 0xCBF29CE484222325ull

static uint32_t field(uint32_t v, int lo, int bits)
{
    return (v >> lo) & ((1u << bits) - 1u);
}

static void make_key(const struct tmu_snapshot *s, const struct pix_modes *m, int up_n,
                     struct key *k)
{
    uint32_t lod = s->tlod, lo = field(lod, 0, 6) >> 2, hi = field(lod, 6, 6) >> 2;
    memset(k, 0, sizeof *k);
    if (up_n == 2 || up_n == 4) {
        k->up_n = (uint32_t)up_n;
        tex_up_keying_of(s, m, &k->keying);
    }
    k->base[0] = s->texbase[0] & 0xFFFFFu;
    if (field(lod, 24, 1) && field(lod, 28, 4) == 0)
        for (int i = 1; i < 4; i++)
            k->base[i] = s->texbase[i] & 0xFFFFFu;
    k->tlod = lod & LAYOUT_BITS;
    if (lo > hi) {
        uint32_t t = lo;
        lo = hi, hi = t;
    }
    hi += field(lod, 19, 1); /* the odd/even split: an absent level is read as the next */
    k->lo = lo > 8 ? 8 : lo;
    k->hi = hi > 8 ? 8 : hi;
    k->format = field(s->texmode, 8, 4);
    switch (k->format) {
    case 1:
    case 9: k->tables = fnv(FNV_BASIS, &s->ncc[12u * field(s->texmode, 5, 1)], 12 * 4); break;
    case 5:
    case 7:
    case 14:
    case 15: k->tables = fnv(FNV_BASIS, s->palette[0], sizeof s->palette[0]); break;
    case 6: k->tables = fnv(FNV_BASIS, s->palette[1], sizeof s->palette[1]); break;
    default: break;
    }
}

/* --- the entries: hash chains and the LRU list --------------------------------------------- */

static void lru_unlink(int i)
{
    struct entry *e = &c.e[i];
    if (e->prev != NONE)
        c.e[e->prev].next = e->next;
    else
        c.head = e->next;
    if (e->next != NONE)
        c.e[e->next].prev = e->prev;
    else
        c.tail = e->prev;
}

static void lru_front(int i)
{
    struct entry *e = &c.e[i];
    e->prev = NONE;
    e->next = c.head;
    if (c.head != NONE)
        c.e[c.head].prev = i;
    c.head = i;
    if (c.tail == NONE)
        c.tail = i;
}

static void bucket_unlink(int i)
{
    int *p = &c.bucket[c.e[i].hash & (BUCKETS - 1)];
    while (*p != i)
        p = &c.e[*p].bnext;
    *p = c.e[i].bnext;
}

/* An entry's upscaled texture deleted. */
static void drop_up(struct entry *e)
{
    if (e->up)
        gl.DeleteTextures(1, &e->up);
    e->up = 0;
    e->upk = 0;
    c.upbytes -= e->upbytes;
    e->upbytes = 0;
}

/* An entry out of the cache, its texture deleted; its slot is free again. */
static void drop(int i)
{
    bucket_unlink(i);
    lru_unlink(i);
    if (c.e[i].tex)
        gl.DeleteTextures(1, &c.e[i].tex);
    c.e[i].tex = 0;
    drop_up(&c.e[i]);
    c.e[i].bnext = c.e[i].prev = NONE;
    c.e[i].next = NONE;
    c.count--;
    c.freed[c.nfreed++] = i;
}

static void drop_all(void)
{
    while (c.head != NONE)
        drop(c.head);
    for (int b = 0; b < BUCKETS; b++)
        c.bucket[b] = NONE;
    c.head = c.tail = NONE;
    c.count = c.used = c.nfreed = 0;
}

/* Whether a write came into any page of e's levels after the generation it was known at. */
static int dirty(const struct entry *e)
{
    for (uint32_t l = 0; l <= e->k.hi - e->k.lo; l++) {
        uint32_t first = e->range[l][0] >> PAGE_SHIFT;
        uint32_t n = ((e->range[l][0] & (PAGE_BYTES - 1u)) + e->range[l][1] + PAGE_BYTES - 1u) >>
                     PAGE_SHIFT;
        for (uint32_t j = 0; j < n && j < PAGES; j++)
            if (NEWER(c.page_gen[(first + j) & (PAGES - 1u)], e->checked))
                return 1;
    }
    return 0;
}

/* The upscaled base level of entry i (the texture upscale): the base level decoded again from
 * the copy and, when every texel of it was written, magnified by tex_up_levels (the CPU
 * renderer's very function) and uploaded as GL levels 0 to k - 1; else none, and the draw
 * samples the card's own levels. Past the budget the least recently used entries other than i
 * give their upscaled textures up first (made again at their next get). */
static void build_up(int i, const struct tmu_snapshot *s, const struct pix_modes *m)
{
    struct entry *e = &c.e[i];
    int w, h, n = (int)e->k.up_n, k = n == 4 ? 2 : 1;
    size_t bytes;
    uint8_t *out[2];
    struct timespec t0, t1;
    uint64_t ns;
    drop_up(e);
    e->upk = -1; /* tried: none unless built below */
    if (!n || !c.upsrc)
        return;
    if (tmu_decode_level(s, c.tex, c.known, (int)e->k.lo, c.upsrc, &w, &h, NULL) != 0)
        return;
    bytes = tex_up_bytes(w, h, n);
    for (int j = c.tail; j != NONE && c.upbytes + bytes > UP_BUDGET; j = c.e[j].prev)
        if (j != i && c.e[j].up) {
            drop_up(&c.e[j]);
            c.up_evictions++;
        }
    timespec_get(&t0, TIME_UTC);
    out[0] = c.upstage;
    out[1] = c.upstage + 4u * (size_t)w * (size_t)h * (size_t)n * (size_t)n;
    if (tex_up_levels(s, m, c.upsrc, w, h, n, out) != 0)
        return;
    gl.GenTextures(1, &e->up);
    gl.BindTexture(GL_TEXTURE_2D, e->up);
    gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
    for (int j = 0; j < k; j++)
        gl.TexImage2D(GL_TEXTURE_2D, j, GL_RGBA8, w << (k - j), h << (k - j), 0, GL_RGBA,
                      GL_UNSIGNED_BYTE, out[j]);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, k - 1);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl.BindTexture(GL_TEXTURE_2D, 0);
    e->upk = k;
    e->upbytes = bytes;
    c.upbytes += bytes;
    c.up_builds++;
    timespec_get(&t1, TIME_UTC);
    ns = (uint64_t)(t1.tv_sec - t0.tv_sec) * 1000000000u + (uint64_t)t1.tv_nsec -
         (uint64_t)t0.tv_nsec;
    c.up_ns += ns;
    c.up_max_ns = ns > c.up_max_ns ? ns : c.up_max_ns;
    publish_up_stats();
}

/* Every level of e decoded from the copy and uploaded. 0, or -1 (no texels, a GL error). */
static int build(struct entry *e, const struct tmu_snapshot *s)
{
    int w, h;
    if (!e->tex)
        gl.GenTextures(1, &e->tex);
    gl.BindTexture(GL_TEXTURE_2D, e->tex);
    gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
    for (uint32_t lod = e->k.lo; lod <= e->k.hi; lod++) {
        if (tmu_decode_level(s, c.tex, c.known, (int)lod, c.stage, &w, &h,
                             e->range[lod - e->k.lo]) < 0) {
            gl.BindTexture(GL_TEXTURE_2D, 0);
            return -1;
        }
        gl.TexImage2D(GL_TEXTURE_2D, (GLint)lod, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                      c.stage);
    }
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, (GLint)e->k.lo);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, (GLint)e->k.hi);
    /* a mipmapped filter, so every level from base to max is part of the complete texture
     * the shader's texelFetch reads (shaders.c addresses each level itself) */
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    gl.BindTexture(GL_TEXTURE_2D, 0);
    c.builds++;
    e->checked = c.gen;
    if (gl.GetError() != GL_NO_ERROR) {
        while (gl.GetError() != GL_NO_ERROR) {
        }
        return -1;
    }
    return 0;
}

/* --- the interface ------------------------------------------------------------------------ */

int texcache_reseed(const uint8_t *tex, const uint8_t *known, uint32_t tex_gen)
{
    if (!c.tex) {
        for (int b = 0; b < BUCKETS; b++)
            c.bucket[b] = NONE;
        c.head = c.tail = NONE;
        c.tex = malloc(TMU_TEX_BYTES);
        c.known = malloc(TMU_TEX_BYTES / 8);
        c.page_gen = malloc(PAGES * sizeof *c.page_gen);
        c.stage = malloc(4 * MAX_TEXELS);
        c.upsrc = malloc(4 * MAX_TEXELS);
        c.upstage = malloc(tex_up_bytes(256, 256, 4));
        if (!c.tex || !c.known || !c.page_gen || !c.stage || !c.upsrc || !c.upstage) {
            texcache_close();
            return -1;
        }
    }
    drop_all();
    if (tex && known) {
        memcpy(c.tex, tex, TMU_TEX_BYTES);
        memcpy(c.known, known, TMU_TEX_BYTES / 8);
    } else {
        memset(c.tex, 0, TMU_TEX_BYTES);
        memset(c.known, 0, TMU_TEX_BYTES / 8);
    }
    (void)tex_gen; /* the copy counts its own generations (below) */
    c.gen = 0;
    memset(c.page_gen, 0, PAGES * sizeof *c.page_gen);
    return 0;
}

void texcache_write(const struct vdraw_tex *tw)
{
    if (!c.tex)
        return;
    for (uint32_t i = 0; i < 4; i++) {
        uint32_t a = (tw->addr + i) & (TMU_TEX_BYTES - 1u);
        c.tex[a] = tw->bytes[i];
        c.known[a / 8] |= (uint8_t)(1u << (a % 8));
        c.page_gen[a >> PAGE_SHIFT] = c.gen + 1;
    }
    c.gen++;
}

GLuint texcache_get(const struct tmu_snapshot *s, uint32_t tex_gen, int levels[2])
{
    return texcache_get_up(s, tex_gen, levels, NULL, 0, NULL, NULL);
}

/* The upscaled texture of entry i as the draw reads it (built when not tried yet, or given
 * up to the budget since). */
static void up_out(int i, const struct tmu_snapshot *s, const struct pix_modes *m, GLuint *up,
                   int *upk)
{
    struct entry *e = &c.e[i];
    if (e->k.up_n && e->upk == 0)
        build_up(i, s, m);
    if (up)
        *up = e->upk > 0 ? e->up : 0;
    if (upk)
        *upk = e->upk > 0 ? e->upk : 0;
}

GLuint texcache_get_up(const struct tmu_snapshot *s, uint32_t tex_gen, int levels[2],
                       const struct pix_modes *m, int up_n, GLuint *up, int *upk)
{
    struct key k;
    uint64_t h;
    int i;
    if (up)
        *up = 0;
    if (upk)
        *upk = 0;
    if (!c.tex || (s->trexinit1 & SEND_CONFIG))
        return 0;
    make_key(s, m, up_n, &k);
    h = fnv(FNV_BASIS, &k, sizeof k);
    for (i = c.bucket[h & (BUCKETS - 1)]; i != NONE; i = c.e[i].bnext)
        if (c.e[i].hash == h && memcmp(&c.e[i].k, &k, sizeof k) == 0)
            break;
    if (i != NONE) {
        struct entry *e = &c.e[i];
        /* the copy's own generation, not tex_gen (the card's 32-bit count, which would wrap
         * under a long run's uploads): unchanged since the entry was checked, no write came */
        (void)tex_gen;
        if (e->checked != c.gen) {
            if (dirty(e)) {
                if (build(e, s) != 0) {
                    drop(i);
                    return 0;
                }
                drop_up(e); /* made again from the new texels below */
            }
            e->checked = c.gen;
        }
        lru_unlink(i);
        lru_front(i);
        if (levels)
            levels[0] = (int)e->k.lo, levels[1] = (int)e->k.hi;
        up_out(i, s, m, up, upk);
        return e->tex;
    }
    if (!c.nfreed && c.used == TEXCACHE_ENTRIES)
        drop(c.tail); /* full: the least recently used goes */
    i = c.nfreed ? c.freed[--c.nfreed] : c.used++;
    c.e[i].k = k;
    c.e[i].hash = h;
    c.e[i].tex = 0;
    c.e[i].up = 0, c.e[i].upk = 0, c.e[i].upbytes = 0;
    c.e[i].bnext = c.bucket[h & (BUCKETS - 1)];
    c.bucket[h & (BUCKETS - 1)] = i;
    lru_front(i);
    c.count++;
    if (build(&c.e[i], s) != 0) {
        drop(i);
        return 0;
    }
    if (levels)
        levels[0] = (int)k.lo, levels[1] = (int)k.hi;
    up_out(i, s, m, up, upk);
    return c.e[i].tex;
}

void texcache_up_stats(unsigned long out[5])
{
    for (int i = 0; i < 5; i++)
        out[i] = atomic_load_explicit(&up_stat[i], memory_order_relaxed);
}

void texcache_age(uint64_t writes)
{
    c.gen += (gen_t)writes;
}

void texcache_stats(unsigned long *builds, unsigned long *entries)
{
    *builds = c.builds;
    *entries = (unsigned long)c.count;
}

void texcache_close(void)
{
    if (c.tex || c.count)
        drop_all();
    free(c.tex);
    free(c.known);
    free(c.page_gen);
    free(c.stage);
    free(c.upsrc);
    free(c.upstage);
    memset(&c, 0, sizeof c);
}
