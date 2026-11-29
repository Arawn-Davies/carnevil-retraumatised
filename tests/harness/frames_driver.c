/* frames_driver.c: replays MAME's Voodoo write stream (mame/m3-facts/voodoo-stream.bin,
 * docs/analysis/frame-capture.md) into the card model (runtime/hw) at the stream's recorded
 * times and, at each of MAME's frames, reads the displayed buffer out through the card's
 * output stage (voodoo_screen) and prints its SHA-256, for tests/test_frames.py to compare
 * with frames.txt. Every later task drives this to pixel-exactness; today, with the model at
 * the M2 level, only the untextured frames come out, and the movie's textured frames are
 * counted and dropped (voodoo_frame_dropped), which the test allows.
 *
 *   frames_driver STREAM        prints, per frame record and in order:
 *     frame NUMBER REC_W REC_H MODEL_W MODEL_H SHA DROPPED    a rendered frame (SHA 64 hex,
 *                                                             DROPPED 0 or 1)
 *     frame NUMBER REC_W REC_H pre                            before the video timing (no frame)
 *   and at the end:
 *     summary FRAMES RENDERED EXACT DROPPED FIX_CHAINS FIX_WORDS CHAINS
 *
 * The stream is version 2 and may be 1.5 GB: it is read one record at a time, never held
 * whole. A DMA chain is delivered through the card's own hold (voodoo_holding/voodoo_poll), as
 * the GT64010's DMA does (runtime/loader/dev_sysctrl.c); the words of the 147 movie chains
 * that reached MAME's card differing from RAM at the enable are replaced, by their type 8
 * "received words" record, with what the card actually got.
 */
#define _POSIX_C_SOURCE 200809L

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "disk.h"
#include "hw.h"
#include "le.h"
#include "machine.h"

#define MAX_PIXELS (1u << 20)
#define CARD_END (VOODOO_PHYS + VOODOO_SIZE)

/* Optional per-frame host-time measurement (CARNEVIL_TIME_FRAMES set): the wall-clock interval
 * from one rendered frame to the next (stream processing plus the frame read) is recorded, and
 * the mean and 99th percentile printed to stderr at the end. Off (and allocation-free) by
 * default, so it never changes the replay's output. docs/analysis/hardware-usage.md records the
 * Mac and Linux-container numbers. */
static int timing_on;
static uint64_t *frame_ns, timing_cap, timing_n, timing_last;

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y ? 1 : 0;
}

static void timing_mark(void)
{
    uint64_t now;
    if (!timing_on)
        return;
    now = mono_ns();
    if (timing_last && timing_n < timing_cap)
        frame_ns[timing_n++] = now - timing_last;
    timing_last = now;
}

static void timing_report(void)
{
    uint64_t total = 0;
    if (!timing_on || timing_n == 0)
        return;
    for (uint64_t i = 0; i < timing_n; i++)
        total += frame_ns[i];
    qsort(frame_ns, timing_n, sizeof *frame_ns, cmp_u64);
    fprintf(stderr, "timing frames %" PRIu64 " mean_us %.2f p99_us %.2f max_us %.2f\n",
            timing_n, (double)total / (double)timing_n / 1000.0,
            (double)frame_ns[(uint64_t)(0.99 * (double)(timing_n - 1))] / 1000.0,
            (double)frame_ns[timing_n - 1] / 1000.0);
}

static cpu_t cpu;
static uint32_t cfg_mirror[64];
static uint32_t *xrgb;
static uint8_t *rgbrows;

/* the one record being read, grown as needed, and the one chain and its received-words fix
 * held from their type 3 and type 8 records until the chain's type 4 record delivers them */
static uint8_t *rec, *chain, *fixbuf;
static size_t rec_cap, chain_cap, fix_cap;
static uint32_t chain_len, fix_n;

static _Noreturn void die(const char *what)
{
    fflush(stdout);
    fprintf(stderr, "frames_driver: %s\n", what);
    exit(1);
}

/* --- the runtime glue a linked program must provide (unused here) ------------------------- */

void rt_host_switch(uint8_t *r, cpu_t *c, int kind)
{
    (void)r, (void)c, (void)kind;
    die("rt_host_switch: the card replay runs no guest code");
}

int rt_switch_kind(uint32_t pc)
{
    (void)pc;
    return -1;
}

recomp_fn recomp_lookup(uint32_t addr)
{
    (void)addr;
    return NULL;
}

/* No recompiled blocks here: the interpreter charges one cycle per instruction (Task 4). */
uint32_t rt_block_cost(uint32_t addr)
{
    (void)addr;
    return 0;
}

/* --- the virtual clock, driven by the stream's times -------------------------------------- */

static uint64_t le64(const uint8_t *p)
{
    return (uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32;
}

/* Move the virtual clock forward to card time `ps` (never backwards: a DMA delivery or a round
 * of rounding may have taken it past the next record already). */
static void set_time(uint64_t ps)
{
    uint64_t ns = voodoo_ps_to_ns(ps);
    vclock_account(&cpu);
    if (ns > machine.now)
        machine.now = ns;
}

/* While the card holds the DMA channel, bring it up to date at each poll time, as the real
 * DMA does, until it releases. */
static void drain_hold(void)
{
    while (voodoo_holding()) {
        uint64_t next;
        voodoo_dma_writer(0);
        next = voodoo_hold_check_ns();
        vclock_account(&cpu);
        machine.now = next > machine.now ? next : machine.now + 1;
        voodoo_poll(&cpu);
        voodoo_dma_writer(1);
    }
}

/* --- applying the records ----------------------------------------------------------------- */

/* A CPU store (type 1) or a held store that reached the card later (type 5): its lanes by the
 * byte mask, as an aligned word or halfword write. */
static void cpu_store(uint32_t addr, uint32_t mask, uint32_t value)
{
    uint32_t off = addr - VOODOO_PHYS;
    if (addr < VOODOO_PHYS || addr >= CARD_END)
        die("a CPU store outside the card's address range");
    if (mask == 0xFFFFFFFFu)
        voodoo_write(&cpu, off, 4, value);
    else if (mask == 0x0000FFFFu)
        voodoo_write(&cpu, off, 2, value & 0xFFFFu);
    else if (mask == 0xFFFF0000u)
        voodoo_write(&cpu, off + 2, 2, value >> 16);
    else
        die("a CPU store with a byte mask the game never made to the card");
}

static void pci_write(uint32_t reg, uint32_t mask, uint32_t value)
{
    uint32_t word = reg >> 2, merged;
    const char *why;
    if (word >= 64)
        die("a PCI configuration write past the card's 64 words");
    merged = (cfg_mirror[word] & ~mask) | (value & mask);
    cfg_mirror[word] = merged;
    if (word == 4) /* BAR0: mapped as slot 0x110 does, not through the write table */
        voodoo_cfg_map_bar0(merged);
    else if (voodoo_cfg_write(word, merged, &why) != 0)
        die(why);
}

/* The chain held from its type 3 record, delivered now (at its type 4 record), with the fix's
 * received words in place of the chain's where they differ. Returns the fix words applied. */
static uint32_t deliver_chain(uint32_t *n_words)
{
    const uint8_t *body = chain + 16, *p = body + 16;
    const uint8_t *fix = fix_n ? fixbuf + 32 : NULL; /* the type 8 entries, after its 16-byte body head */
    uint32_t n = le32(body + 4), widx = 0, applied = 0, fi = 0;
    *n_words = 0;
    voodoo_dma_writer(1);
    for (uint32_t r = 0; r < n; r++) {
        uint32_t count = le32(p), dst = le32(p + 8);
        const uint8_t *data = p + 16;
        uint32_t padded = (count + 3u) & ~3u;
        if (dst >= VOODOO_PHYS && dst < CARD_END) {
            if ((count & 3u) || (dst & 3u))
                die("a DMA record to the card that is not word aligned");
            for (uint32_t k = 0; k < count / 4; k++) {
                uint32_t value = le32(data + 4 * k);
                while (fi < fix_n && le32(fix + 16 * fi) < widx)
                    fi++; /* indices are sorted; skip any the chain did not reach */
                if (fi < fix_n && le32(fix + 16 * fi) == widx) {
                    value = le32(fix + 16 * fi + 8);
                    applied++;
                }
                drain_hold();
                voodoo_write(&cpu, dst - VOODOO_PHYS + 4 * k, 4, value);
                widx++;
                (*n_words)++;
            }
        }
        p = data + padded;
    }
    voodoo_dma_writer(0);
    return applied;
}

/* --- reading the stream ------------------------------------------------------------------- */

static int read_record(FILE *f, uint32_t *type, uint32_t *len, uint64_t *ps)
{
    uint8_t hdr[16];
    size_t n = fread(hdr, 1, 16, f);
    if (n == 0)
        return 0;
    if (n != 16)
        die("a truncated record header");
    *type = le32(hdr);
    *len = le32(hdr + 4);
    *ps = le64(hdr + 8);
    if (*len < 16)
        die("a record shorter than its header");
    if (*len > rec_cap) {
        rec = realloc(rec, *len);
        if (!rec)
            die("out of memory for a record");
        rec_cap = *len;
    }
    memcpy(rec, hdr, 16);
    if (*len > 16 && fread(rec + 16, 1, *len - 16, f) != *len - 16)
        die("a truncated record body");
    return 1;
}

static uint8_t *keep(uint8_t **buf, size_t *cap, uint32_t len)
{
    if (len > *cap) {
        *buf = realloc(*buf, len);
        if (!*buf)
            die("out of memory for a held record");
        *cap = len;
    }
    memcpy(*buf, rec, len);
    return *buf;
}

static void render_frame(uint32_t number, uint32_t rec_w, uint32_t rec_h,
                         uint64_t *rendered, uint64_t *dropped, FILE *out);

int main(int argc, char **argv)
{
    FILE *f;
    uint32_t type, len, chains = 0, fix_chains = 0;
    uint64_t ps, frames = 0, rendered = 0, dropped = 0, fix_words = 0;
    uint8_t h[32];
    if (argc != 2)
        die("usage: frames_driver STREAM");
    xrgb = malloc((size_t)MAX_PIXELS * sizeof *xrgb);
    rgbrows = malloc((size_t)MAX_PIXELS * 3);
    if (!xrgb || !rgbrows)
        die("out of memory for the frame buffers");
    if (getenv("CARNEVIL_TIME_FRAMES")) {
        timing_cap = 1u << 16; /* more than the capture's frames */
        frame_ns = malloc(timing_cap * sizeof *frame_ns);
        timing_on = frame_ns != NULL;
    }
    f = fopen(argv[1], "rb");
    if (!f)
        die("cannot open the stream");
    /* the header: magic, version 2, length 32 */
    if (fread(h, 1, 32, f) != 32 || memcmp(h, "CVSTREAM", 8) != 0 ||
        le32(h + 8) != 2 || le32(h + 12) != 32)
        die("not a version 2 Voodoo stream");
    memset(&cpu, 0, sizeof cpu);
    machine_reset();
    hw_reset();
    while (read_record(f, &type, &len, &ps)) {
        const uint8_t *body = rec + 16;
        switch (type) {
        case 1: /* CPU store */
            set_time(ps);
            voodoo_dma_writer(0);
            cpu_store(le32(body), le32(body + 4), le32(body + 8));
            break;
        case 5: /* a held CPU store reaching the card */
            set_time(ps);
            voodoo_dma_writer(0);
            cpu_store(le32(body), le32(body + 4), le32(body + 8));
            break;
        case 2: /* PCI configuration write */
            pci_write(le32(body), le32(body + 4), le32(body + 8));
            break;
        case 3: /* DMA chain: held until its type 4 record */
            set_time(ps);
            chain = keep(&chain, &chain_cap, len);
            chain_len = len;
            fix_n = 0;
            chains++;
            break;
        case 8: /* received words for the chain just read */
            fixbuf = keep(&fixbuf, &fix_cap, len);
            fix_n = le32(fixbuf + 16 + 4);
            break;
        case 4: { /* chain delivered: deliver it now, from the first word's time */
            uint32_t words = 0, applied;
            if (!chain_len)
                die("a chain-delivered record with no chain held");
            set_time(le64(body + 16)); /* the first word's time at the card */
            applied = deliver_chain(&words);
            if (applied) {
                fix_chains++;
                fix_words += applied;
            }
            chain_len = 0;
            fix_n = 0;
            break;
        }
        case 6: /* a frame */
            frames++;
            set_time(ps);
            voodoo_poll(&cpu);
            render_frame(le32(body), le32(body + 4), le32(body + 8), &rendered, &dropped,
                         stdout);
            timing_mark();
            break;
        case 7: /* end */
            goto done;
        default:
            break; /* a later version's record: skipped by its length */
        }
    }
done:
    fclose(f);
    printf("summary %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu32 " %" PRIu64 " %" PRIu32 "\n",
           frames, rendered, dropped, fix_chains, fix_words, chains);
    timing_report();
    return 0;
}

static void render_frame(uint32_t number, uint32_t rec_w, uint32_t rec_h, uint64_t *rendered,
                         uint64_t *dropped, FILE *out)
{
    uint8_t digest[32];
    char sha[65];
    int w = 0, h = 0, n;
    uint64_t pixels, i;
    n = voodoo_screen(xrgb, (int)MAX_PIXELS, &w, &h);
    if (n < 0) {
        fprintf(out, "frame %u %u %u pre\n", (unsigned)number, (unsigned)rec_w, (unsigned)rec_h);
        return;
    }
    pixels = (uint64_t)w * (uint64_t)h;
    for (i = 0; i < pixels; i++) {
        rgbrows[3 * i] = (uint8_t)(xrgb[i] >> 16);
        rgbrows[3 * i + 1] = (uint8_t)(xrgb[i] >> 8);
        rgbrows[3 * i + 2] = (uint8_t)xrgb[i];
    }
    /* for debugging and the viewable-frame dumps: with CARNEVIL_DUMP_DIR set, write the raw
     * RGB of each frame in [CARNEVIL_DUMP_FROM, CARNEVIL_DUMP_TO] to <dir>/<number>.rgb */
    {
        const char *dir = getenv("CARNEVIL_DUMP_DIR");
        if (dir != NULL) {
            const char *from = getenv("CARNEVIL_DUMP_FROM"), *to = getenv("CARNEVIL_DUMP_TO");
            unsigned lo = from ? (unsigned)strtoul(from, NULL, 10) : 0;
            unsigned hi = to ? (unsigned)strtoul(to, NULL, 10) : 0xFFFFFFFFu;
            if (number >= lo && number <= hi) {
                char path[2048];
                FILE *fp;
                snprintf(path, sizeof path, "%s/%05u.rgb", dir, (unsigned)number);
                fp = fopen(path, "wb");
                if (fp != NULL) {
                    fwrite(rgbrows, 1, (size_t)(pixels * 3), fp);
                    fclose(fp);
                }
            }
        }
    }
    sha256(rgbrows, (size_t)(pixels * 3), digest);
    hex_of(digest, 32, sha);
    (*rendered)++;
    if (voodoo_frame_dropped())
        (*dropped)++;
    fprintf(out, "frame %u %u %u %d %d %s %d\n", (unsigned)number, (unsigned)rec_w,
            (unsigned)rec_h, w, h, sha, voodoo_frame_dropped() ? 1 : 0);
}
