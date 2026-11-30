// license:BSD-3-Clause
// copyright-holders:Aaron Giles
// adapted for carnevil-recomp from src/mame/shared/dcs.cpp
//
// Portions adapted: the SDRC ASIC and the DCS2 bank/RAM mapping at the foot of this file
// (sdrc_remap_memory / sdrc_update_bank_pointers / sdrc_w / sdrc_r, the SDRC register bit
// layout and the 2 MB DRAM / ROM-page / SRAM map). The host-latch responder above it is the
// project's own M3 code and is not adapted from MAME.
//
/* dcs.c: the DCS sound board as the game sees it through the IOASIC, without its
 * processor: SOUNDCTL, SOUNDOUT, SOUNDSTAT and SOUNDIN (the `ioasic:` ioctls 0x6906 to 0x690A
 * and 0x6911, loader-services.md section 3), the sound FIFO's fill, INTSTAT, and the IOASIC's
 * interrupt line IP3.
 *
 * docs/analysis/dcs-handshake.md is the reference, with the measured exchange of run A
 * (mame/m2-facts/dcs-trace.txt, "line" below is a line of that file). The board's replies come
 * from a state machine over the words the game sends: a reset through SOUNDCTL, the boot
 * loader's commands (0x001A blocks, 0x002A), the downloaded program's commands (0x55D0 and
 * 0x55D1 blocks, 0x55D4 and the commands without a reply); a block's reply is the 16-bit sum
 * of its data words. A word the state machine does not know where a command is expected, and
 * a request whose answer was never measured, stop.
 *
 * Timing is not the board's: its own processor decides when it takes a word and when a reply
 * appears, and that is not emulated. The rule instead is never slower than the board: a reply
 * appears after the smallest delay the trace shows for its kind (none for a block's sum), bit
 * 0x80 (the board can take a word) is always set, and bit 0x8000 is set throughout the state
 * in which the trace first shows it. dcs-handshake.md, "Known gaps in the responder", gives
 * what that changes.
 */
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hw.h"
#include "machine.h"

/* --- the measured constants ------------------------------------------------------------- */

/* SOUNDCTL at the game's entry: the first 0x6907 read, line 8 (measured). */
#define SOUNDCTL_AT_ENTRY 0x0001u

/* Reply delays, from the SOUNDOUT or SOUNDCTL write that completes the request to the time
 * the reply appears, each below the shortest the trace allows (the time of the last poll that
 * did not yet see it, rounded down to a microsecond), so the model is never later (measured):
 * - after a reset, from the SOUNDCTL write that releases it: 2.027 to 11.207 ms (the four
 *   resets: write lines 11, 4,035, 399,705, 400,706; first polls seeing it 4,029, 13,913,
 *   400,700, 404,084); the shortest is 2,027,407 ns (lines 399,705 to 400,699);
 * - after 0x002A: 1.048 and 2.012 ms (writes 60,565 and 450,736; first seen 61,580 and
 *   452,676); the shortest is 1,047,914 ns;
 * - after 0x55D4: 4.294 to 6.203 ms (writes 77,989, 395,543, 469,085; first seen 83,981,
 *   399,699, 474,140); the shortest is 4,293,614 ns.
 * A block's sum was seen at the first poll after its last data word in all 30 blocks (1.19
 * to 6.44 us later): no delay. */
#define DCS_RESET_REPLY_NS 2027000u
#define DCS_BOOTED_REPLY_NS 1047000u
#define DCS_VERSION_REPLY_NS 4293000u

/* The recorded replies with no rule known (dcs-handshake.md, "Which replies are rules and
 * which are recorded values"): the same word at every occurrence in the trace. */
#define REPLY_RESET 0x000Au   /* after a reset and after a boot block: lines 4,030 ... 60,563 */
#define REPLY_BOOTED 0x000Cu  /* after 0x002A: lines 61,581 and 452,677 */
#define REPLY_VERSION 0x0223u /* after 0x55D4: lines 83,982, 399,700, 474,141 */

/* A word of the board whose value was never measured: the one waiting at the game's entry
 * (the first SOUNDSTAT read, line 4, shows bit 0x40, and no SOUNDIN read precedes the reset
 * that drops it), and the reply to 0x00B9 (bit 0x40 at line 2,910,972, never read). */
#define WORD_UNMEASURED 0xFFFFFFFFu

/* The sound FIFO: 512 words. The game's one IP3 handler wrote 512 (hardware-usage.md,
 * "By GAME.EXE's own code"), after which SOUNDSTAT shows 0x30 (full and half full) at every
 * read and before which 0x08 (empty) at every read (measured, the trace's 1,268,828 and
 * 411,004 reads). That 0x10 starts at half the size is inferred from the bit's place between
 * the empty and full bits; no fill between 0 and 512 was observed. */
#define FIFO_WORDS 512u

/* --- the state -------------------------------------------------------------------------- */

/* The board's state (dcs-handshake.md, "The exchange in attract mode"). */
enum board {
    B_ENTRY,   /* as at the game's entry, before its first reset */
    B_HELD,    /* SOUNDCTL bit 0 clear: in reset */
    B_BOOT,    /* after a reset: the boot loader, which takes 0x001A blocks and 0x002A */
    B_PROGRAM, /* after 0x002A: the downloaded program */
};
static const char *const BOARD_NAME[] = {"entry", "held in reset", "boot", "program"};

/* What a command word does once its header or arguments are in. */
enum action {
    A_NONE,       /* nothing the game can see */
    A_BOOT_BLOCK, /* header start, end, space: the data, then their sum and 0x000A */
    A_BANK_BLOCK, /* header start high, start low, end high, end low: the data, their sum */
    A_BOOTED,     /* 0x000C, and the program runs */
    A_VERSION,    /* 0x0223 */
    A_UNREAD,     /* a reply whose value was never measured; once a word waits, as A_UNSEEN */
    A_UNSEEN,     /* whether it replies cannot be seen: taken only while a word waits */
};

struct command {
    uint16_t word;
    uint8_t states; /* the states (1 << enum board) that take it */
    uint8_t words;  /* header or argument words after it */
    uint8_t action;
    uint8_t pinned; /* 1: the arguments must be the measured ones in args */
    uint16_t args[3];
};

#define IN(s) (1u << (s))
/* Every command word of the trace, in the states the trace shows it in (dcs-handshake.md,
 * steps 2 to 15, and the corrections there for 0x00B9), with how often the trace has it
 * (measured). The download commands (0x001A, 0x55D0, 0x55D1) take any addresses and lengths
 * by rule: their reply is computed from the words. The other commands with arguments are
 * pinned to the one pattern the trace shows: what the board does with another was never
 * seen, so it stops. */
static const struct command COMMANDS[] = {
    {0x55AA, IN(B_ENTRY) | IN(B_PROGRAM), 1, A_NONE, 1, {0xC837}}, /* 3: steps 2, 11, 13 */
    {0x001A, IN(B_BOOT), 3, A_BOOT_BLOCK, 0, {0}},                 /* 8: step 5 */
    {0x002A, IN(B_BOOT), 0, A_BOOTED, 0, {0}},                     /* 2: step 6 */
    {0x55D0, IN(B_PROGRAM), 4, A_BANK_BLOCK, 0, {0}},              /* 14: steps 7, 10 */
    {0x55D1, IN(B_PROGRAM), 4, A_BANK_BLOCK, 0, {0}},              /* 8: step 14 */
    {0x55D2, IN(B_PROGRAM), 0, A_NONE, 0, {0}},                    /* 10: steps 10, 14 */
    {0x55D3, IN(B_PROGRAM), 0, A_NONE, 0, {0}},                    /* 13: 8, 10, 11, 14 */
    {0x55D4, IN(B_PROGRAM), 0, A_VERSION, 0, {0}},                 /* 3: step 9 */
    {0x55B2, IN(B_PROGRAM), 1, A_NONE, 1, {0xBB44}},               /* 2: steps 11, 13 */
    {0x55AE, IN(B_PROGRAM), 1, A_NONE, 1, {0x0100}},               /* 2: steps 13, 15 */
    {0x55D7, IN(B_PROGRAM), 3, A_NONE, 1, {0x0000, 0xFF00, 0x0000}}, /* 1: step 14 */
    {0x00B9, IN(B_PROGRAM), 2, A_UNREAD, 1, {0xFF7F, 0x8000}},     /* 1: step 15 (3 in 600 s) */
    /* The 600 s capture (mame/m2-facts/dcs-trace-600.txt; dcs-handshake.md, "After 150 s"):
     * three more commands of 0x00B9's shape and arguments, each sent while the word the first
     * 0x00B9 raised still waits unread, so nothing the game reads shows whether they reply */
    {0x00BB, IN(B_PROGRAM), 2, A_UNSEEN, 1, {0xFF7F, 0x8000}},     /* 2 in 600 s */
    {0x00B7, IN(B_PROGRAM), 2, A_UNSEEN, 1, {0xFF7F, 0x8000}},     /* 2 in 600 s */
    {0x0059, IN(B_PROGRAM), 2, A_UNSEEN, 1, {0xFF7F, 0x8000}},     /* 2 in 600 s */
};
#define N_COMMANDS (sizeof COMMANDS / sizeof COMMANDS[0])

/* The words the board has sent and the game has not acknowledged, oldest first. At most two
 * are ever outstanding (a boot block's sum and its 0x000A); a third is a request the trace
 * does not show, so it stops. */
#define QUEUE_MAX 2

static struct {
    enum board board;
    uint32_t soundctl;
    uint32_t latch; /* SOUNDIN: the last word the board showed */
    struct {
        uint32_t word;
        uint64_t at; /* when it appears, virtual ns */
    } queue[QUEUE_MAX];
    int queued;
    /* the command being received (NULL between commands), its header or argument words so
     * far, the data words still to come and their sum */
    const struct command *cmd;
    uint32_t header[4];
    uint32_t got;
    uint64_t data_left; /* a guest-given length: only ever counted down */
    uint16_t sum;
    uint32_t fifo;      /* sound FIFO words written, never drained (see dcs_fifo_write) */
    uint16_t unseen;    /* the A_UNSEEN command after which the queue's depth is not known */
    uint64_t data_words;
    uint32_t raises;
} d;

/* --- the live clocked board (M5 Task 9) --------------------------------------------------------
 *
 * When the run has a `--sound-rom` (check_sound_rom -> dcs_load_bootrom -> dcs_activate), the live
 * DCS ioctl path switches from the synthesised stub above to the REAL booted DSP+SDRC board (the
 * dcs_host_* responder below), and the board is CLOCKED from the virtual clock on the machine
 * thread. The board advances to instr = floor(now_ns * DCS_ADSP_HZ / 1e9) -- a pure deterministic
 * function of virtual time, NO host-clock read -- stepping the F8 reg-timer + SPORT0 timer so SPORT1
 * streams into the PCM ring. Without a `--sound-rom` (CI / no-BYO) live.active stays 0 and everything
 * keeps running the stub, so the 150 s CI trace and test_boot timings are unchanged. */
static struct {
    int      active;      /* the real board is clocked into the live run (--sound-rom present) */
    int      held;        /* SOUNDCTL bit 0 clear: the board is in reset, the DSP does not run */
    uint64_t instr_done;  /* DSP instructions executed so far (the vclock-driven counter) */
    uint16_t soundctl;    /* the live SOUNDCTL latch (0x6907 read), as last written */
} live;

/* CARNEVIL_SOUND_LOG: one stderr line per second of guest time (FIFO words written by the host
 * and read by the DSP, SOUNDOUT words, the FIFO fill), and every SOUNDCTL write, so a sound
 * problem in an interactive session can be placed against the game's own timeline. */
static struct { uint64_t fw, fr, so, next; int on; } slog = {.on = -1};
static int slog_on(void)
{
    if (slog.on < 0)
        slog.on = getenv("CARNEVIL_SOUND_LOG") ? 1 : 0;
    return slog.on;
}

static void     dcs_advance_to(uint64_t now_ns);
static int      dcs_ioctl_live(cpu_t *c, uint32_t cmd, uint32_t arg, uint32_t *out,
                               const char **why);
static void     dcs_clock_event(void *arg);

/* The reason dcs_ioctl gives the loader to stop on (hw.h): fail formats it and returns it,
 * and every function on the way returns it at once, so nothing runs after the point the
 * request was refused. */
static char reason[512];

static const char *fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static const char *fail(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(reason, sizeof reason, fmt, ap);
    va_end(ap);
    return reason;
}

/* --- the reply queue -------------------------------------------------------------------- */

static void appear_event(void *arg);

/* The clock event that re-derives IP3 when the oldest word appears (so an INTCTL that enables
 * INTSTAT bit 0x40 sees it on time): one at most, for the oldest word. */
static void schedule(uint64_t now)
{
    vclock_cancel(appear_event, NULL);
    if (d.queued > 0 && d.queue[0].at > now)
        vclock_at(d.queue[0].at, appear_event, NULL);
}

static void appear_event(void *arg)
{
    (void)arg;
    dcs_irq_update(NULL);
}

/* NULL, or the reason (fail) */
static const char *reply(cpu_t *c, uint32_t word, uint64_t delay)
{
    uint64_t now = vclock_now(c);
    if (d.queued == QUEUE_MAX)
        return fail("sound board: a reply 0x%04X with %d words unacknowledged (the trace "
                    "never has more than %d)", (unsigned)word, d.queued, QUEUE_MAX);
    d.queue[d.queued].word = word;
    d.queue[d.queued].at = now + delay;
    /* a later word never appears before an earlier one */
    if (d.queued > 0 && d.queue[d.queued].at < d.queue[d.queued - 1].at)
        d.queue[d.queued].at = d.queue[d.queued - 1].at;
    d.queued++;
    schedule(now);
    return NULL;
}

/* Bit 0x40: the oldest unacknowledged word has appeared (dcs-handshake.md, "The status bits"). */
static int waiting(uint64_t now)
{
    return d.queued > 0 && d.queue[0].at <= now;
}

static void drop_queue(uint64_t now)
{
    d.queued = 0;
    schedule(now);
}

/* --- status ----------------------------------------------------------------------------- */

/* SOUNDSTAT's FIFO bits (the trace: 0x08 before the handler's writes, 0x30 after). */
static uint32_t fifo_bits(void)
{
    uint32_t bits = 0;
    if (d.fifo == 0)
        bits |= 0x08u;
    if (d.fifo >= FIFO_WORDS / 2)
        bits |= 0x10u;
    if (d.fifo >= FIFO_WORDS)
        bits |= 0x20u;
    return bits;
}

/* SOUNDSTAT (dcs-handshake.md, "The status bits", and "Known gaps in the responder"): 0x80
 * always (never slower than the board, which took every word well inside the 25 ms timeout);
 * 0x40 while a word waits; 0x8000 throughout the program state, where the trace first shows it
 * (line 61,279, after the 0x002A write of line 60,565; never set before, cleared by every
 * reset); the FIFO bits. Bits 0x0100 and 0x0200 are not modelled (read as 0): they change when
 * the board posts certain replies, at the board's times, and no game routine tests them
 * (loader-services.md section 5: the masks 0x40, 0x80 and 0x8080). */
static uint32_t soundstat(uint64_t now)
{
    uint32_t v = 0x80u | fifo_bits();
    if (waiting(now))
        v |= 0x40u;
    if (d.board == B_PROGRAM)
        v |= 0x8000u;
    return v;
}

uint32_t dcs_intstat(cpu_t *c)
{
    /* the live clocked board derives INTSTAT from the real latch + FIFO (dcs_host_intstat) */
    if (live.active)
        return dcs_host_intstat();
    /* INTSTAT (dcs-handshake.md, "The IOASIC interrupt"): 0x2000 and 0x0001 in every measured
     * value (entry 0x20C9, lines 785,710 and 785,711: 0x2089, 0x2081); 0x0080 and 0x0040 as
     * SOUNDSTAT's (board ready, word waiting: 0x40 set at the entry with a word waiting, clear
     * at the IP3 with none); 0x0008 while the sound FIFO is empty (cleared by the handler's
     * FIFO writes between its two reads). */
    uint64_t now = c ? vclock_now(c) : machine.now;
    uint32_t v = 0x2001u | 0x80u;
    if (waiting(now))
        v |= 0x40u;
    if (d.fifo == 0)
        v |= 0x08u;
    return v;
}

void dcs_irq_update(cpu_t *c)
{
    /* The level (dcs-handshake.md, "The IOASIC interrupt", inferred from the one IP3): INTCTL
     * bit 0 set and an INTSTAT bit among bits 1 to 15 set whose INTCTL bit is set too. INTCTL
     * 0x4008 with INTSTAT 0x2089 gave none; 0x4009 gave it at once (line 785,707). The
     * loader's default IP3 work clears INTCTL bit 0, which makes the level false (irq.c). */
    uint32_t ctl = machine.intctl & 0xFFFFu;
    int level = (ctl & 1u) && (dcs_intstat(c) & ctl & 0xFFFEu);
    int pending = (machine.cause_ip & 0x800u) != 0;
    if (level && !pending) {
        irq_raise(3);
        d.raises++;
        if (c)
            vclock_reload(c);
    } else if (!level && pending) {
        irq_clear(3);
    }
}

/* --- the command state machine ---------------------------------------------------------- */

/* A command's header or arguments are in: start its data or act. NULL, or the reason (fail),
 * as for every function below. */
static const char *command_done(cpu_t *c)
{
    const struct command *k = d.cmd;
    uint32_t *h = d.header;
    const char *why;
    switch (k->action) {
    case A_BOOT_BLOCK: /* start, end, space: (end - start + 1) words, twice that for space 0
                        * (dcs-handshake.md, step 5) */
        if (h[1] < h[0])
            return fail("sound board: 0x001A block with end 0x%04X before start 0x%04X",
                        (unsigned)h[1], (unsigned)h[0]);
        if (h[2] > 1)
            return fail("sound board: 0x001A block with space %u (the trace has 0 and 1)",
                        (unsigned)h[2]);
        d.data_left = (uint64_t)(h[1] - h[0] + 1) * (h[2] ? 1 : 2);
        d.sum = 0;
        return NULL;
    case A_BANK_BLOCK: { /* 32-bit start and end: (end - start + 1) words (step 7) */
        uint32_t start = h[0] << 16 | h[1], end = h[2] << 16 | h[3];
        if (end < start)
            return fail("sound board: 0x%04X block with end 0x%08X before start 0x%08X",
                        (unsigned)k->word, (unsigned)end, (unsigned)start);
        d.data_left = (uint64_t)(end - start) + 1;
        d.sum = 0;
        return NULL;
    }
    case A_BOOTED: /* 0x000C, a recorded constant, and the downloaded program runs */
        d.board = B_PROGRAM;
        if ((why = reply(c, REPLY_BOOTED, DCS_BOOTED_REPLY_NS)))
            return why;
        break;
    case A_VERSION: /* 0x0223, a recorded constant (plausibly the firmware version) */
        if ((why = reply(c, REPLY_VERSION, DCS_VERSION_REPLY_NS)))
            return why;
        break;
    case A_UNREAD: /* bit 0x40 came up after 0x00B9's last word; its value was never read and
                    * its time is unknown (somewhere in 22.6 to 132.5 s): at once. Its later
                    * sends (251.7 and 480.9 s in the 600 s capture) find that word still
                    * waiting, so they are A_UNSEEN */
        if (waiting(vclock_now(c)))
            d.unseen = k->word;
        else if ((why = reply(c, WORD_UNMEASURED, 0)))
            return why;
        break;
    case A_UNSEEN: /* the board may or may not queue a reply: while a word already waits, every
                    * status bit the game reads is the same either way (0x40 is set by the
                    * waiting word, 0x80 is the board's readiness); only the queue's depth is
                    * unknown, and the acknowledgement that would show it stops (dcs_ioctl) */
        if (!waiting(vclock_now(c)))
            return fail("sound board: 0x%04X with no word waiting: whether it replies, and "
                        "what, was never seen (in MAME's 600 s it always came while 0x00B9's "
                        "word waited)", (unsigned)k->word);
        d.unseen = k->word;
        break;
    default:
        break;
    }
    d.cmd = NULL;
    return NULL;
}

/* The last data word of a block is in: its reply (dcs-handshake.md, "Which replies are rules"). */
static const char *block_done(cpu_t *c)
{
    const char *why;
    if ((why = reply(c, d.sum, 0)))
        return why;
    if (d.cmd->action == A_BOOT_BLOCK && (why = reply(c, REPLY_RESET, 0)))
        return why;
    d.cmd = NULL;
    return NULL;
}

static const char *soundout(cpu_t *c, uint32_t w)
{
    if (d.board == B_HELD)
        return fail("sound board: SOUNDOUT 0x%04X while the board is held in reset (SOUNDCTL "
                    "0x%04X)", (unsigned)w, (unsigned)d.soundctl);
    if (d.cmd && d.got == d.cmd->words) { /* inside a block: data, consumed by its length */
        d.sum = (uint16_t)(d.sum + w);
        d.data_words++;
        if (--d.data_left == 0)
            return block_done(c);
        return NULL;
    }
    if (d.cmd) { /* a header or argument word */
        if (d.cmd->pinned && w != d.cmd->args[d.got])
            return fail("sound board: 0x%04X argument %u is 0x%04X, not the measured 0x%04X "
                        "(%s state): what the board does with it was never seen",
                        (unsigned)d.cmd->word, (unsigned)d.got + 1, (unsigned)w,
                        (unsigned)d.cmd->args[d.got], BOARD_NAME[d.board]);
        d.header[d.got++] = w;
        if (d.got == d.cmd->words)
            return command_done(c);
        return NULL;
    }
    for (size_t i = 0; i < N_COMMANDS; i++) {
        if (COMMANDS[i].word == w && (COMMANDS[i].states & IN(d.board))) {
            d.cmd = &COMMANDS[i];
            d.got = 0;
            if (d.cmd->words == 0)
                return command_done(c);
            return NULL;
        }
    }
    return fail("sound board: SOUNDOUT 0x%04X is not a command the board takes in the %s state",
                (unsigned)w, BOARD_NAME[d.board]);
}

/* SOUNDCTL bit 0 clear holds the board in reset and drops what it was doing; set again, the
 * board's boot loader starts and sends 0x000A (dcs-handshake.md, step 3; the 0x0001 and
 * 0x000F writes of step 13 leave bit 0 set and reset nothing). Other bits are stored only,
 * and only the values the game wrote are taken (measured: 0x0000 4 times, 0x0001 5 times,
 * 0x000F once). */
static const char *soundctl(cpu_t *c, uint32_t v)
{
    uint64_t now = vclock_now(c);
    uint32_t old = d.soundctl;
    if (v != 0x0000u && v != 0x0001u && v != 0x000Fu)
        return fail("sound board: SOUNDCTL write 0x%04X (the game wrote 0x0000, 0x0001 and "
                    "0x000F only)", (unsigned)v);
    d.soundctl = v;
    if ((old & 1u) && !(v & 1u)) {
        d.board = B_HELD;
        d.cmd = NULL;
        d.unseen = 0; /* the reset empties the queue, whatever it held */
        drop_queue(now);
    } else if (!(old & 1u) && (v & 1u)) {
        d.board = B_BOOT;
        return reply(c, REPLY_RESET, DCS_RESET_REPLY_NS);
    }
    return NULL;
}

/* --- the interface ---------------------------------------------------------------------- */

void dcs_reset(void)
{
    vclock_cancel(appear_event, NULL);
    vclock_cancel(dcs_clock_event, NULL);
    memset(&d, 0, sizeof d); /* no command under way, the FIFO empty, the counters 0 */
    d.board = B_ENTRY;
    d.soundctl = SOUNDCTL_AT_ENTRY;
    d.latch = WORD_UNMEASURED;
    d.queue[0].word = WORD_UNMEASURED; /* the word waiting at the entry (line 4, measured) */
    d.queue[0].at = 0;
    d.queued = 1;
    /* the live clocked board is inactive until --sound-rom activates it (dcs_activate); hw_reset
     * runs this before check_sound_rom, so a plain run starts on the stub */
    live.active = 0;
    live.held = 0;
    live.instr_done = 0;
    live.soundctl = SOUNDCTL_AT_ENTRY;
}

void dcs_fifo_write(cpu_t *c, uint32_t value)
{
    /* the live clocked board uses the real drainable FIFO (the board consumes it); the stub below
     * is the no-ROM fallback and stays exactly as measured so the CI trace is unchanged */
    if (live.active) {
        dcs_host_fifo_write((uint16_t)(value & 0xFFFFu)); /* the IOASIC takes the low 16 bits */
        dcs_irq_update(c);
        return;
    }
    /* Nothing drains the FIFO: the trace has one IP3 in 150 s, so the board never emptied it
     * again in attract mode (inferred); a word to a full FIFO was never measured. */
    if (d.fifo == FIFO_WORDS)
        hw_stop(c, SNDFIFO_PHYS, 4, 1, 0, "the sound FIFO is full (%u words) and the model "
                "does not drain it", FIFO_WORDS);
    d.fifo++;
    dcs_irq_update(c);
}

int dcs_ioctl(cpu_t *c, uint32_t cmd, uint32_t arg, uint32_t *out, const char **why)
{
    /* the live clocked board: catch up the DSP to virtual time, then service through the real
     * dcs_host_* responder (dcs_ioctl_live). Without a --sound-rom this is never taken: the stub
     * below serves the run, trace-neutral. */
    if (live.active)
        return dcs_ioctl_live(c, cmd, arg, out, why);
    uint64_t now = vclock_now(c);
    switch (cmd) {
    case 0x6906: /* SOUNDCTL write */
        if ((*why = soundctl(c, arg & 0xFFFFu)))
            return -1;
        break;
    case 0x6907: /* SOUNDCTL read */
        *out = d.soundctl;
        return 1;
    case 0x6908: /* SOUNDOUT write */
        if ((*why = soundout(c, arg & 0xFFFFu)))
            return -1;
        break;
    case 0x6909: /* SOUNDSTAT read */
        *out = soundstat(now);
        return 1;
    case 0x690A: { /* SOUNDIN read: the waiting word, or the last one again (the "Rules") */
        uint32_t w = waiting(now) ? d.queue[0].word : d.latch;
        /* after an A_UNSEEN command the word shown would rest on the replies being read in
         * order, which was never seen: the read stops, as the acknowledgement does */
        if (d.unseen) {
            *why = fail("sound board: SOUNDIN 0x690A read after 0x%04X, whose reply (if any) "
                        "was never seen: which word the board then shows is not known",
                        (unsigned)d.unseen);
            return -1;
        }
        if (w == WORD_UNMEASURED) {
            *why = fail("sound board: SOUNDIN 0x690A read of a word whose value was not "
                        "measured (%s)", waiting(now) ? "the one waiting" : "none has been sent");
            return -1;
        }
        d.latch = w;
        *out = w;
        return 1;
    }
    case 0x6911: /* SOUNDIN write 0: the acknowledgement, which takes the waiting word away */
        if ((arg & 0xFFFFu) != 0) {
            *why = fail("sound board: SOUNDIN write 0x%04X (the game writes 0 only)",
                        (unsigned)(arg & 0xFFFFu));
            return -1;
        }
        if (d.unseen) {
            *why = fail("sound board: SOUNDIN acknowledged after 0x%04X, whose reply (if any) "
                        "was never seen: whether another word then waits is not known",
                        (unsigned)d.unseen);
            return -1;
        }
        if (waiting(now)) {
            d.latch = d.queue[0].word; /* SOUNDIN keeps it */
            for (int i = 1; i < d.queued; i++)
                d.queue[i - 1] = d.queue[i];
            d.queued--;
            schedule(now);
        }
        break;
    default:
        *why = fail("sound board: ioctl 0x%04X is not a sound-board command", (unsigned)cmd);
        return -1;
    }
    dcs_irq_update(c);
    return 0;
}

int dcs_queued(void)
{
    return d.queued;
}

uint64_t dcs_data_words(void)
{
    return d.data_words;
}

uint32_t dcs_ip3_raises(void)
{
    return d.raises;
}

/* =====================================================================================
 * The SDRC ASIC and the DCS2 bank/RAM mapping (M5 Task 5)
 *
 * Adapted from MAME's src/mame/shared/dcs.cpp: the SDRC register bit layout, sdrc_w / sdrc_r,
 * sdrc_remap_memory and sdrc_update_bank_pointers, and the DCS2 2115 data/program maps. The
 * board is the DCS2 configuration with set_dram_in_mb(2): the 2 MB sound DRAM is a separate
 * array from the bootrom, so the board is always "RAM-based" in dcs.cpp's terms (the ROM-based
 * arm of sdrc_update_bank_pointers, where the sound data IS the bootrom, never runs on this
 * board and is omitted).
 *
 * MAME installs the SRAM / ROM-page / DRAM-page windows into the ADSP data and program spaces
 * on each remap. Here the windows are decoded live from the SDRC registers in the bus vtable
 * (sdrc_dm_read/write, sdrc_pm_cell), so the only durable derived state is the two bank-pointer
 * set_base targets (rom_page_base, dram_page_base) that sdrc_update_bank_pointers maintains.
 * ===================================================================================== */

/* The SDRC register bit fields (dcs.cpp, reg 0480-0482). The board's state M.sdrc.reg[]. */
#define SDRC_ROM_ST  ((M.sdrc.reg[0] >> 0) & 3)   /* 0=0000, 1=3000, 2=3400, 3=none */
#define SDRC_ROM_SZ  ((M.sdrc.reg[0] >> 4) & 1)   /* 0=4k words, 1=1k words */
#define SDRC_ROM_MS  ((M.sdrc.reg[0] >> 5) & 1)   /* 0=boot memory, 1=data memory */
#define SDRC_ROM_PG  ((M.sdrc.reg[0] >> 7) & 7)   /* ROM page select 0-7 */
#define SDRC_SM_EN   ((M.sdrc.reg[0] >> 11) & 1)  /* SRAM enable */
#define SDRC_SM_BK   ((M.sdrc.reg[0] >> 12) & 1)  /* SRAM bank 0/1 */
#define SDRC_SMODE   ((M.sdrc.reg[0] >> 13) & 7)  /* security mode (write only) */
#define SDRC_DM_ST   ((M.sdrc.reg[1] >> 0) & 3)   /* 0=none, 1=0000, 2=3000, 3=3400 */
#define SDRC_DM_PG   ((M.sdrc.reg[2] >> 0) & 0x7ff) /* DRAM page */

/* --- the real host-latch + HLE responder state (M5 Task 7), part of the board M -------------
 *
 * Adapted from MAME's src/mame/shared/dcs.cpp "DCS COMMUNICATIONS" and "DATA TRANSFER HLE"
 * sections. The CarnEvil DCS2 (seattle.cpp) configuration: set_dram_in_mb(2), set_auto_ack(false),
 * ENABLE_HLE_TRANSFERS. Reached ONLY through the harness (dcs_driver.c); the live run keeps the
 * synthesised stub above, so the 150 s trace is unchanged here (Task 9 does the live switch). */
#define LCTRL_OUTPUT_EMPTY 0x0400u   /* dcs.cpp: output latch holds no word for the host */
#define LCTRL_INPUT_EMPTY  0x0800u   /* dcs.cpp: input latch holds no word for the DSP */
#define DCS_FIFO_WORDS     512u      /* the sound FIFO depth (dcs-handshake.md) */

struct dcs_host {
    uint16_t latch_control;  /* LCTRL_OUTPUT_EMPTY | LCTRL_INPUT_EMPTY (dcs.cpp m_latch_control) */
    uint16_t input_data;     /* host -> DSP word (m_input_data) */
    uint16_t output_data;    /* DSP -> host word (m_output_data) */
    uint16_t output_control; /* the 3 extra DSP->host lines (m_output_control / data2) */
    int last_input_empty;    /* the input_empty_cb line as last driven (SOUNDSTAT 0x80 mirror) */
    int last_output_full;    /* the output_full_cb line (SOUNDSTAT 0x40: a word waits) */
    int program;             /* SOUNDSTAT 0x8000: the uploaded program state (0x002A seen) */
    int irq2;                /* the ADSP IRQ2 line state as last driven to the core */
    uint32_t fifo;           /* the sound FIFO fill; now DRAINS as the board consumes it */
    /* the sound FIFO's DATA (midwayic.cpp m_fifo / m_fifo_in / m_fifo_out): the host streams
     * audio through it and the DSP reads it at DM 0x0404-0x0407 */
    uint16_t fifo_data[DCS_FIFO_WORDS];
    uint32_t fifo_in, fifo_out;
    /* midwayic.cpp m_fifo_force_buffer_empty_pc: the DSP PC of the read that emptied the FIFO,
     * so the DSP's own status read just after sees "empty" (0 = none pending) */
    uint32_t fifo_empty_pc;
    int fifo_empty_pc_set;
    /* the HLE sound-data transfer (dcs.cpp hle_transfer_state): the download protocol MAME runs
     * host-side, computing block checksums without executing the DSP's download handler */
    int t_state, t_dcs_state, t_type;
    uint32_t t_start, t_stop, t_writes_left;
    uint16_t t_sum, t_temp;
    /* replies the HLE posts in order (a block sum, then 0x000A for an 0x001A block), each gated by
     * the host reading and acknowledging the previous -- dcs.cpp's s1_ack/s2_ack timer chain */
    uint16_t pending[4];
    int n_pending;
};

/* The DCS2 memory board: the ADSP-2115 core (allocated once, in a fixed location, never moved
 * or copied -- see adsp2115.h), its SDRC bus vtable, the SDRC state, the 2 MB DRAM, the SRAM
 * and the bound bootrom, plus the two bank-pointer bases, the host-latch responder and the
 * unmodelled-access fault. */
static struct dcs_mem {
    adsp2115_t        core;
    struct adsp_bus   bus;
    struct sdrc_state sdrc;
    const uint16_t   *bootrom;
    uint32_t          bootrom_words;
    uint32_t          rom_page_base;   /* set_base target: index into bootrom */
    uint32_t          dram_page_base;  /* set_base target: index into dram */
    uint16_t          dram[DCS_DRAM_WORDS];
    uint16_t          sram[DCS_SRAM_WORDS];
    uint32_t          pm_sram[DCS_PM_SRAM_WORDS];  /* 24-bit program-space SRAM (0x0800-0x3fff) */
    struct dcs_host   host;
    char              fault[192];
    int               faulted;
} M;

/* The boot EPROM, as the 0x10000-byte ROM_REGION16_LE "dcs" region holds it: 0x8000 16-bit words,
 * each EPROM byte the low byte of a word (ROM_LOAD16_BYTE, high byte 0). Bound into M by
 * dcs_load_bootrom. */
static uint16_t dcs_bootrom[DCS_BOOTROM_WORDS];

/* Test hooks (dcs_driver.c): a watched DM read address and the count of reads seen there. File
 * static (outside M, so dcs_mem_reset leaves them), and inert in the live run (dcs_watch_on 0). */
static uint32_t dcs_watch_addr;
static int      dcs_watch_on;
static uint64_t dcs_watch_reads;

static void sdrc_fault(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void sdrc_fault(const char *fmt, ...)
{
    if (!M.faulted) {        /* keep the first reason, as hw_stop would */
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(M.fault, sizeof M.fault, fmt, ap);
        va_end(ap);
        M.faulted = 1;
    }
}

/* dcs.cpp sdrc_update_bank_pointers, the RAM-based arm. Guarded by SM_EN exactly as MAME: the
 * bank bases only move while the SRAM is enabled. The ROM page strides the bootrom in 4096-word
 * steps (dcs.cpp uses 4096 here regardless of ROM_SZ); the DRAM page strides the 2 MB DRAM in
 * 1024-word steps. Both wrap modulo their backing array, as MAME's %length. */
static void sdrc_update_bank_pointers(void)
{
    if (SDRC_SM_EN != 0) {
        if (SDRC_ROM_MS == 1 && SDRC_ROM_ST != 3)
            M.rom_page_base = M.bootrom_words
                ? (uint32_t)((SDRC_ROM_PG * 4096u) % M.bootrom_words) : 0;
        if (SDRC_DM_ST != 0)
            M.dram_page_base = (uint32_t)((SDRC_DM_PG * 1024u) % DCS_DRAM_WORDS);
    }
}

/* dcs.cpp sdrc_remap_memory. In MAME this (re)installs the SRAM / ROM-page / DRAM-page windows;
 * here those windows are decoded live in the bus vtable, so the only durable work is to refresh
 * the bank-pointer bases (MAME runs this tail call too). */
static void sdrc_remap_memory(void)
{
    sdrc_update_bank_pointers();
}

void sdrc_reset(void)
{
    memset(M.sdrc.reg, 0, sizeof M.sdrc.reg);
    sdrc_remap_memory();
}

/* dcs.cpp sdrc_w: offset 0 ROM mapping (a change in bits 0x1833 remaps, 0x0380 repoints the
 * bank pointers), offset 1 RAM mapping (DM_ST in bits 0x0003 remaps), offset 2 paging (bits
 * 0x1fff repoint), offset 3 the security seed state machine. */
void sdrc_w(uint32_t offset, uint16_t data)
{
    offset &= 3;
    uint16_t diff = (uint16_t)(M.sdrc.reg[offset] ^ data);
    switch (offset) {
    case 0:
        M.sdrc.reg[0] = data;
        if (diff & 0x1833)
            sdrc_remap_memory();
        if (diff & 0x0380)
            sdrc_update_bank_pointers();
        break;
    case 1:
        M.sdrc.reg[1] = data;
        if (diff & 0x0003)
            sdrc_remap_memory();
        break;
    case 2:
        M.sdrc.reg[2] = data;
        if (diff & 0x1fff)
            sdrc_update_bank_pointers();
        break;
    case 3:
        switch (SDRC_SMODE) {
        case 0: /* no-op */
        case 2: /* read data */
            break;
        case 1: /* write seed */
            M.sdrc.seed = data & 0xff;
            break;
        case 3: /* shift left */
            M.sdrc.seed = (uint8_t)((M.sdrc.seed << 1) | 1);
            break;
        case 4: /* add */
            M.sdrc.seed = (uint8_t)(M.sdrc.seed + (M.sdrc.seed >> 1));
            break;
        case 5: /* xor */
            M.sdrc.seed ^= (uint8_t)((M.sdrc.seed << 1) | 1);
            break;
        case 6: /* prg */
            M.sdrc.seed = (uint8_t)((((M.sdrc.seed << 7) ^ (M.sdrc.seed << 5)
                                      ^ (M.sdrc.seed << 4) ^ (M.sdrc.seed << 3)) & 0x80)
                                    | (M.sdrc.seed >> 1));
            break;
        case 7: /* invert */
            M.sdrc.seed = (uint8_t)~M.sdrc.seed;
            break;
        }
        break;
    }
}

/* dcs.cpp sdrc_r: the register, except offset 3 returns the security result for the mode. */
uint16_t sdrc_r(uint32_t offset)
{
    offset &= 3;
    uint16_t result = M.sdrc.reg[offset];
    if (offset == 3) {
        switch (SDRC_SMODE) {
        default:
        case 0: result = 0x5a81; break;                                      /* no-op */
        case 1: result = 0x5aa4; break;                                      /* write seed */
        case 2: result = (uint16_t)(0x5a00 | ((M.sdrc.seed & 0x3f) << 1)); break; /* read data */
        case 3: result = 0x5ab9; break;                                      /* shift left */
        case 4: result = 0x5a03; break;                                      /* add */
        case 5: result = 0x5a69; break;                                      /* xor */
        case 6: result = 0x5a20; break;                                      /* prg */
        case 7: result = 0x5aff; break;                                      /* invert */
        }
    }
    return result;
}

/* --- the live map decode: an external address to a backing cell, per the current SDRC map --- */

/* The SRAM data-space cell for `a` (0x0800-0x37ff), or NULL. dcs.cpp sdrc_remap_memory's data
 * map: bank 0 maps three 0x1000-word windows to SRAM 0x0000/0x1000/0x2000; bank 1 leaves
 * 0x0800-0x17ff unmapped and maps 0x1800/0x2800 to SRAM 0x3000/0x2000. Only while SM_EN. */
static uint16_t *sdrc_sram_dm_cell(uint32_t a)
{
    if (!SDRC_SM_EN)
        return NULL;
    if (SDRC_SM_BK == 0) {
        if (a >= 0x0800 && a <= 0x17ff) return &M.sram[0x0000 + (a - 0x0800)];
        if (a >= 0x1800 && a <= 0x27ff) return &M.sram[0x1000 + (a - 0x1800)];
        if (a >= 0x2800 && a <= 0x37ff) return &M.sram[0x2000 + (a - 0x2800)];
    } else {
        if (a >= 0x1800 && a <= 0x27ff) return &M.sram[0x3000 + (a - 0x1800)];
        if (a >= 0x2800 && a <= 0x37ff) return &M.sram[0x2000 + (a - 0x2800)];
    }
    return NULL;
}

/* The program-space SRAM cell for `a` (0x0800-0x3fff), or NULL when SRAM is disabled. Program
 * words are 24-bit -- MAME installs this region as a 24-bit program RAM
 * (m_program->install_ram(0x0800,0x3fff,&m_sram[0x4800])) -- so it is backed by the dedicated
 * 24-bit M.pm_sram, NOT the 16-bit data M.sram. The boot loader relocates its 24-bit main routine
 * into this region (to ~0x3F69) and EXECUTES it there, so truncating to 16 bits corrupts the code. */
static uint32_t *sdrc_sram_pm_cell(uint32_t a)
{
    if (SDRC_SM_EN && a >= 0x0800 && a <= 0x3fff)
        return &M.pm_sram[a - 0x0800];
    return NULL;
}

/* The DSP side of the host latch, mapped into the SDRC data space at DM 0x0400-0x0402 (dcs.cpp's
 * dcs2_2115 program/data map). Defined with the rest of the Task-7 responder at the foot of the
 * file; forward-declared here for the DM decode. */
static void     host_latch_reset(void);
static uint16_t host_input_latch_r(void);
static void     host_input_latch_ack_w(void);
static void     host_output_latch_w(uint16_t data);
static uint16_t host_output_control_r(void);
static void     host_output_control_w(uint16_t data);
static uint16_t host_dsp_latch_status(void);   /* dcs.cpp latch_status_r, DM 0x0403 */
uint16_t        dcs_host_fifo_read(void);       /* dcs.cpp fifo_input_r, DM 0x0404-0x0407 */

/* A data-space read honouring the SDRC map. Priority mirrors dcs.cpp's install order in
 * sdrc_remap_memory: the DRAM page (installed last) over the ROM page over the SRAM banks, then
 * the fixed SDRC registers. 1 with the word in *out, 0 for an address the map does not model. */
static int sdrc_dm_read(uint32_t a, uint16_t *out)
{
    /* the host latch (dcs.cpp dcs2_2115 map): 0x0400 input latch read, 0x0402 output control,
     * 0x0403 latch status (the DSP's own view), 0x0404-0x0407 the HLE download FIFO input. */
    if (a == 0x0400) { *out = host_input_latch_r();   return 1; }
    if (a == 0x0402) { *out = host_output_control_r(); return 1; }
    if (a == 0x0403) { *out = host_dsp_latch_status(); return 1; }
    if (a >= 0x0404 && a <= 0x0407) { *out = dcs_host_fifo_read(); return 1; }
    /* the DRAM page (read/write), installed last -> highest priority */
    if (SDRC_DM_ST != 0) {
        uint32_t base = (SDRC_DM_ST == 1) ? 0x0000u : (SDRC_DM_ST == 2) ? 0x3000u : 0x3400u;
        if (a >= base && a < base + 0x400u) {
            *out = M.dram[(M.dram_page_base + (a - base)) % DCS_DRAM_WORDS];
            return 1;
        }
    }
    /* the ROM page (read only) */
    if (SDRC_ROM_MS == 1 && SDRC_ROM_ST != 3) {
        uint32_t base = (SDRC_ROM_ST == 0) ? 0x0000u : (SDRC_ROM_ST == 1) ? 0x3000u : 0x3400u;
        uint32_t size = (SDRC_ROM_SZ == 0 && SDRC_ROM_ST != 0) ? 4096u : 1024u;
        if (a >= base && a < base + size) {
            *out = M.bootrom_words
                ? M.bootrom[(M.rom_page_base + (a - base)) % M.bootrom_words] : 0;
            return 1;
        }
    }
    /* the SRAM data banks */
    uint16_t *s = sdrc_sram_dm_cell(a);
    if (s) {
        *out = *s;
        return 1;
    }
    /* the SDRC control registers (DCS2 data map 0x0480-0x0483) */
    if (a >= 0x0480 && a <= 0x0483) {
        *out = sdrc_r(a - 0x0480);
        return 1;
    }
    return 0;  /* 0x0400-0x0407 host latch (Tasks 6-7), or genuinely unmapped */
}

/* A data-space write honouring the SDRC map. The ROM page is read-only, so a write in its
 * window falls through to the SRAM map (as MAME's install_read_bank leaves the write handler in
 * place); priority is otherwise the DRAM page, then the SRAM banks, then the SDRC registers. */
static int sdrc_dm_write(uint32_t a, uint16_t data)
{
    /* the host latch (dcs.cpp dcs2_2115 map): 0x0400 input-latch ack, 0x0401 output latch,
     * 0x0402 output control */
    if (a == 0x0400) { host_input_latch_ack_w();   return 1; }
    if (a == 0x0401) { host_output_latch_w(data);  return 1; }
    if (a == 0x0402) { host_output_control_w(data); return 1; }
    if (SDRC_DM_ST != 0) {
        uint32_t base = (SDRC_DM_ST == 1) ? 0x0000u : (SDRC_DM_ST == 2) ? 0x3000u : 0x3400u;
        if (a >= base && a < base + 0x400u) {
            M.dram[(M.dram_page_base + (a - base)) % DCS_DRAM_WORDS] = data;
            return 1;
        }
    }
    uint16_t *s = sdrc_sram_dm_cell(a);
    if (s) {
        *s = data;
        return 1;
    }
    if (a >= 0x0480 && a <= 0x0483) {
        sdrc_w(a - 0x0480, data);
        return 1;
    }
    return 0;
}

/* --- the Harvard bus vtable backing the core's external addresses --------------------------- */

static uint32_t dcs_bus_pm_read(void *ctx, uint16_t addr)
{
    (void)ctx;
    uint32_t *c = sdrc_sram_pm_cell(addr);
    if (c)
        return *c & 0xffffffu;
    sdrc_fault("ADSP program read at 0x%04X: the SDRC map has no SRAM there (SM_EN=%u)",
               (unsigned)addr, (unsigned)SDRC_SM_EN);
    return 0;
}

static void dcs_bus_pm_write(void *ctx, uint16_t addr, uint32_t data24)
{
    (void)ctx;
    uint32_t *c = sdrc_sram_pm_cell(addr);
    if (c) {
        *c = data24 & 0xffffffu;
        return;
    }
    sdrc_fault("ADSP program write at 0x%04X: the SDRC map has no SRAM there", (unsigned)addr);
}

static uint16_t dcs_bus_dm_read(void *ctx, uint16_t addr)
{
    (void)ctx;
    uint16_t v;
    if (dcs_watch_on && addr == dcs_watch_addr)
        dcs_watch_reads++;
    if (sdrc_dm_read(addr, &v))
        return v;
    sdrc_fault("ADSP data read at 0x%04X: the SDRC map leaves it unmodelled "
               "(the host latch is Tasks 6-7, or no bank is mapped there)", (unsigned)addr);
    return 0;
}

static void dcs_bus_dm_write(void *ctx, uint16_t addr, uint16_t data)
{
    (void)ctx;
    if (sdrc_dm_write(addr, data))
        return;
    sdrc_fault("ADSP data write at 0x%04X: the SDRC map leaves it unmodelled", (unsigned)addr);
}

/* The SPORT1 autobuffer output path, defined with the rest of the output stage at the foot of the
 * file; forward-declared here so dcs_mem_reset can wire the core's callbacks:
 *  - dcs_sound_tx_callback: the core's SPORT1 TX-register-write callback; arms the clocked autobuffer.
 *  - dcs_sport_irq:         the core's reg-timer callback; transmits a half-buffer and pulses IRQ1.
 * dcs_sport_tx is the harness-only per-word ring-feed helper (dcs_sport_feed), no longer a callback. */
static void dcs_sport_tx(void *ctx, int port, uint32_t data);
static void dcs_sound_tx_callback(void *ctx, int port, uint32_t data);
static void dcs_sport_irq(void *ctx);
static void dcs_sport0_irq(void *ctx);
static void dcs_control_w(void *ctx, uint16_t addr, uint16_t data);

void dcs_mem_reset(const uint16_t *bootrom, uint32_t bootrom_words)
{
    const uint16_t *br = bootrom;
    uint32_t brw = bootrom_words;
    memset(&M, 0, sizeof M);   /* clears the DRAM, the SRAM, the SDRC state, the fault */
    M.bootrom = br;
    M.bootrom_words = brw;
    M.bus.pm_read = dcs_bus_pm_read;
    M.bus.pm_write = dcs_bus_pm_write;
    M.bus.dm_read = dcs_bus_dm_read;
    M.bus.dm_write = dcs_bus_dm_write;
    M.bus.ctx = &M;
    adsp2115_reset(&M.core, &M.bus);   /* the core, in its one fixed home inside M, never copied */
    adsp2115_set_sport_tx(&M.core, dcs_sound_tx_callback, NULL);  /* TX1 write -> arm the autobuffer */
    adsp2115_set_reg_timer_fired(&M.core, dcs_sport_irq, NULL);   /* reg-timer -> half-buffer transmit */
    adsp2115_set_sport0_timer_fired(&M.core, dcs_sport0_irq, NULL); /* SPORT0 1 kHz -> SPORT0_RX pulse */
    adsp2115_set_control_w(&M.core, dcs_control_w, NULL);        /* adsp_control_w side effects */
    dcs_pcm_reset();                   /* the output ring, empty, its counters 0 */
    sdrc_reset();
    host_latch_reset();                /* the host-latch responder to its power-on comm bits */
}

adsp2115_t            *dcs_core(void) { return &M.core; }
const struct adsp_bus *dcs_bus(void) { return &M.bus; }
uint16_t              *dcs_dram(void) { return M.dram; }
uint16_t              *dcs_sram(void) { return M.sram; }
const struct sdrc_state *dcs_sdrc(void) { return &M.sdrc; }
const char            *dcs_mem_fault(void) { return M.faulted ? M.fault : NULL; }

/* =====================================================================================
 * The boot EPROM and the power-on boot (M5 Task 6)
 *
 * Adapted from MAME's dcs_audio_device::dcs_boot (the REV_DCS2 arm) in src/mame/shared/dcs.cpp.
 * On a reset-release the SDRC ROM-page register selects a 0x1000-word window of the bootrom; its
 * low bytes are 1024 packed 24-bit boot instructions, which adsp2115_load_boot_data unpacks into
 * internal PM with the PC at 0. The board is the RAM-based set_dram_in_mb(2) configuration, so the
 * page comes from SDRC_ROM_PG (dcs.cpp's "DRAM case"); at reset ROM_PG is 0, so page 0 boots.
 *
 * The ~4 s power-on wait the M3 responder skipped is NOT a constant here: it emerges from running
 * the EPROM's own loader on the engine, up to its host-command poll loop (the DM mailbox at
 * seattle.cpp's set_polling_offset(0x0af7)). The board is not clocked into the live run until
 * Task 9; this is driven through tests/harness/dcs_driver.c for tests/test_dcs_board.py.
 * ===================================================================================== */

void dcs_boot(void)
{
    uint8_t buffer[0x1000];
    uint32_t words = M.bootrom_words;
    uint32_t base = words ? (uint32_t)((SDRC_ROM_PG * 0x1000u) % words) : 0;
    for (uint32_t i = 0; i < 0x1000u; i++)
        buffer[i] = words ? (uint8_t)M.bootrom[(base + i) % words] : 0;
    adsp2115_load_boot_data(&M.core, buffer);
}

int dcs_load_bootrom(const uint8_t *data, size_t len, char *err, size_t errlen)
{
    if (len != DCS_BOOTROM_BYTES) {
        snprintf(err, errlen, "the sound ROM is %zu bytes, not the %u (32768) of sound102.u95, the "
                 "DCS2 ADSP-2115 boot EPROM", len, (unsigned)DCS_BOOTROM_BYTES);
        return -1;
    }
    /* ROM_REGION16_LE(0x10000) + ROM_LOAD16_BYTE("sound102.u95", 0, 0x8000): each of the 0x8000
     * EPROM bytes is the low byte of a successive 16-bit word, the high byte 0 (seattle.cpp). */
    for (uint32_t i = 0; i < DCS_BOOTROM_WORDS; i++)
        dcs_bootrom[i] = data[i];
    dcs_mem_reset(dcs_bootrom, DCS_BOOTROM_WORDS); /* bind + reset the board's memory system */
    dcs_boot();                                    /* and boot the ADSP from the EPROM's page 0 */
    return 0;
}

/* --- test hooks: watch the polling offset and run the booted core to it (dcs_driver.c) ------- */

void dcs_mem_watch(uint32_t addr)
{
    dcs_watch_addr = addr & 0xFFFFu;
    dcs_watch_on = 1;
    dcs_watch_reads = 0;
}

uint64_t dcs_mem_watch_reads(void) { return dcs_watch_reads; }

uint64_t dcs_run_to_watch(uint32_t quantum, uint64_t max, int *reached)
{
    uint64_t n = 0;
    *reached = 0;
    if (quantum == 0)
        quantum = 1;
    while (n < max) {
        uint32_t ask = (max - n) < quantum ? (uint32_t)(max - n) : quantum;
        uint32_t ran = adsp2115_run(&M.core, ask);
        n += ran;
        if (dcs_watch_reads > 0) {
            *reached = 1;
            break;
        }
        if (ran < ask) /* an IDLE halted the core with nothing to wake it: no further progress */
            break;
    }
    return n;
}

/* =====================================================================================
 * The real host-latch responder (M5 Task 7)
 *
 * Adapted from MAME's src/mame/shared/dcs.cpp "DCS COMMUNICATIONS" and "DATA TRANSFER HLE
 * MECHANISM" sections: data_w / data_r, input_latch_r / input_latch_ack_w, output_latch_w /
 * latch_delayed_w, control_r / reset_w, output_control_r / output_control_w, and
 * preprocess_write / preprocess_stage_1 / preprocess_stage_2 with the s1_ack / s2_ack reply
 * chain. This drives the SAME board M the SDRC and the ADSP-2115 core already model:
 *
 *   - a host SOUNDOUT word (data_w) either is swallowed by the HLE download protocol (0x001A,
 *     0x55D0, 0x55D1 blocks -- their checksum replies are computed host-side, exactly as MAME),
 *     or goes into the DSP input latch and raises the ADSP's IRQ2;
 *   - the booted DSP reads the input latch (DM 0x0400) and posts its replies through the output
 *     latch (DM 0x0401) -- so 0x000A after a reset, 0x000C after 0x002A and 0x0223 after 0x55D4
 *     come from RUNNING the EPROM, not from a table (those need the sound ROM: Task 9 clocks it
 *     into the run, tests/test_dcs_board.py's handshake test proves it once the EPROM is present);
 *   - SOUNDSTAT, the sound FIFO status and INTSTAT DERIVE from the real latch + FIFO state, and
 *     the FIFO DRAINS as the board consumes it.
 *
 * CarnEvil is the DCS2 seattle.cpp configuration: set_dram_in_mb(2), set_auto_ack(false),
 * ENABLE_HLE_TRANSFERS, set_polling_offset(0x0af7).
 *
 * TRACE-NEUTRAL COEXISTENCE (binding ruling R1-refined): these dcs_host_* entry points are NEW
 * and reached ONLY through tests/harness/dcs_driver.c. The live `carnevil --disk` path
 * (dev_ioasic.c -> dcs_ioctl) still runs the synthesised stub at the top of this file, so the
 * 150 s trace is unchanged here. Task 9 points the live path at this responder, removes the
 * stub, clocks the board in and re-baselines the trace -- all together.
 * ===================================================================================== */

/* the latch comm-bit helpers (dcs.cpp IS_/SET_ macros over m_latch_control) */
static int  host_input_empty(void)  { return (M.host.latch_control & LCTRL_INPUT_EMPTY) != 0; }
static int  host_output_empty(void) { return (M.host.latch_control & LCTRL_OUTPUT_EMPTY) != 0; }
static void host_set_input_empty(void)  { M.host.latch_control |= LCTRL_INPUT_EMPTY; }
static void host_set_input_full(void)   { M.host.latch_control &= (uint16_t)~LCTRL_INPUT_EMPTY; }
static void host_set_output_empty(void) { M.host.latch_control |= LCTRL_OUTPUT_EMPTY; }
static void host_set_output_full(void)  { M.host.latch_control &= (uint16_t)~LCTRL_OUTPUT_EMPTY; }

/* dcs.cpp dcs_reset's comm-bit init (SET_INPUT_EMPTY / SET_OUTPUT_EMPTY and the callback lines),
 * plus clearing the HLE transfer and the uploaded-program flag. Called on a full board reset
 * (dcs_mem_reset) and on a SOUNDCTL reset-release. */
static void host_latch_reset(void)
{
    M.host.latch_control = (uint16_t)(LCTRL_INPUT_EMPTY | LCTRL_OUTPUT_EMPTY);
    M.host.input_data = 0;
    M.host.output_data = 0;
    M.host.output_control = 0;
    M.host.last_input_empty = 1;
    M.host.last_output_full = 0;
    M.host.program = 0;
    M.host.irq2 = 0;
    M.host.n_pending = 0;
    M.host.t_state = 0;
    M.host.t_dcs_state = 0;
    adsp2115_set_irq(&M.core, ADSP2115_IRQ2, 0);
    /* the sound FIFO is the IOASIC's, not the DSP's; a DCS reset does not clear it here. On a
     * full board reset dcs_mem_reset's memset has already zeroed M.host.fifo. */
}

/* The IOASIC's sound-FIFO reset (midwayic.cpp fifo_reset_w with a high state): the FIFO is empty
 * and its pointers restart. Reached from a SOUNDCTL write with bit 2 clear (dcs_host_soundctl);
 * the caller re-derives IP3 from the new (empty) status. */
static void host_fifo_reset(void)
{
    M.host.fifo = 0;
    M.host.fifo_in = 0;
    M.host.fifo_out = 0;
}

/* --- the DSP side of the latch (DM 0x0400-0x0402; auto_ack is false for DCS2 seattle) -------- */

/* input_latch_r: the DSP reads the host's word. With auto_ack false there is no side effect; the
 * DSP acknowledges separately by writing 0x0400 (input_latch_ack_w). */
static uint16_t host_input_latch_r(void)
{
    return M.host.input_data;
}

/* input_latch_ack_w: the DSP acknowledges the host word -- the input latch is empty again and the
 * IRQ2 it raised is cleared (dcs.cpp input_latch_ack_w). */
static void host_input_latch_ack_w(void)
{
    M.host.last_input_empty = 1;
    host_set_input_empty();
    M.host.irq2 = 0;
    adsp2115_set_irq(&M.core, ADSP2115_IRQ2, 0);
}

/* Env-gated trace of the live host<->DSP handshake (CARNEVIL_DCS_TRACE): diagnostic only, no
 * effect when unset (the hot path reads a cached flag). */
static int dcs_trace_on(void)
{
    static int on = -1;
    if (on < 0)
        on = getenv("CARNEVIL_DCS_TRACE") ? 1 : 0;
    return on;
}

static int host_in_pump; /* set while host_pump_output posts a queued HLE reply (trace: DSP vs HLE) */

/* latch_delayed_w: the output latch takes the DSP's word and signals output-full to the host
 * (dcs.cpp output_latch_w -> latch_delayed_w; the scheduler delay collapses to immediate here).
 *
 * During an HLE block transfer (t_state != 0) the HLE writes DRAM directly and, on real hardware,
 * the DSP is busy servicing that download -- it does not drive the host output latch. Our bypassed
 * DSP runs free and would post a spurious word (seen: 0xE5CE mid-0x55D0 "Loading banks" block) that
 * jumps ahead of the transfer's checksum reply; the game then reads the wrong word, the bank-load
 * verification fails, and main_init_sound aborts (on-screen "DCS2 OBAD"). Suppress a DSP-sourced
 * post while a transfer is mid-sequence (host_in_pump marks an HLE checksum pump, which is NOT
 * suppressed; the checksum itself posts at t_state == 0). Verified: sound-init reaches
 * "Loading banks... done" and the self-test reports the version (DCS 0223); the 58 DCS responder
 * tests, including the 112/112 handshake replay, stay green. Open question: whether MAME's
 * output_latch_w scheduler delay + m_pre_output_data overwrite discard the same post, versus our
 * ADSP core posting where MAME's does not -- the observable handshake matches the measured trace
 * either way (dcs-handshake.md). */
static void host_output_latch_w(uint16_t data)
{
    if (!host_in_pump && M.host.t_state != 0) {
        if (dcs_trace_on())
            fprintf(stderr, "DCSTR DROP 0x%04X instr=%llu t_state=%d (DSP post during transfer)\n",
                    (unsigned)data, (unsigned long long)live.instr_done, M.host.t_state);
        return;
    }
    M.host.last_output_full = 1;
    host_set_output_full();
    M.host.output_data = data;
    if (dcs_trace_on())
        fprintf(stderr, "DCSTR post 0x%04X instr=%llu pend=%d src=%s\n", (unsigned)data,
                (unsigned long long)live.instr_done, M.host.n_pending,
                host_in_pump ? "HLE" : "DSP");
}

static uint16_t host_output_control_r(void) { return M.host.output_control; }
static void     host_output_control_w(uint16_t data) { M.host.output_control = data; }

/* deliver the next queued HLE reply once the output latch is free (the s1_ack/s2_ack chain:
 * a block's checksum, then 0x000A for an 0x001A block, each after the host reads and acks the
 * previous). The DSP's own replies post directly through host_output_latch_w, not this queue. */
static void host_pump_output(void)
{
    if (M.host.n_pending > 0 && host_output_empty()) {
        uint16_t w = M.host.pending[0];
        for (int i = 1; i < M.host.n_pending; i++)
            M.host.pending[i - 1] = M.host.pending[i];
        M.host.n_pending--;
        host_in_pump = 1;
        host_output_latch_w(w);
        host_in_pump = 0;
    }
}

static void host_post_reply(uint16_t w)
{
    if (M.host.n_pending < (int)(sizeof M.host.pending / sizeof M.host.pending[0]))
        M.host.pending[M.host.n_pending++] = w;
    host_pump_output();
}

/* --- the HLE sound-data transfer (dcs.cpp preprocess_stage_1 / _2) --------------------------- */

static int host_preprocess_stage_1(uint16_t data)
{
    struct dcs_host *t = &M.host;
    switch (t->t_state) {
    case 0:
        if (data == 0x001a) {
            t->t_state++;
            return 1;
        } else if (data == 0x002a) {
            t->t_dcs_state = 1;   /* boot the uploaded program: SOUNDSTAT 0x8000 from here */
            t->program = 1;
        }
        break;
    case 1:
        t->t_start = data;
        t->t_state++;
        return 1;
    case 2:
        t->t_stop = data;
        t->t_state++;
        return 1;
    case 3:
        t->t_type = data;
        t->t_state++;
        t->t_writes_left = t->t_stop - t->t_start + 1;
        if (t->t_type == 0)
            t->t_writes_left *= 2;
        t->t_sum = 0;
        if (t->t_type == 1 && SDRC_SM_BK == 1) {
            M.sdrc.reg[0] &= (uint16_t)~0x1000;
            sdrc_remap_memory();
        }
        if (t->t_type == 2 && SDRC_SM_BK == 0) {
            M.sdrc.reg[0] |= 0x1000;
            sdrc_remap_memory();
        }
        return 1;
    case 4:
        t->t_sum = (uint16_t)(t->t_sum + data);
        if (--t->t_writes_left == 0)
            t->t_state = 0;
        if (t->t_type == 0) {
            if (t->t_writes_left & 1)
                t->t_temp = data;
            else
                adsp2115_write_pm(&M.core, (uint16_t)t->t_start++,
                                  ((uint32_t)t->t_temp << 8) | (data & 0xff));
        } else {
            adsp2115_write_dm(&M.core, (uint16_t)t->t_start++, data);
        }
        if (t->t_state == 0) {
            host_post_reply(t->t_sum);   /* s1_ack: the checksum ... */
            host_post_reply(0x000a);     /* ... then 0x000A (s1_ack2) */
        }
        return 1;
    }
    return 0;
}

static int host_preprocess_stage_2(uint16_t data)
{
    struct dcs_host *t = &M.host;
    switch (t->t_state) {
    case 0:
        if (data == 0x55d0 || data == 0x55d1) {
            t->t_state++;
            return 1;
        }
        break;
    case 1:
        t->t_start = (uint32_t)data << 16;
        t->t_state++;
        return 1;
    case 2:
        t->t_start |= data;
        t->t_state++;
        return 1;
    case 3:
        t->t_stop = (uint32_t)data << 16;
        t->t_state++;
        return 1;
    case 4:
        t->t_stop |= data;
        t->t_state++;
        t->t_writes_left = t->t_stop - t->t_start + 1;
        t->t_sum = 0;
        return 1;
    case 5:
        t->t_sum = (uint16_t)(t->t_sum + data);
        if (--t->t_writes_left == 0)
            t->t_state = 0;
        M.dram[t->t_start++ % DCS_DRAM_WORDS] = data;
        if (t->t_state == 0) {
            host_post_reply(t->t_sum);   /* s2_ack: the checksum */
            M.host.output_control = (uint16_t)((M.host.output_control & ~0xff00) | 0x0300);
        }
        return 1;
    }
    return 0;
}

static int host_preprocess_write(uint16_t data)
{
    int result = (M.host.t_dcs_state == 0) ? host_preprocess_stage_1(data)
                                           : host_preprocess_stage_2(data);
    /* dcs.cpp toggles the input-empty callback so an interrupt edge is generated; the latch is
     * left empty (the HLE swallowed the word), so SOUNDSTAT 0x80 stays set */
    if (result)
        M.host.last_input_empty = 1;
    return result;
}

/* --- the host-facing entry points (tests/harness/dcs_driver.c) ------------------------------- */

/* data_w: a SOUNDOUT word. The HLE download protocol may swallow it; otherwise it lands in the
 * input latch and raises the ADSP IRQ2 (dcs.cpp data_w -> dcs_delayed_data_w). */
void dcs_host_data_w(uint16_t w)
{
    if (host_preprocess_write(w))
        return;
    M.host.last_input_empty = 0;
    host_set_input_full();
    M.host.input_data = w;
    M.host.irq2 = 1;
    adsp2115_set_irq(&M.core, ADSP2115_IRQ2, 1);
}

/* data_r: a SOUNDIN read -- the output latch word. output-full (the host's 0x40 line) clears; the
 * latch stays non-empty until the host acknowledges (auto_ack is false), dcs.cpp data_r. */
uint16_t dcs_host_data_r(void)
{
    M.host.last_output_full = 0;
    if (dcs_trace_on())
        fprintf(stderr, "DCSTR read 0x%04X instr=%llu\n", (unsigned)M.host.output_data,
                (unsigned long long)live.instr_done);
    return M.host.output_data;
}

/* the SOUNDIN acknowledge (ioctl 0x6911): the output latch is free, so the next queued reply (if
 * any) can post (dcs.cpp ack_w -> delayed_ack_w -> SET_OUTPUT_EMPTY). */
void dcs_host_ack(void)
{
    if (dcs_trace_on())
        fprintf(stderr, "DCSTR ack instr=%llu pend=%d\n",
                (unsigned long long)live.instr_done, M.host.n_pending);
    host_set_output_empty();
    host_pump_output();
}

/* SOUNDCTL (midwayic.cpp IOASIC_SOUNDCTL): bit 0 goes to the board (dcs reset_w(newreg & 1)):
 * clear holds it in reset and drops what it was doing; set again re-boots it (the booted DSP then
 * posts 0x000A). Bit 2 is the IOASIC's own sound-FIFO reset, active low: every write with it clear
 * empties the FIFO (fifo_reset_w(~newreg & 4)), whatever bit 0 does. The game writes 0x0001 then
 * 0x000F before each stream; the 0x0001 drops the words a stopped stream left, so the new stream
 * starts from an empty FIFO -- the empty status is what raises the game's refill (IP3), and the
 * board's streamer starts reading only on a full FIFO. The other bits are accepted and ignored.
 * (This once took only the values the attract trace showed -- 0x0000, 0x0001, 0x000F -- and
 * stopped on any other, which stopped the run at game over: the game writes 0x000E there.)
 * Returns NULL. */
const char *dcs_host_soundctl(uint16_t v)
{
    static uint16_t prev = 0x0001u;   /* SOUNDCTL_AT_ENTRY */
    uint16_t old = prev;
    prev = v;
    if (!(v & 4u))
        host_fifo_reset();
    if ((old & 1u) && !(v & 1u)) {
        /* held in reset: drop the latch and the HLE, keep the board halted */
        host_latch_reset();
    } else if (!(old & 1u) && (v & 1u)) {
        /* reset release: re-boot from the bound EPROM (dcs.cpp dcs_reset: sdrc_reset + dcs_boot) */
        sdrc_reset();
        host_latch_reset();
        if (M.bootrom_words)
            dcs_boot();
    }
    return NULL;
}

/* SOUNDSTAT (0x6909), derived from the real latch + FIFO (dcs.cpp latch_status_r mapped to the
 * IOASIC's measured bit meanings, dcs-handshake.md): 0x80 the board can take a word (the input
 * latch is empty), 0x40 a word from the board waits (output-full), the 0x38 FIFO bits, 0x8000 the
 * uploaded program runs (set from the 0x002A that boots it, cleared by a reset). */
static uint32_t host_fifo_bits(void)
{
    uint32_t bits = 0;
    if (M.host.fifo == 0)
        bits |= 0x08u;
    if (M.host.fifo >= DCS_FIFO_WORDS / 2)
        bits |= 0x10u;
    if (M.host.fifo >= DCS_FIFO_WORDS)
        bits |= 0x20u;
    return bits;
}

uint16_t dcs_host_soundstat(void)
{
    uint16_t s = host_fifo_bits();
    if (host_input_empty())
        s |= 0x80u;
    if (M.host.last_output_full)
        s |= 0x40u;
    if (M.host.program)
        s |= 0x8000u;
    return s;
}

/* The DSP-side latch status (dcs.cpp latch_status_r, DM 0x0403) -- the DSP's own view, distinct
 * from the host SOUNDSTAT above: 0x80 input-full (a host word waits for the DSP to read), 0x40
 * output-empty (the DSP may post a word), the 0x38 FIFO bits while no HLE transfer runs, else
 * 0x08 while one does. The booted loader polls this in its host-command wait loop. */
static uint16_t host_dsp_latch_status(void)
{
    uint16_t r = 0;
    if (!host_input_empty())  r |= 0x80u;   /* IS_INPUT_FULL */
    if (host_output_empty())  r |= 0x40u;   /* IS_OUTPUT_EMPTY */
    if (M.host.t_state == 0)  r |= (uint16_t)(host_fifo_bits() & 0x38u);
    else                      r |= 0x08u;
    /* midwayic.cpp fifo_status_r kludge: within 16 instructions of the DSP read that emptied the
     * FIFO, report empty -- the streaming code relies on it */
    if (M.host.fifo_empty_pc_set) {
        uint32_t pc = M.core.pc;
        if (pc >= M.host.fifo_empty_pc && pc < M.host.fifo_empty_pc + 0x10u) {
            M.host.fifo_empty_pc_set = 0;
            r |= 0x08u;
        }
    }
    return r;
}

/* INTSTAT (0x690E), derived from the same real signals: the fixed 0x2001 and 0x0080 of every
 * measured value, 0x40 while a word waits, 0x08 while the sound FIFO is empty. */
uint16_t dcs_host_intstat(void)
{
    uint16_t v = (uint16_t)(0x2001u | 0x80u);
    if (M.host.last_output_full)
        v |= 0x40u;
    if (M.host.fifo == 0)
        v |= 0x08u;
    return v;
}

/* The sound FIFO, now DRAINABLE (unlike the stub). A write to a full FIFO does not stop; the fill
 * holds at the depth until the board consumes words. */
static int host_preprocess_write(uint16_t data);

/* midwayic.cpp fifo_w: store the host's word if there is room (a write to a full FIFO is dropped,
 * MAME's "out of space"). Then dcs.cpp fifo_notify: while an HLE block transfer is mid-sequence the
 * DSP is not running its download handler, so the HLE consumes the queued words itself (MAME
 * drains them through preprocess_write from a watchdog; draining at once is the same word order). */
void dcs_host_fifo_write(uint16_t data)
{
    slog.fw++;
    if (M.host.fifo < DCS_FIFO_WORDS) {
        M.host.fifo_data[M.host.fifo_in++ % DCS_FIFO_WORDS] = data;
        M.host.fifo++;
    }
    if (dcs_trace_on())
        fprintf(stderr, "DCSTR fifow 0x%04X fill=%u instr=%llu t_state=%d\n", (unsigned)data,
                (unsigned)M.host.fifo, (unsigned long long)live.instr_done, M.host.t_state);
    while (M.host.t_state != 0 && M.host.fifo > 0) {
        uint16_t w = M.host.fifo_data[M.host.fifo_out++ % DCS_FIFO_WORDS];
        M.host.fifo--;
        host_preprocess_write(w);
    }
}

/* midwayic.cpp fifo_r (dcs.cpp fifo_input_r): pop the oldest word for the DSP; 0 when empty. The
 * read that empties the FIFO records the DSP PC, so its status read just after reports empty. */
uint16_t dcs_host_fifo_read(void)
{
    uint16_t r = 0;
    if (M.host.fifo > 0) {
        r = M.host.fifo_data[M.host.fifo_out++ % DCS_FIFO_WORDS];
        M.host.fifo--;
        slog.fr++;
        if (dcs_trace_on())
            fprintf(stderr, "DCSTR fifor 0x%04X fill=%u pc=0x%04X\n", (unsigned)r,
                    (unsigned)M.host.fifo, (unsigned)M.core.pc);
        if (M.host.fifo == 0) {
            M.host.fifo_empty_pc = M.core.pc;
            M.host.fifo_empty_pc_set = 1;
        }
    }
    return r;
}

uint32_t dcs_host_fifo_fill(void) { return M.host.fifo; }
int      dcs_host_irq2(void) { return M.host.irq2; }

/* =====================================================================================
 * The SPORT1 autobuffer -> ring buffer -> audio_push output path (M5 Task 8)
 *
 * Adapted from MAME's src/mame/shared/dcs.cpp sound_tx_callback / recompute_sample_rate / dcs_irq.
 * OSYS does NOT write a SPORT1 word per sample: it ARMS the autobuffer once (SYSCONTROL bit 0x0800
 * + S1_AUTOBUF bit 1) and relies on the serial clock to auto-stream. So dcs_sound_tx_callback (the
 * core's TX1-write callback) reads the autobuffer I/M/L registers, snaps the source base, and arms
 * the core's clocked reg-timer at the stream's half-buffer period (dcs_recompute_sample_rate). The
 * reg-timer then fires dcs_sport_irq every half-buffer: it reads count = m_size/(2*max(1,incs))
 * words from the autobuffer, pairs the consecutive words into interleaved stereo S16 frames (the
 * channels=2 L/R interleave), pushes each into the lock-free ring the window frame tick drains to
 * audio_push, advances the index, and on the buffer wrap resets the index and pulses IRQ1 so OSYS
 * refills. dcs_sport_tx/dcs_sport_feed remain only as the harness per-word ring-feed helper.
 *
 * OSYS also drives its frame bookkeeping from a SECOND clocked timer: the DCS2 board wires SPORT0 as
 * a 1 kHz tick (dcs.cpp m_sport0_timer + sport0_irq), armed by the SYSCONTROL SPORT0-enable bit via
 * dcs_control_w, each fire pulsing the SPORT0 receive interrupt. OSYS enables SPORT0_RX (not IRQ1)
 * in its IMASK and advances past its DM 0x0AF7 poll on that interrupt -- so the SPORT0 timer is what
 * unblocks the booted-program replies (0x000C after 0x002A, 0x0223 after 0x55D4), while the reg-timer
 * above produces the PCM. Both are core-owned clocked timers the DSP run loop steps.
 *
 * CONCURRENCY (Review Focus 5). Producer = the machine thread's SPORT handler; consumer = the UI
 * thread draining in the frame tick. The ring is a single-producer / single-consumer lock-free
 * ring over C11 atomics: the producer owns `head`, `produced`, `dropped`, `high_water` and the
 * pairing accumulator; the consumer owns `tail`. A release store of `head` publishes a written
 * frame, paired with the consumer's acquire load of `head`; the consumer's release store of `tail`
 * frees a slot, paired with the producer's acquire load of `tail`. No mutex -- the machine thread
 * never blocks on the audio path. A full ring drops the frame and counts it (never overwrites,
 * never blocks); an empty ring drains zero.
 *
 * RATE. The external sample clock is 31.25 kHz (the CarnEvil DCS2 Seattle config selects the
 * external SPORT clock, not the internal timer). dcs_pcm_rate reconciles that to the hardware
 * timer factor the core already uses -- clk / (2*(TSCALE+1)*(TCOUNT+1)) -- NOT dcs.cpp's
 * reset_timer raw TSCALE*(count+1) approximation (a carried Task-3 review note). When the timer
 * is unconfigured (board unbooted) or the factor yields a non-audio rate, it falls back to the
 * external nominal 31250 Hz.
 *
 * TRACE-NEUTRAL. This path runs only when the board is clocked and producing (the live run is not,
 * until Task 9). Headless `carnevil --disk` opens no audio device and never sets the frame hook,
 * so the ring stays empty and the 150 s trace is unchanged. Exercised through the harness
 * (tests/harness/dcs_driver.c) for tests/test_dcs_audio.py.
 * ===================================================================================== */

#define DCS_ADSP_CLOCK_HZ  16000000u  /* ADSP2115(config, "dcs2", XTAL(16'000'000)) (seattle.cpp) */
#define DCS_SAMPLE_RATE_HZ 31250u     /* the external 31.25 kHz stereo sample clock (nominal) */
#define DCS_SPORT0_RATE_HZ 1000u      /* the DCS2 SPORT0 timer tick (dcs.cpp: SPORT0 as a 1 kHz timer) */

/* The ring holds DCS_PCM_RING_FRAMES stereo frames (hw.h). The producer runs at ~31250 Hz; the
 * consumer drains once per card frame (~52-60 fps, ~520-600 frames a tick). 8192 frames (~0.26 s)
 * absorbs frame-tick jitter and a consumer stalled for several ticks before any overrun. One slot
 * is kept empty to tell full from empty, so the usable capacity is DCS_PCM_RING_CAP frames. */
static struct dcs_pcm {
    int16_t          buf[DCS_PCM_RING_FRAMES][2]; /* interleaved L, R per slot */
    _Atomic uint32_t head;        /* producer writes buf[head] next (producer-owned) */
    _Atomic uint32_t tail;        /* consumer reads buf[tail] next (consumer-owned) */
    _Atomic uint64_t produced;    /* frames accepted into the ring (producer-owned) */
    _Atomic uint64_t dropped;     /* frames dropped on a full ring (producer-owned) */
    _Atomic uint32_t high_water;  /* the greatest fill ever observed (producer-owned) */
    int16_t          pend;        /* the pending L word of the frame being assembled */
    int              pend_valid;  /* whether a L word is pending (producer-owned) */
} pcm;

/* Reset the ring to empty and zero its counters. No concurrent access at reset time (a board
 * reset), so plain relaxed stores suffice. Called from dcs_mem_reset and the harness. */
void dcs_pcm_reset(void)
{
    atomic_store_explicit(&pcm.head, 0, memory_order_relaxed);
    atomic_store_explicit(&pcm.tail, 0, memory_order_relaxed);
    atomic_store_explicit(&pcm.produced, 0, memory_order_relaxed);
    atomic_store_explicit(&pcm.dropped, 0, memory_order_relaxed);
    atomic_store_explicit(&pcm.high_water, 0, memory_order_relaxed);
    pcm.pend = 0;
    pcm.pend_valid = 0;
}

/* The full-ring hook (dcs_pcm_set_full_hook, hw.h): set and called on the producer's thread. */
static void (*pcm_full_fn)(void *);
static void *pcm_full_arg;

void dcs_pcm_set_full_hook(void (*fn)(void *arg), void *arg)
{
    pcm_full_fn = fn;
    pcm_full_arg = arg;
}

/* Push one stereo frame (producer side). Never blocks: a full ring first gives the full hook (a
 * consumer on this thread) its chance to drain, then drops the frame and counts it. */
static void pcm_push(int16_t l, int16_t r)
{
    uint32_t head = atomic_load_explicit(&pcm.head, memory_order_relaxed);
    uint32_t tail = atomic_load_explicit(&pcm.tail, memory_order_acquire);
    uint32_t next = head + 1u;
    if (next == DCS_PCM_RING_FRAMES)
        next = 0;
    if (next == tail && pcm_full_fn) {
        pcm_full_fn(pcm_full_arg);
        tail = atomic_load_explicit(&pcm.tail, memory_order_acquire);
    }
    if (next == tail) { /* full: the one empty slot is at head, so accepting would alias tail */
        atomic_fetch_add_explicit(&pcm.dropped, 1, memory_order_relaxed);
        return;
    }
    pcm.buf[head][0] = l;
    pcm.buf[head][1] = r;
    atomic_store_explicit(&pcm.head, next, memory_order_release); /* publish the frame */
    atomic_fetch_add_explicit(&pcm.produced, 1, memory_order_relaxed);
    /* report the fill against the tail snapshot taken above: a conservative upper bound (the
     * consumer may since have advanced), which is all the high-water mark needs */
    uint32_t fill = (next + DCS_PCM_RING_FRAMES - tail) % DCS_PCM_RING_FRAMES;
    if (fill > atomic_load_explicit(&pcm.high_water, memory_order_relaxed))
        atomic_store_explicit(&pcm.high_water, fill, memory_order_relaxed);
}

/* A harness-only per-word ring feed: pairs consecutive SPORT1 words into interleaved stereo frames
 * (first word L, second R) and pushes each completed frame. The real board no longer transmits per
 * word -- it streams half-buffers from dcs_sport_irq -- so this is reached only through
 * dcs_sport_feed, which test_dcs_audio uses to exercise the ring mechanics without a running DSP. */
static void dcs_sport_tx(void *ctx, int port, uint32_t data)
{
    (void)ctx;
    if (port != 1) /* SPORT1 drives the stereo DAC; SPORT0 is not an output here */
        return;
    int16_t w = (int16_t)(uint16_t)(data & 0xffffu);
    if (!pcm.pend_valid) {
        pcm.pend = w;        /* left channel: hold it until its right partner arrives */
        pcm.pend_valid = 1;
    } else {
        pcm.pend_valid = 0;  /* right channel: the stereo frame is complete */
        pcm_push(pcm.pend, w);
    }
}

/* Feed one SPORT word into the ring (harness only: dcs_driver.c drives the ring without a running
 * DSP program). The real board streams half-buffers through dcs_sport_irq, not word by word. */
void dcs_sport_feed(int port, uint32_t word)
{
    dcs_sport_tx(NULL, port, word);
}

/* CarnEvil is a DCS2 stereo board: MAME configures its DMADAC with m_channels = 2. */
#define DCS_CHANNELS 2u

/* The armed SPORT1 autobuffer stream (dcs.cpp m_ireg / m_incs / m_size / m_ireg_base). Set by
 * dcs_sound_tx_callback on an arm, read by dcs_sport_irq on each reg-timer fire. It is pure board
 * state (outside M, like the ring); dcs_pcm_reset clears it, and the reg-timer stays disarmed until
 * an arm, so a stale descriptor is never read. */
static struct dcs_autobuf {
    int      ireg;         /* the autobuffer index register (I0..I7) */
    int32_t  incs;         /* M[mreg]: the per-sample index increment */
    uint32_t size;         /* L[lreg]: the circular buffer length */
    uint32_t ireg_base;    /* the buffer base (source & ~0xf at arm time) */
} autobuf;

/* Arm the core's clocked reg-timer at the armed autobuffer's half-buffer period, in DSP cycles.
 * CarnEvil uses the EXTERNAL 31.25 kHz SPORT clock (S1_CONTROL bit 0x4000 clear), m_channels = 2:
 *   sample_period = 1/31250 s;   period = sample_period * m_size / (2 * m_channels * m_incs)
 * at the 16 MHz ADSP clock, 16e6/31250 = 512 cycles/sample, so
 *   period_cycles = 512 * m_size / (2 * m_channels * m_incs)
 * (dcs.cpp recompute_sample_rate; the internal-clock arm, unused by CarnEvil, is omitted). All
 * integer: no host float on the board path. */
static void dcs_recompute_sample_rate(void)
{
    if (autobuf.incs == 0) {           /* dcs.cpp: no timer is armed when m_incs is 0 */
        adsp2115_arm_reg_timer(dcs_core(), 0);
        return;
    }
    uint32_t cyc_per_sample = DCS_ADSP_CLOCK_HZ / DCS_SAMPLE_RATE_HZ;   /* 512 */
    uint64_t period = (uint64_t)cyc_per_sample * autobuf.size
                      / (2u * DCS_CHANNELS * (uint32_t)autobuf.incs);
    adsp2115_arm_reg_timer(dcs_core(), (uint32_t)period);
}

/* MAME's sound_tx_callback: the core invokes it on a SPORT1 TX register write. If SPORT1 is enabled
 * (SYSCONTROL bit 0x0800) and the autobuffer armed (S1_AUTOBUF bit 1), read the autobuffer registers
 * (ireg = S1_AUTOBUF bits 9..11, mreg = (ireg & 4) | bits 7..8, lreg = ireg), snap the source base
 * (clearing the low 4 bits, as dcs.cpp does to tolerate DCS revisions that pre-increment), step the
 * index back so the first sample is not lost, and arm the clocked reg-timer. Anything else disarms. */
static void dcs_sound_tx_callback(void *ctx, int port, uint32_t data)
{
    (void)ctx;
    (void)data;
    if (port != 1)                     /* dcs.cpp models only SPORT1 (offset 1) */
        return;
    adsp2115_t *c = dcs_core();
    uint16_t syscontrol = (uint16_t)adsp2115_read_dm(c, ADSP2115_DM_SYSCONTROL);
    uint16_t s1autobuf  = (uint16_t)adsp2115_read_dm(c, ADSP2115_DM_S1_AUTOBUF);
    if (!(syscontrol & 0x0800u) || !(s1autobuf & 0x0002u)) {
        adsp2115_arm_reg_timer(c, 0);  /* not armed: stop any running stream (dcs.cpp disables the DAC) */
        return;
    }
    uint32_t ireg = ((uint32_t)s1autobuf >> 9) & 7u;
    uint32_t mreg = (((uint32_t)s1autobuf >> 7) & 3u) | (ireg & 4u);   /* the msb comes from ireg */
    uint32_t lreg = ireg;

    uint32_t source = adsp2115_reg(c, (int)(ADSP_I0 + ireg));
    autobuf.ireg = (int)ireg;
    autobuf.incs = (int32_t)adsp2115_reg(c, (int)(ADSP_M0 + mreg));
    autobuf.size = adsp2115_reg(c, (int)(ADSP_L0 + lreg));

    source &= ~0xfu;                                              /* snap to the buffer base */
    adsp2115_set_reg(c, (int)(ADSP_I0 + ireg), source);          /* so we do not lose the first sample */
    autobuf.ireg_base = source;

    dcs_recompute_sample_rate();
}

/* MAME's dcs_irq: the reg-timer callback, fired every half-buffer. Read count = m_size/(2*max(1,
 * incs)) samples from the autobuffer, advancing the index linearly by incs (the unmasked index, as
 * dcs.cpp does -- the half-buffer stays within the buffer), pair the consecutive words into
 * interleaved stereo frames and push each into the ring. Then, on the buffer wrap (index reaches
 * base + size), reset the index to the base and pulse IRQ1 so OSYS refills; store the index back. */
static void dcs_sport_irq(void *ctx)
{
    (void)ctx;
    adsp2115_t *c = dcs_core();
    int32_t  incs  = autobuf.incs ? autobuf.incs : 1;
    uint32_t count = autobuf.size / (2u * (uint32_t)incs);
    uint32_t reg   = adsp2115_reg(c, (int)(ADSP_I0 + autobuf.ireg));

    int16_t l = 0;
    int have_l = 0;
    for (uint32_t i = 0; i < count; i++) {
        int16_t w = (int16_t)(uint16_t)(adsp2115_read_dm(c, (uint16_t)reg) & 0xffffu);
        reg += (uint32_t)incs;
        if (!have_l) { l = w; have_l = 1; }        /* left channel: hold for its right partner */
        else         { pcm_push(l, w); have_l = 0; } /* right channel: the stereo frame is complete */
    }

    autobuf.ireg_base = adsp2115_ibase(c, autobuf.ireg);
    if (reg >= autobuf.ireg_base + autobuf.size) {
        reg = autobuf.ireg_base;                    /* wrap back to the buffer base */
        adsp2115_pulse_irq(c, ADSP2115_IRQ1);       /* and raise the SPORT1 refill interrupt */
    }
    adsp2115_set_reg(c, (int)(ADSP_I0 + autobuf.ireg), reg & 0x3fffu);
}

/* The DCS2 board's 1 kHz SPORT0 timer (dcs.cpp m_sport0_timer + sport0_irq). SPORT0 is wired as a
 * steady 1 kHz tick: each fire pulses the SPORT0 receive interrupt, which OSYS services (SPORT0_RX
 * is enabled in its IMASK) to advance its frame bookkeeping (the DM 0x0AF7 poll). The SPORT0_RX line
 * latches internally, so we just pulse it. (MAME also skips the pulse when the output-control
 * register was touched within the last 5 cycles, to keep CarnEvil from eventually losing sound over
 * a long run; that interlock needs per-instruction cycle accounting we do not model here, and the
 * harness replay reaches the full handshake without it -- noted as a deliberate simplification.) */
static void dcs_sport0_irq(void *ctx)
{
    (void)ctx;
    adsp2115_pulse_irq(dcs_core(), ADSP2115_SPORT0_RX);
}

/* MAME's adsp_control_w side effects, run after a write to a memory-mapped control register. Two
 * matter to CarnEvil's clocked audio: SYSCONTROL bit 0x1000 starts (set) or stops (clear) the 1 kHz
 * SPORT0 timer, and clearing the S1_AUTOBUF enable (bit 1) stops the autobuffer stream (nukes the
 * reg-timer, as dcs.cpp disables the DAC). SYSCONTROL's SPORT1-enable (0x0800) and the autobuffer
 * arm itself are handled in dcs_sound_tx_callback on the TX1 write, exactly as MAME does. */
static void dcs_control_w(void *ctx, uint16_t addr, uint16_t data)
{
    (void)ctx;
    if (addr == ADSP2115_DM_SYSCONTROL) {
        /* SPORT1 disabled (bit 0x0800 clear): MAME disables the DAC and resets the reg-timer, so a
         * live SPORT1-disable stops the autobuffer stream cleanly (dcs.cpp adsp_control_w, "see if
         * SPORT1 got disabled"). The F8-review carry (minor a). */
        if (!(data & 0x0800u))
            adsp2115_arm_reg_timer(dcs_core(), 0);
        if (data & 0x1000u)    /* SPORT0 used as a 1 kHz timer (dcs.cpp from_hz(1000)) */
            adsp2115_arm_sport0_timer(dcs_core(), DCS_ADSP_CLOCK_HZ / DCS_SPORT0_RATE_HZ);
        else
            adsp2115_arm_sport0_timer(dcs_core(), 0);
    } else if (addr == ADSP2115_DM_S1_AUTOBUF) {
        if (!(data & 0x0002u))                        /* autobuffer off: stop the stream */
            adsp2115_arm_reg_timer(dcs_core(), 0);
    }
}

/* Pop up to max_frames interleaved stereo frames into out[0..2*n) (consumer side). Lock-free,
 * never blocks: returns 0 on an empty ring, the frames available otherwise. */
size_t dcs_pcm_drain(int16_t *out, size_t max_frames)
{
    uint32_t tail = atomic_load_explicit(&pcm.tail, memory_order_relaxed);
    uint32_t head = atomic_load_explicit(&pcm.head, memory_order_acquire); /* see published frames */
    size_t n = 0;
    while (n < max_frames && tail != head) {
        out[2 * n]     = pcm.buf[tail][0];
        out[2 * n + 1] = pcm.buf[tail][1];
        n++;
        if (++tail == DCS_PCM_RING_FRAMES)
            tail = 0;
    }
    if (n)
        atomic_store_explicit(&pcm.tail, tail, memory_order_release); /* free the slots */
    return n;
}

void dcs_pcm_stats(uint64_t *produced, uint64_t *dropped, uint32_t *high_water)
{
    if (produced)
        *produced = atomic_load_explicit(&pcm.produced, memory_order_relaxed);
    if (dropped)
        *dropped = atomic_load_explicit(&pcm.dropped, memory_order_relaxed);
    if (high_water)
        *high_water = atomic_load_explicit(&pcm.high_water, memory_order_relaxed);
}

/* The stereo-frame output rate in Hz, reconciled to the hardware timer factor the core uses
 * (dcs.cpp recompute_sample_rate: clk / (2*(TSCALE+1)*(TCOUNT+1)), the faithful factor, NOT
 * reset_timer's TSCALE*(count+1)). Falls back to the external nominal 31250 Hz when the timer is
 * unconfigured or the factor yields a rate outside the audio band. */
uint32_t dcs_pcm_rate(void)
{
    uint32_t tscale = adsp2115_read_dm(dcs_core(), ADSP2115_DM_TIMER_SCALE) & 0xffu;
    uint32_t tcount = adsp2115_read_dm(dcs_core(), ADSP2115_DM_TIMER_COUNT);
    uint64_t factor = (uint64_t)(tscale + 1u) * (uint64_t)(tcount + 1u);
    uint32_t rate = factor ? (uint32_t)((uint64_t)DCS_ADSP_CLOCK_HZ / (2u * factor)) : 0u;
    if (rate < 8000u || rate > 96000u)
        return DCS_SAMPLE_RATE_HZ;
    return rate;
}

/* =====================================================================================
 * The live virtual-clock-driven board advance (M5 Task 9)
 *
 * Clock the real booted board into the live `carnevil --sound-rom` run. The board advances to the
 * instruction count a pure function of virtual time gives -- instr = floor(now_ns * 16e6 / 1e9) --
 * stepping the F8 reg-timer and the SPORT0 1 kHz timer so SPORT1 streams into the PCM ring. There is
 * NO host-clock read here: now_ns comes from the virtual clock (vclock_now in the ioctl path, or
 * machine.now in the clock event), so two runs to the same virtual time produce byte-identical board
 * state and reply timeline. The advance runs in quanta no larger than the smallest armed timer period
 * (the F8 quantum<=period contract), so each reg-timer / SPORT0 pulse is serviced -- adsp2115_run
 * checks interrupts at each quantum boundary, so a small quantum keeps the SPORT0 (0x0AF7 frame) and
 * IRQ1 (buffer-wrap) pulses from coalescing.
 * ===================================================================================== */

#define DCS_NS_PER_SEC    1000000000ull
#define DCS_CLOCK_TICK_NS 1000000ull   /* 1 ms between clock-event catch-ups (the SPORT0 1 kHz cadence) */
#define DCS_MAX_QUANTUM   512u         /* the catch-up quantum cap when no timer is armed (one 31.25 kHz
                                        * sample at the 16 MHz ADSP clock) */

/* floor(now_ns * DCS_ADSP_CLOCK_HZ / 1e9). 16e6 / 1e9 == 2 / 125 exactly, so the multiply stays in
 * 64 bits for every virtual time the runtime can reach (MAX_SECONDS * 2 fits easily). Integer-only. */
static uint64_t dcs_target_instr(uint64_t now_ns)
{
    return now_ns * 2ull / 125ull;
}

/* The catch-up quantum: no larger than the smallest armed clocked-timer period, so each pulse is
 * serviced (the quantum<=period contract), capped so an unarmed board still strides forward. */
static uint32_t dcs_quantum(const adsp2115_t *co)
{
    uint32_t q = DCS_MAX_QUANTUM;
    if (co->reg_timer_period != 0 && co->reg_timer_period < q)
        q = co->reg_timer_period;
    if (co->sport0_timer_period != 0 && co->sport0_timer_period < q)
        q = co->sport0_timer_period;
    return q ? q : 1u;
}

/* Run the DSP forward to the virtual-time instruction count. While the board is held in reset the DSP
 * does not run -- time passes, the counter tracks it. An IDLE with nothing to wake the core (no armed
 * timer, no pending IRQ) returns short, and the remaining time passes with the core idle; the counter
 * stays a pure function of now_ns either way, so the advance is reproducible. */
static void dcs_advance_to(uint64_t now_ns)
{
    uint64_t target = dcs_target_instr(now_ns);
    if (target <= live.instr_done)
        return;
    if (live.held) {
        live.instr_done = target;   /* in reset: the DSP is halted, time still advances */
        return;
    }
    adsp2115_t *co = &M.core;
    while (live.instr_done < target) {
        uint64_t rem = target - live.instr_done;
        uint32_t q = dcs_quantum(co);
        if ((uint64_t)q > rem)
            q = (uint32_t)rem;
        uint32_t ran = adsp2115_run(co, q);
        live.instr_done += ran;
        if (ran < q) {               /* an IDLE halted with nothing to wake it: skip the idle time */
            live.instr_done = target;
            break;
        }
    }
}

/* The clock event on the machine thread: advance the board to the current virtual time, re-derive
 * IP3 from the board's new latch state (so a reply the DSP posted between host accesses raises the
 * interrupt on time), and reschedule a tick on. Deterministic: machine.now is virtual time. */
static void dcs_clock_event(void *arg)
{
    (void)arg;
    if (!live.active)
        return;
    dcs_advance_to(machine.now);
    dcs_irq_update(NULL);
    if (slog_on() && machine.now >= slog.next) {
        fprintf(stderr, "SNDLOG t=%.0f fifo_w=%llu dsp_r=%llu soundout=%llu fill=%u\n",
                (double)machine.now / 1e9, (unsigned long long)slog.fw,
                (unsigned long long)slog.fr, (unsigned long long)slog.so,
                (unsigned)M.host.fifo);
        slog.fw = slog.fr = slog.so = 0;
        slog.next = (machine.now / 1000000000ull + 1) * 1000000000ull;
    }
    vclock_at(machine.now + DCS_CLOCK_TICK_NS, dcs_clock_event, NULL);
}

/* Mark the booted board clocked into the live run and start the periodic catch-up (carnevil.c, after
 * dcs_load_bootrom). The board was just reset+booted by dcs_load_bootrom, so it starts from power-on
 * at virtual time 0, not held, counter 0. */
void dcs_activate(void)
{
    live.active = 1;
    live.held = 0;
    live.instr_done = 0;
    live.soundctl = SOUNDCTL_AT_ENTRY;
    vclock_cancel(dcs_clock_event, NULL);
    vclock_at(machine.now + DCS_CLOCK_TICK_NS, dcs_clock_event, NULL);
}

int dcs_active(void) { return live.active; }

/* Advance the live board to a virtual time directly (the clock event uses machine.now; a test or the
 * harness drives this with an explicit now_ns). A no-op unless the board is active. */
void dcs_clock_advance_ns(uint64_t now_ns)
{
    if (live.active)
        dcs_advance_to(now_ns);
}

uint64_t dcs_instr_done(void) { return live.instr_done; }

/* The live DCS ioctl path: catch the DSP up to virtual time, then service the command through the
 * real dcs_host_* responder (the booted DSP + SDRC + the HLE download), and re-derive IP3. */
static int dcs_ioctl_live(cpu_t *c, uint32_t cmd, uint32_t arg, uint32_t *out, const char **why)
{
    uint16_t a = (uint16_t)(arg & 0xFFFFu);
    dcs_advance_to(vclock_now(c));
    if (dcs_trace_on())
        fprintf(stderr, "DCSTR t=%llu instr=%llu cmd=0x%04X arg=0x%04X stat=0x%04X\n",
                (unsigned long long)vclock_now(c), (unsigned long long)live.instr_done,
                (unsigned)cmd, (unsigned)a, (unsigned)dcs_host_soundstat());
    switch (cmd) {
    case 0x6906: { /* SOUNDCTL write: the real reset_w */
        if (slog_on())
            fprintf(stderr, "SNDLOG t=%.3f SOUNDCTL 0x%04X\n", (double)vclock_now(c) / 1e9, (unsigned)a);
        const char *w = dcs_host_soundctl(a);
        if (w) {
            *why = w;
            return -1;
        }
        live.soundctl = a;
        live.held = (a & 1u) == 0;   /* bit 0 clear holds the board in reset (the DSP stops) */
        break;
    }
    case 0x6907: /* SOUNDCTL read: the latch, as last written */
        *out = live.soundctl;
        dcs_irq_update(c);
        return 1;
    case 0x6908: /* SOUNDOUT write */
        slog.so++;
        dcs_host_data_w(a);
        break;
    case 0x6909: /* SOUNDSTAT read: derived from the real latch + FIFO */
        *out = dcs_host_soundstat();
        dcs_irq_update(c);
        return 1;
    case 0x690A: /* SOUNDIN read: the output latch word */
        *out = dcs_host_data_r();
        dcs_irq_update(c);
        return 1;
    case 0x6911: /* SOUNDIN write 0: the acknowledgement */
        if (a != 0) {
            *why = fail("sound board: SOUNDIN write 0x%04X (the game writes 0 only)", (unsigned)a);
            return -1;
        }
        dcs_host_ack();
        break;
    default:
        *why = fail("sound board: ioctl 0x%04X is not a sound-board command", (unsigned)cmd);
        return -1;
    }
    dcs_irq_update(c);
    return 0;
}
