/* dcs_driver.c: drive the DCS2 SDRC ASIC and the board's memory system (runtime/hw/dcs.c) for
 * tests/test_sdrc.py. It links dcs.c and the ADSP-2115 core (adsp2115.c), stubs the few runtime
 * symbols dcs.c's host-latch responder references (none of which the SDRC map touches), owns a
 * bootrom image it binds into the board, and runs the commands on stdin. All numbers hex.
 *
 *   bootrom <idx> <val>   set a word of the driver's bootrom image (idx masked into it)
 *   reset                 dcs_mem_reset(bootrom image): bind the bootrom, reset core + sdrc
 *   sdrcw <off> <val>     sdrc_w(off, val)        (off 0-3)
 *   sdrcr <off>           prints "sdrc <off> <val>" (sdrc_r)
 *   rdm <addr>            prints "dm <addr> <val>"  (adsp2115_read_dm through the SDRC bus)
 *   wdm <addr> <val>      adsp2115_write_dm(addr, val)
 *   rpm <addr>            prints "pm <addr> <val>"  (adsp2115_read_pm)
 *   wpm <addr> <val>      adsp2115_write_pm(addr, val)
 *   setdram <idx> <val>   poke the 2 MB DRAM backing directly (idx masked into it)
 *   getdram <idx>         prints "dram <idx> <val>" (peek the DRAM backing)
 *   getsram <idx>         prints "sram <idx> <val>" (peek the SRAM backing)
 *   dramwords             prints "dramwords <n>"    (DCS_DRAM_WORDS)
 *   getfault              prints "fault <0|1> <reason>" (dcs_mem_fault)
 *   loadbootrom <path>    read the file and dcs_load_bootrom it (resets + boots the board);
 *                         prints "loadbootrom ok" or "loadbootrom refused <reason>"
 *   dcsreplay <path>      replay the captured host-write trace (mame/m2-facts/dcs-trace.txt) into
 *                         the REAL booted board and verify every SOUNDIN reply vs MAME's recorded
 *                         value; prints "dcsreplay soundin/counts/key" summary lines (see below).
 *                         Boot first with loadbootrom; the replay settles the board into its wait
 *                         loop, then drives the dcs_host_* responder + runs the DSP per event.
 *   watch <addr>          dcs_mem_watch(addr): count DM reads at addr; prints "watch <addr>"
 *   runto <max>           run the booted core in fixed quanta until the first watched read or
 *                         <max> instructions; prints "runto <reached> <instrs> <reads>"
 *   run <n>               adsp2115_run(n); prints "ran <executed> <reads> <pc>"
 *   runq <n> <q>          run <n> cycles in <q>-cycle quanta (interrupts dispatch at each quantum
 *                         boundary); prints "ranq <executed> <pc>"
 *
 * The Task-7 host-latch responder (dcs_host_*), reached only here (the live run keeps the stub):
 *   soundctl <v>          dcs_host_soundctl(v); prints "soundctl ok" or "soundctl refused <why>"
 *   dataw <w>             dcs_host_data_w(w)      (a SOUNDOUT word to the board)
 *   datar                 prints "datar <val>"    (dcs_host_data_r, a SOUNDIN read)
 *   ackw                  dcs_host_ack()          (the SOUNDIN acknowledge, 0x6911)
 *   soundstat             prints "soundstat <val>" (the derived SOUNDSTAT)
 *   intstat               prints "intstat <val>"   (the derived INTSTAT)
 *   fifow                 dcs_host_fifo_write(0) (a sound-FIFO word)
 *   fifor                 prints "fifor <val>"     (the board consumes one FIFO word)
 *   fifofill              prints "fifofill <val>"  (the current FIFO fill)
 *   irq2                  prints "irq2 <0|1>"      (the ADSP IRQ2 line the latch drives)
 * The DSP side of the latch is at DM 0x0400 (input read / ack write) and 0x0401 (output write),
 * reachable through rdm/wdm once the board is booted.
 *
 * The Task-8 SPORT1 -> PCM ring output path (dcs_pcm_*, reached through the board's SPORT handler):
 *   set <reg> <val>       adsp2115_set_reg(reg, val)   (an ADSP_* register, for the stereo test)
 *   pcmreset              dcs_pcm_reset()              (empty the ring, zero its counters)
 *   sportfeed <port> <w>  dcs_sport_feed(port, w)      (feed one SPORT word as the core would)
 *   sportramp <n>         feed <n> ramp words (word k = k & 0xffff) through the SPORT1 handler
 *   pcmcap                prints "pcmcap <frames>"     (DCS_PCM_RING_CAP, the usable capacity)
 *   pcmdrain <max>        drain up to <max> frames; one "pcm <l> <r>" line each (16-bit hex),
 *                         then "drained <n>"
 *   pcmstats              prints "pcmstats <produced> <dropped> <highwater>"
 *   pcmrate               prints "pcmrate <hz>"        (dcs_pcm_rate)
 *   pcmconcurrent <nf>    (threaded build only) a producer thread feeds <nf> ramp frames while a
 *                         consumer thread drains concurrently; prints
 *                         "pcmconcurrent <collected> <ordered> <produced> <dropped> <highwater>"
 *
 * Commands run in order; the driver exits 0 at end of input.
 */
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef DCS_DRIVER_THREADS
#include <pthread.h>
#include <sched.h>
#endif

#include "adsp2115.h"
#include "hw.h"
#include "machine.h"

/* The driver's bootrom image: 8 pages of 4096 words, enough for ROM_PG 0-7. */
#define BOOTROM_WORDS 0x8000u
static uint16_t g_bootrom[BOOTROM_WORDS];

/* A fixed quantum for runto, so the instruction count it reports is reproducible across runs. */
#define RUN_QUANTUM 0x400u

/* --- the runtime symbols dcs.c's host-latch responder refers to; never reached on the SDRC
 * path, so trivial stubs satisfy the linker ----------------------------------------------- */
machine_t machine;
/* A settable virtual clock for the live-board path (Task 9): dcs_ioctl / dcs_clock_advance_ns read
 * the virtual time, so the driver sets g_vnow and drives the real clocked board deterministically.
 * No host clock is read. */
static uint64_t g_vnow;
static cpu_t    g_cpu;
uint64_t vclock_now(cpu_t *c) { (void)c; return g_vnow; }
void vclock_at(uint64_t t, void (*fn)(void *), void *arg) { (void)t; (void)fn; (void)arg; }
void vclock_cancel(void (*fn)(void *), void *arg) { (void)fn; (void)arg; }
void vclock_reload(cpu_t *c) { (void)c; }
void irq_raise(int ip) { (void)ip; }
void irq_clear(int ip) { (void)ip; }
_Noreturn void hw_stop(cpu_t *c, uint32_t phys, int size, int write, uint32_t value,
                       const char *fmt, ...)
{
    (void)c; (void)phys; (void)size; (void)write; (void)value; (void)fmt;
    fprintf(stderr, "unexpected hw_stop on the SDRC path\n");
    exit(9);
}

/* Drain up to `max` stereo frames, printing one "pcm <l> <r>" line (16-bit hex) each, then a
 * "drained <n>" summary. Loops over a fixed buffer so an arbitrary <max> needs no big allocation. */
static void pcm_drain_print(uint64_t max)
{
    int16_t buf[256 * 2];
    uint64_t total = 0;
    while (total < max) {
        size_t want = (max - total) < 256 ? (size_t)(max - total) : 256;
        size_t n = dcs_pcm_drain(buf, want);
        if (n == 0)
            break;
        for (size_t k = 0; k < n; k++)
            printf("pcm %x %x\n", (unsigned)(uint16_t)buf[2 * k], (unsigned)(uint16_t)buf[2 * k + 1]);
        total += n;
    }
    printf("drained %llx\n", (unsigned long long)total);
}

/* pcmfullhook: a full-ring hook (dcs_pcm_set_full_hook) that drains the ring into a sink on the
 * producer's own thread, as a --wav run's capture does, checking the ramp order as it goes;
 * pcmsink prints "pcmsink <frames> <ordered>". */
static uint64_t sink_frames;
static int sink_ordered = 1;
static void sink_full(void *arg)
{
    int16_t buf[256 * 2];
    size_t n;
    (void)arg;
    while ((n = dcs_pcm_drain(buf, 256)) > 0)
        for (size_t k = 0; k < n; k++, sink_frames++)
            if ((uint16_t)buf[2 * k] != (uint16_t)(2u * sink_frames) ||
                (uint16_t)buf[2 * k + 1] != (uint16_t)(2u * sink_frames + 1u))
                sink_ordered = 0;
}

#ifdef DCS_DRIVER_THREADS
/* The concurrency check (Review Focus 5): a producer thread feeds <nframes> ramp frames (word L =
 * 2*i, R = 2*i+1) through the board's SPORT handler while a consumer thread drains the ring, with
 * no lock between them. The consumer verifies ordering (each frame's L strictly greater than the
 * last, R == L+1) and counts what it collects. nframes is kept under 32768 so the 16-bit ramp does
 * not wrap and the ordering test stays a plain strict increase. */
static _Atomic int conc_done;

static void *conc_producer(void *arg)
{
    uint32_t nframes = *(const uint32_t *)arg;
    for (uint32_t i = 0; i < nframes; i++) {
        dcs_sport_feed(1, (uint16_t)(2u * i));
        dcs_sport_feed(1, (uint16_t)(2u * i + 1u));
    }
    atomic_store_explicit(&conc_done, 1, memory_order_release); /* after the last frame is published */
    return NULL;
}

static void pcm_concurrent(uint32_t nframes)
{
    int16_t buf[256 * 2];
    uint64_t collected = 0;
    long last_l = -1;
    int ordered = 1;
    pthread_t prod;

    dcs_pcm_reset();
    atomic_store_explicit(&conc_done, 0, memory_order_relaxed);
    if (pthread_create(&prod, NULL, conc_producer, &nframes) != 0) {
        fprintf(stderr, "pcmconcurrent: cannot start the producer thread\n");
        exit(3);
    }
    for (;;) {
        size_t n = dcs_pcm_drain(buf, 256);
        if (n == 0) {
            if (atomic_load_explicit(&conc_done, memory_order_acquire)) {
                n = dcs_pcm_drain(buf, 256); /* catch frames published before `done` */
                if (n == 0)
                    break;
            } else {
                sched_yield();
                continue;
            }
        }
        for (size_t k = 0; k < n; k++) {
            uint16_t l = (uint16_t)buf[2 * k], r = (uint16_t)buf[2 * k + 1];
            if ((long)l <= last_l || r != (uint16_t)(l + 1u))
                ordered = 0;
            last_l = l;
            collected++;
        }
    }
    pthread_join(prod, NULL);

    uint64_t produced, dropped;
    uint32_t high_water;
    dcs_pcm_stats(&produced, &dropped, &high_water);
    printf("pcmconcurrent %llx %d %llx %llx %x\n", (unsigned long long)collected, ordered,
           (unsigned long long)produced, (unsigned long long)dropped, high_water);
}
#endif

/* --- the faithful MAME-trace replay against the REAL booted board (Task F7) -----------------
 *
 * Feed the game's captured host-write stream (mame/m2-facts/dcs-trace.txt, one event per line
 * "<time_ns> <ioctl_hex> <value_hex> [extra]") into the real dcs_host_* responder on the booted
 * board and verify every word the game READ from SOUNDIN (0x690A) matches what MAME recorded --
 * the oracle of docs/analysis/dcs-handshake.md. Unlike hw_driver.c's stub `dcsreplay` (which
 * drives the synthesised ioctl responder), this drives the real DSP+SDRC board: the board must be
 * booted first (loadbootrom), the SOUNDOUT/OSYS uploads go through the HLE download + input latch,
 * and the SOUNDIN replies (reset 0x000A, each block sum, 0x000C after 0x002A, 0x0223 after 0x55D4)
 * are produced by the booted EPROM + the uploaded OSYS actually running.
 *
 * The ioctl kinds (dcs-trace.txt header): 0x6906 SOUNDCTL_W, 0x6907 SOUNDCTL_R, 0x6908 SOUNDOUT,
 * 0x6909 SOUNDSTAT, 0x690A SOUNDIN (read -- the oracle), 0x690E INTSTAT, 0x690F INTCTL_W,
 * 0x6910 INTCTL_R, 0x6911 SOUNDIN_W (ack); kinds ip3/h3/eeee are non-DCS-ioctl events, skipped.
 *
 * Cadence: the board advances only when run here. A SOUNDOUT word is either swallowed by the HLE
 * download (block data + headers -- the input latch stays empty, 0x80 set) or lands in the input
 * latch and raises IRQ2 (0x80 clears); in the latch case the DSP is run until it posts a reply
 * (output-full, SOUNDSTAT 0x40) or halts on IDLE (nothing left to do) or a cap. Likewise after a
 * SOUNDCTL reset-release (the reboot posts 0x000A). At a SOUNDIN read the output latch is read and
 * compared; a short fallback run first lets a late reply appear, and a stale read (no new word)
 * returns the last reply, as the measured stale-SOUNDIN rule requires. SOUNDSTAT's fine timing
 * bits are NOT the board's ns, so SOUNDSTAT reads are neither run for nor compared (per the brief
 * and dcs-handshake.md 'The timing bits are not the board's'). */
#define REPLAY_QUANTUM 0x100u        /* interrupts dispatch at quantum boundaries, so the quantum must
                                      * be <= the SPORT1 reg-timer period or the per-buffer-wrap IRQ1
                                      * pulses coalesce and OSYS's 0x0AF7 frame counter never advances
                                      * (the Task-8 seam). 256 cycles is well under the autobuffer's
                                      * half-buffer period yet cheap: once OSYS posts, replay_run
                                      * breaks on SOUNDSTAT 0x40 long before the cap. */
#define REPLAY_CAP     0x800000u     /* 8M-instruction backstop per run; output-full or IDLE-halt
                                      * stops far sooner (reset ~0.47M, 0x000C/0x0223 well under) */
#define REPLAY_NONE    0xFFFFFFFFu   /* a milestone reply not yet seen */

/* Run the booted DSP until it posts a word for the host (SOUNDSTAT 0x40), halts on an IDLE with
 * nothing to wake it (adsp2115_run returns short), or the cap elapses. */
static void replay_run(uint64_t cap)
{
    uint64_t done = 0;
    while (done < cap) {
        if (dcs_host_soundstat() & 0x40u)
            break;
        uint32_t ran = adsp2115_run(dcs_core(), REPLAY_QUANTUM);
        done += ran;
        if (dcs_host_soundstat() & 0x40u)
            break;
        if (ran < REPLAY_QUANTUM)   /* an IDLE halted the core: no reply is coming without more input */
            break;
    }
}

static void dcs_replay(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        printf("dcsreplay refused cannot open the trace %s\n", path);
        return;
    }
    /* settle the freshly-booted board into its host-command wait loop (DM 0x0403), as MAME's
     * board is before the game's entry -- so the first pre-reset words (0x55AA ...) are taken. */
    dcs_mem_watch(0x0403u);
    int reached = 0;
    dcs_run_to_watch(0x400u, 0x8000000u, &reached);

    unsigned long long soundin_matched = 0, soundin_total = 0, first_bad_line = 0;
    unsigned first_bad_got = 0, first_bad_want = 0;
    unsigned long long n_reset = 0, n_block = 0, n_cmd = 0, n_soundstat = 0, n_soundout = 0;
    unsigned long long line = 0;
    unsigned reset_got = REPLAY_NONE, reset_want = REPLAY_NONE;
    unsigned block_got = REPLAY_NONE, block_want = REPLAY_NONE;
    unsigned booted_got = REPLAY_NONE, booted_want = REPLAY_NONE;
    unsigned version_got = REPLAY_NONE, version_want = REPLAY_NONE;
    int want_booted = 0, want_version = 0;   /* the next SOUNDIN read follows the 1st 0x002A/0x55D4 */
    int seen_002a = 0, seen_55d4 = 0;
    uint16_t prev_ctl = 0x0001u;             /* SOUNDCTL_AT_ENTRY */

    static char buf[4096];
    while (fgets(buf, sizeof buf, f)) {
        line++;
        if (buf[0] == '#')
            continue;
        unsigned long long t;
        char kind[16];
        unsigned long v;
        if (sscanf(buf, "%llu %15s %lx", &t, kind, &v) != 3)
            continue;
        (void)t;
        if (!strcmp(kind, "ip3") || !strcmp(kind, "h3") || !strcmp(kind, "eeee"))
            continue;
        unsigned long cmd = strtoul(kind, NULL, 0);
        uint16_t w = (uint16_t)v;
        switch (cmd) {
        case 0x6906: {   /* SOUNDCTL_W */
            const char *why = dcs_host_soundctl(w);
            if (why)
                printf("dcsreplay soundctl-refused %llu %04x %s\n", line, (unsigned)w, why);
            if (!(prev_ctl & 1u) && (w & 1u)) {   /* reset release: the reboot must post 0x000A */
                n_reset++;
                replay_run(REPLAY_CAP);
            }
            prev_ctl = w;
            break;
        }
        case 0x6908: {   /* SOUNDOUT: a host data word */
            n_soundout++;
            if (w == 0x001au || w == 0x55d0u || w == 0x55d1u)
                n_block++;
            dcs_host_data_w(w);
            if (!(dcs_host_soundstat() & 0x80u)) {   /* it landed in the input latch (not swallowed) */
                n_cmd++;
                if (w == 0x002au && !seen_002a) { seen_002a = 1; want_booted = 1; }
                if (w == 0x55d4u && !seen_55d4) { seen_55d4 = 1; want_version = 1; }
                replay_run(REPLAY_CAP);
            }
            break;
        }
        case 0x6911:     /* SOUNDIN_W: the SOUNDIN acknowledge */
            dcs_host_ack();
            break;
        case 0x690a: {   /* SOUNDIN: the host READ -- the oracle */
            if (!(dcs_host_soundstat() & 0x40u))   /* let a late reply appear; a stale read halts fast */
                replay_run(REPLAY_CAP);
            unsigned m = dcs_host_data_r() & 0xFFFFu;
            soundin_total++;
            if (m == (unsigned)w) {
                soundin_matched++;
            } else if (!first_bad_line) {
                first_bad_line = line;
                first_bad_got = m;
                first_bad_want = w;
            }
            if (reset_want == REPLAY_NONE) { reset_got = m; reset_want = w; }
            else if (block_want == REPLAY_NONE && w != 0x000au) { block_got = m; block_want = w; }
            if (want_booted) { booted_got = m; booted_want = w; want_booted = 0; }
            if (want_version) { version_got = m; version_want = w; want_version = 0; }
            break;
        }
        case 0x6909:     /* SOUNDSTAT: fine timing bits are not the board's -- not compared */
            n_soundstat++;
            break;
        case 0x6907: case 0x690e: case 0x690f: case 0x6910:
            break;       /* SOUNDCTL_R / INTSTAT / INTCTL_W / INTCTL_R: not the SOUNDIN oracle */
        default:
            break;
        }
    }
    if (ferror(f)) {
        printf("dcsreplay refused read error %s\n", path);
        fclose(f);
        return;
    }
    fclose(f);
    printf("dcsreplay soundin %llu %llu %llu %04x %04x\n", soundin_matched, soundin_total,
           first_bad_line, first_bad_got, first_bad_want);
    printf("dcsreplay counts resets %llu blocks %llu commands %llu soundout %llu soundstat %llu\n",
           n_reset, n_block, n_cmd, n_soundout, n_soundstat);
    printf("dcsreplay key reset %04x %04x block %04x %04x booted %04x %04x version %04x %04x\n",
           reset_got, reset_want, block_got, block_want, booted_got, booted_want,
           version_got, version_want);
    /* the PCM the clocked SPORT1 autobuffer streamed into the ring while OSYS ran (Task F8): a
     * non-zero produced count is the real audio flowing, the other half of what IRQ1 unblocks */
    uint64_t pcm_produced = 0, pcm_dropped = 0;
    uint32_t pcm_hw = 0;
    dcs_pcm_stats(&pcm_produced, &pcm_dropped, &pcm_hw);
    printf("dcsreplay pcm produced %llu dropped %llu highwater %x\n",
           (unsigned long long)pcm_produced, (unsigned long long)pcm_dropped, pcm_hw);
}

/* --- the live clocked path (Task 9): replay the trace through dcs_ioctl, the REAL live path ------
 *
 * Unlike dcs_replay (which drives the dcs_host_* responder directly and runs the DSP until each
 * reply), this drives the EXACT live production path: dcs_ioctl -> dcs_ioctl_live -> dcs_advance_to
 * (clock the DSP to the virtual time) -> the real responder. The driver sets the virtual clock
 * (g_vnow) to each trace event's recorded timestamp, so the board advances by virtual time just as
 * the live run does -- the SOUNDSTAT polls between a SOUNDOUT and its SOUNDIN read carry the DSP
 * forward, so the reply is posted by the read's time. Events past `tcap` ns are skipped (the full
 * 150 s is 2.4 G instructions; the first handshake completes ~10.3 s). Boot + activate first. */
static void dcs_clock_replay(const char *path, uint64_t tcap)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        printf("dcsclock refused cannot open the trace %s\n", path);
        return;
    }
    unsigned long long soundin_matched = 0, soundin_total = 0, first_bad_line = 0;
    unsigned first_bad_got = 0, first_bad_want = 0;
    unsigned long long n_reset = 0, line = 0;
    unsigned reset_got = REPLAY_NONE, reset_want = REPLAY_NONE;
    unsigned block_got = REPLAY_NONE, block_want = REPLAY_NONE;
    unsigned booted_got = REPLAY_NONE, booted_want = REPLAY_NONE;
    unsigned version_got = REPLAY_NONE, version_want = REPLAY_NONE;
    int want_booted = 0, want_version = 0, seen_002a = 0, seen_55d4 = 0;

    static char buf[4096];
    while (fgets(buf, sizeof buf, f)) {
        line++;
        if (buf[0] == '#')
            continue;
        unsigned long long t;
        char kind[16];
        unsigned long v;
        if (sscanf(buf, "%llu %15s %lx", &t, kind, &v) != 3)
            continue;
        if (!strcmp(kind, "ip3") || !strcmp(kind, "h3") || !strcmp(kind, "eeee"))
            continue;
        if (t > tcap)
            break;
        unsigned long cmd = strtoul(kind, NULL, 0);
        uint16_t w = (uint16_t)v;
        if (t > g_vnow)                /* advance the virtual clock monotonically to the event */
            g_vnow = t;
        uint32_t val = 0;
        const char *why = NULL;
        switch (cmd) {
        case 0x6906:                   /* SOUNDCTL_W */
            if (dcs_ioctl(&g_cpu, 0x6906, w, &val, &why) < 0)
                printf("dcsclock ioctl-refused %llu %04x %s\n", line, (unsigned)w, why);
            else if (w & 1)
                n_reset++;
            break;
        case 0x6908:                   /* SOUNDOUT */
            dcs_ioctl(&g_cpu, 0x6908, w, &val, &why);
            if (w == 0x002au && !seen_002a) { seen_002a = 1; want_booted = 1; }
            if (w == 0x55d4u && !seen_55d4) { seen_55d4 = 1; want_version = 1; }
            break;
        case 0x6911:                   /* SOUNDIN_W ack */
            dcs_ioctl(&g_cpu, 0x6911, 0, &val, &why);
            break;
        case 0x690a: {                 /* SOUNDIN: the oracle */
            dcs_ioctl(&g_cpu, 0x690a, 0, &val, &why);
            unsigned m = val & 0xFFFFu;
            soundin_total++;
            if (m == (unsigned)w)
                soundin_matched++;
            else if (!first_bad_line) {
                first_bad_line = line;
                first_bad_got = m;
                first_bad_want = w;
            }
            if (reset_want == REPLAY_NONE) { reset_got = m; reset_want = w; }
            else if (block_want == REPLAY_NONE && w != 0x000au) { block_got = m; block_want = w; }
            if (want_booted) { booted_got = m; booted_want = w; want_booted = 0; }
            if (want_version) { version_got = m; version_want = w; want_version = 0; }
            break;
        }
        case 0x6909:                   /* SOUNDSTAT poll: advances the DSP, not compared */
            dcs_ioctl(&g_cpu, 0x6909, 0, &val, &why);
            break;
        default:
            break;
        }
    }
    fclose(f);
    printf("dcsclock soundin %llu %llu %llu %04x %04x\n", soundin_matched, soundin_total,
           first_bad_line, first_bad_got, first_bad_want);
    printf("dcsclock key reset %04x %04x block %04x %04x booted %04x %04x version %04x %04x\n",
           reset_got, reset_want, block_got, block_want, booted_got, booted_want,
           version_got, version_want);
    uint64_t pcm_produced = 0, pcm_dropped = 0;
    uint32_t pcm_hw = 0;
    dcs_pcm_stats(&pcm_produced, &pcm_dropped, &pcm_hw);
    printf("dcsclock pcm produced %llu dropped %llu highwater %x\n",
           (unsigned long long)pcm_produced, (unsigned long long)pcm_dropped, pcm_hw);
    printf("dcsclock instr %llx resets %llu\n", (unsigned long long)dcs_instr_done(), n_reset);
}

int main(void)
{
    dcs_mem_reset(g_bootrom, BOOTROM_WORDS);

    char line[128];
    while (fgets(line, sizeof line, stdin)) {
        char cmd[16];
        unsigned long x, y;
        int fields = sscanf(line, "%15s %lx %lx", cmd, &x, &y);
        if (fields < 1)
            continue;

        if (!strcmp(cmd, "bootrom") && fields >= 3) {
            g_bootrom[x & (BOOTROM_WORDS - 1)] = (uint16_t)y;
        } else if (!strcmp(cmd, "reset")) {
            dcs_mem_reset(g_bootrom, BOOTROM_WORDS);
        } else if (!strcmp(cmd, "sdrcw") && fields >= 3) {
            sdrc_w((uint32_t)x, (uint16_t)y);
        } else if (!strcmp(cmd, "sdrcr") && fields >= 2) {
            printf("sdrc %lx %x\n", x, sdrc_r((uint32_t)x));
        } else if (!strcmp(cmd, "rdm") && fields >= 2) {
            printf("dm %lx %x\n", x, adsp2115_read_dm(dcs_core(), (uint16_t)x));
        } else if (!strcmp(cmd, "wdm") && fields >= 3) {
            adsp2115_write_dm(dcs_core(), (uint16_t)x, (uint16_t)y);
        } else if (!strcmp(cmd, "rpm") && fields >= 2) {
            printf("pm %lx %x\n", x, adsp2115_read_pm(dcs_core(), (uint16_t)x));
        } else if (!strcmp(cmd, "wpm") && fields >= 3) {
            adsp2115_write_pm(dcs_core(), (uint16_t)x, (uint32_t)y);
        } else if (!strcmp(cmd, "setdram") && fields >= 3) {
            dcs_dram()[x & (DCS_DRAM_WORDS - 1)] = (uint16_t)y;
        } else if (!strcmp(cmd, "getdram") && fields >= 2) {
            printf("dram %lx %x\n", x, dcs_dram()[x & (DCS_DRAM_WORDS - 1)]);
        } else if (!strcmp(cmd, "getsram") && fields >= 2) {
            printf("sram %lx %x\n", x, dcs_sram()[x & (DCS_SRAM_WORDS - 1)]);
        } else if (!strcmp(cmd, "dramwords")) {
            printf("dramwords %x\n", DCS_DRAM_WORDS);
        } else if (!strcmp(cmd, "getfault")) {
            const char *f = dcs_mem_fault();
            printf("fault %d %s\n", f ? 1 : 0, f ? f : "ok");
        } else if (!strcmp(cmd, "loadbootrom")) {
            char path[1024];
            if (sscanf(line, "%*s %1023[^\n]", path) != 1) {
                fprintf(stderr, "loadbootrom needs a path\n");
                return 2;
            }
            FILE *rom = fopen(path, "rb");
            if (!rom) {
                printf("loadbootrom refused cannot open the sound ROM\n");
            } else {
                static uint8_t buf[DCS_BOOTROM_BYTES + 16];
                size_t n = fread(buf, 1, sizeof buf, rom);
                char err[256];
                fclose(rom);
                if (dcs_load_bootrom(buf, n, err, sizeof err) != 0)
                    printf("loadbootrom refused %s\n", err);
                else
                    printf("loadbootrom ok\n");
            }
        } else if (!strcmp(cmd, "dcsreplay")) {
            char path[1024];
            if (sscanf(line, "%*s %1023[^\n]", path) != 1) {
                fprintf(stderr, "dcsreplay needs a trace path\n");
                return 2;
            }
            dcs_replay(path);
        /* --- the Task-9 live clocked path (dcs_ioctl / dcs_clock_advance_ns) ------------------ */
        } else if (!strcmp(cmd, "activate")) {
            dcs_activate();
            printf("activate %d\n", dcs_active());
        } else if (!strcmp(cmd, "vnow") && fields >= 2) {
            g_vnow = (uint64_t)x;
        } else if (!strcmp(cmd, "ioctl") && fields >= 3) {
            uint32_t val = 0;
            const char *why = NULL;
            int done = dcs_ioctl(&g_cpu, (uint32_t)x, (uint32_t)y, &val, &why);
            printf("ioctl %d %x %s\n", done, done > 0 ? val : 0u, done < 0 ? why : "ok");
        } else if (!strcmp(cmd, "clockto") && fields >= 2) {
            dcs_clock_advance_ns((uint64_t)x);
            printf("clockto %lx instr %llx stat %x\n", x,
                   (unsigned long long)dcs_instr_done(), dcs_host_soundstat());
        } else if (!strcmp(cmd, "instr")) {
            printf("instr %llx\n", (unsigned long long)dcs_instr_done());
        } else if (!strcmp(cmd, "dcsclock")) {
            char path[1024];
            unsigned long long tcap = 0;
            if (sscanf(line, "%*s %llx %1023s", &tcap, path) != 2) {
                fprintf(stderr, "dcsclock needs <tcap_ns_hex> <trace path>\n");
                return 2;
            }
            dcs_clock_replay(path, (uint64_t)tcap);
        } else if (!strcmp(cmd, "watch") && fields >= 2) {
            dcs_mem_watch((uint32_t)x);
            printf("watch %lx\n", x);
        } else if (!strcmp(cmd, "runto") && fields >= 2) {
            int reached = 0;
            uint64_t instrs = dcs_run_to_watch(RUN_QUANTUM, (uint64_t)x, &reached);
            printf("runto %d %llx %llx\n", reached, (unsigned long long)instrs,
                   (unsigned long long)dcs_mem_watch_reads());
        } else if (!strcmp(cmd, "run") && fields >= 2) {
            uint32_t ran = adsp2115_run(dcs_core(), (uint32_t)x);
            printf("ran %x %llx %x\n", ran, (unsigned long long)dcs_mem_watch_reads(),
                   adsp2115_reg(dcs_core(), ADSP_PC));
        } else if (!strcmp(cmd, "runq") && fields >= 3) {
            /* run <x> cycles in <y>-cycle quanta: adsp2115_run services interrupts only at a
             * quantum boundary, so a small quantum lets the internal timer's IRQ dispatch its ISR
             * (the SPORT-tx cadence in test_sport_produces_stereo). */
            uint64_t total = 0;
            uint32_t q = (uint32_t)y ? (uint32_t)y : 1;
            while (total < x) {
                uint32_t ask = (x - total) < q ? (uint32_t)(x - total) : q;
                uint32_t ran = adsp2115_run(dcs_core(), ask);
                total += ran;
                if (ran < ask)   /* an IDLE halted the core with nothing to wake it */
                    break;
            }
            printf("ranq %llx %x\n", (unsigned long long)total, adsp2115_reg(dcs_core(), ADSP_PC));
        /* --- the Task-7 host-latch responder (dcs_host_*) ------------------------------------ */
        } else if (!strcmp(cmd, "soundctl") && fields >= 2) {
            const char *why = dcs_host_soundctl((uint16_t)x);
            if (why)
                printf("soundctl refused %s\n", why);
            else
                printf("soundctl ok\n");
        } else if (!strcmp(cmd, "dataw") && fields >= 2) {
            dcs_host_data_w((uint16_t)x);
        } else if (!strcmp(cmd, "datar")) {
            printf("datar %x\n", dcs_host_data_r());
        } else if (!strcmp(cmd, "ackw")) {
            dcs_host_ack();
        } else if (!strcmp(cmd, "soundstat")) {
            printf("soundstat %x\n", dcs_host_soundstat());
        } else if (!strcmp(cmd, "intstat")) {
            printf("intstat %x\n", dcs_host_intstat());
        } else if (!strcmp(cmd, "fifow")) {
            dcs_host_fifo_write(0);
        } else if (!strcmp(cmd, "fifor")) {
            printf("fifor %x\n", dcs_host_fifo_read());
        } else if (!strcmp(cmd, "fifofill")) {
            printf("fifofill %x\n", dcs_host_fifo_fill());
        } else if (!strcmp(cmd, "irq2")) {
            printf("irq2 %d\n", dcs_host_irq2());
        /* --- the Task-8 SPORT1 -> PCM ring output path ---------------------------------------- */
        } else if (!strcmp(cmd, "set") && fields >= 3) {
            adsp2115_set_reg(dcs_core(), (int)x, (uint32_t)y);
        } else if (!strcmp(cmd, "pcmreset")) {
            dcs_pcm_reset();
        } else if (!strcmp(cmd, "sportfeed") && fields >= 3) {
            dcs_sport_feed((int)x, (uint32_t)y);
        } else if (!strcmp(cmd, "sportramp") && fields >= 2) {
            for (uint32_t k = 0; k < (uint32_t)x; k++)   /* feed a ramp: word k = k & 0xffff */
                dcs_sport_feed(1, (uint16_t)k);
        } else if (!strcmp(cmd, "pcmcap")) {
            printf("pcmcap %x\n", DCS_PCM_RING_CAP);
        } else if (!strcmp(cmd, "pcmdrain") && fields >= 2) {
            pcm_drain_print((uint64_t)x);
        } else if (!strcmp(cmd, "pcmstats")) {
            uint64_t produced, dropped;
            uint32_t high_water;
            dcs_pcm_stats(&produced, &dropped, &high_water);
            printf("pcmstats %llx %llx %x\n", (unsigned long long)produced,
                   (unsigned long long)dropped, high_water);
        } else if (!strcmp(cmd, "pcmfullhook")) {
            dcs_pcm_set_full_hook(sink_full, NULL);
        } else if (!strcmp(cmd, "pcmsink")) {
            sink_full(NULL); /* the frames still in the ring */
            printf("pcmsink %llx %d\n", (unsigned long long)sink_frames, sink_ordered);
        } else if (!strcmp(cmd, "pcmrate")) {
            printf("pcmrate %x\n", dcs_pcm_rate());
        } else if (!strcmp(cmd, "pcmconcurrent") && fields >= 2) {
#ifdef DCS_DRIVER_THREADS
            pcm_concurrent((uint32_t)x);
#else
            fprintf(stderr, "pcmconcurrent needs the threaded build (-DDCS_DRIVER_THREADS)\n");
            return 2;
#endif
        } else {
            fprintf(stderr, "bad command: %s", line);
            return 2;
        }
    }
    return 0;
}
