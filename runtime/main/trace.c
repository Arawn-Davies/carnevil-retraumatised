/* trace.c: the observers of a run and its trace file (trace.h).
 *
 * The trace has one line per event, "TIME KIND FIELDS...", TIME the virtual time in ns since
 * GAME.EXE's entry (machine.h's clock), numbers in hexadecimal with 0x unless named decimal:
 *   T console FD N TEXT          a console write (slot 0x0C0 to con:), TEXT its N bytes,
 *                                printable ASCII as is, backslash and every other byte as
 *                                \xNN (the escaping of mame/m2-facts/console.txt)
 *   T open MODE FD NAME          an open (slot 0x088): a1 as the game passed it, v0, the name
 *                                as it was in RAM before the call (escaped the same way)
 *   T loader N SLOT IRQ A0 A1 A2 A3 SP V0
 *                                one of the first LOADER_LINES loader calls, written when it
 *                                returns: N its number in call order (decimal, from 1), IRQ 1
 *                                when made inside an exception (Status EXL), a0 to a3 and sp
 *                                at the call, v0 at the return; a call that stops is not
 *                                written (the stop is); the later calls only in the totals
 *   T dma RECORDS N_OTHER LFB DELAY
 *                                a DMA channel 0 chain's cause bit 4 (loader.h,
 *                                loader_set_dma_hook), decimal
 *   T spin N                     the spin count of a scheduler wait (below), when it differs
 *                                from the one before
 *   T switch KIND RECORD FN      a host switch (resume, yield or exit): the current task word
 *                                0x801A3118 and the function at its record + 0x24
 *   T task create|exit RECORD FN a change of the game's task list (below)
 *   T interp ADDR                the interpreter entered at ADDR (rt_log_unrecompiled)
 *   T pending N SLOT IRQ A0 A1 A2 A3 SP
 *                                at a stop, each loader call still running, outermost first
 *   T stop STATUS MESSAGE        rt_stop (STATUS decimal)
 *   T end HOW                    the run reached its limit, "seconds N" or "frames N", or was
 *                                ended by a signal, "interrupted SIGINT" (SIGTERM, SIGHUP)
 * and at the end of every run, from trace_close (values decimal):
 *   T count vblank N             VBLANK interrupts raised (irq.c, vblank_raise)
 *   T count spin_max N           the largest VBLANK-wait spin count (below)
 *   T count tasks_max N          the most tasks on the game's list at once
 *   T count loader_calls N
 *   T count slot SLOT N          loader calls per slot
 *   T count ioctl CMD N          ioctl (slot 0x0C8) calls per command (a1)
 *   T count voodoo_reg REG N     writes per Voodoo register number by the standard map
 *   T count voodoo_alt REG N     ... through the alternate map (both only where N > 0)
 *   T count voodoo_tex N         texture memory writes
 *   T count hold_cpu N, hold_cpu_ns N, hold_dma N
 *                                the card's holds of the CPU (and the time they took) and of
 *                                the DMA channel (hw.h, voodoo_hold_counts)
 *   T count dropped I N WHY      draws dropped for reason I (hw.h, DROP_*), every reason
 *   T count sndfifo N            sound FIFO writes
 *   T count dcs_data N           words the sound board took as block data
 *   T alive RECORD FN            each task on the game's list at the end
 * Those are every kind the trace has. tests/test_boot.py also parses a "tolerated REQUEST"
 * kind, for a request config/runtime.expected.toml would tolerate; nothing writes one, since
 * that list is empty and the runtime tolerates no request.
 *
 * The task list (docs/analysis/task-switch.md, "The mechanism"): records linked from the head
 * word 0x801A3110 through +0, the task function at +0x24. It is read at every host switch and
 * at the end; a record that appears is a creation, one that goes is an exit. The game links
 * a new record at the head, so the creations found at one reading are written oldest first;
 * an exit is written before the creations, unless a new record is not one that went (an
 * exiting task creates nothing after its exit, but a record freed by an exit is reused only
 * by a later creation). MAME logs the same events at the creation routine's return and at
 * the exit (mame/m2-facts/tasks.txt), so the two orders agree while no creation and exit of
 * different tasks fall between two switches out of their order.
 *
 * The spin count: the scheduler's wait counts its spins in 0x801A36CC and resumes the first
 * due task right after the wait (task-switch.md, "The wait at the start of a pass"); the
 * word read at each resume is the count of the wait just ended.
 */
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../core/tasks.h"
#include "../disk/disk.h"
#include "../hw/hw.h"
#include "../loader/loader.h"
#include "machine.h"
#include "trace.h"

#define TASK_HEAD 0x801A3110u
#define TASK_CURRENT 0x801A3118u
#define TASK_FN 0x24u
#define SPIN_COUNT 0x801A36CCu
#define TASKS_SEEN 64
#define CALL_DEPTH 64
#define NAME_MAX_BYTES 64
#define LOADER_LINES 2000u /* the comparisons with MAME need the first 400 */
#define SLOTS 0x240u
#define IOCTL_CMDS 0x10000u

static FILE *out;
static const char *trace_path;
static uint8_t *g_ram;
static cpu_t *g_cpu;
static uint64_t frame_limit;

static uint64_t vblanks, spin_max, spin_last, loader_calls;
static uint64_t per_slot[SLOTS / 8], per_ioctl[IOCTL_CMDS], other_ioctls;
static int tasks_max;

/* --- helpers ------------------------------------------------------------------------------ */

/* The time now, without the check vclock_now makes (a broken slice there stops, and this is
 * called from stop functions too). */
static uint64_t now(void)
{
    int64_t used = (int64_t)machine.slice_loaded - (int64_t)g_cpu->slice;
    /* floor(cycles * 20 / 3), carrying the accounted remainder, as vclock_now does (Task 4) */
    return machine.now + (used > 0 ? ((uint64_t)used * 20 + machine.now_rem) / 3 : 0);
}

static int ram_word(uint32_t addr, uint32_t *v)
{
    if ((addr & 3u) || !mem_is_ram(addr, 4))
        return 0;
    *v = mem_r32(g_ram, g_cpu, addr);
    return 1;
}

/* The bytes as console.txt escapes them. */
static void put_escaped(const uint8_t *bytes, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        uint8_t b = bytes[i];
        if (b >= 0x20 && b <= 0x7E && b != '\\')
            fputc(b, out);
        else
            fprintf(out, "\\x%02X", b);
    }
}

static void line_head(const char *kind)
{
    fprintf(out, "%" PRIu64 " %s", now(), kind);
}

/* --- the console and the loader --------------------------------------------------------- */

static void on_console(int fd, const uint8_t *bytes, uint32_t n)
{
    if (!out)
        return;
    line_head("console");
    fprintf(out, " 0x%X 0x%" PRIX32 " ", (unsigned)fd, n);
    put_escaped(bytes, n);
    fputc('\n', out);
}

static struct call {
    uint64_t n;
    uint32_t slot, irq, a[4], sp;
    uint8_t name[NAME_MAX_BYTES];
    uint32_t name_len;
} calls[CALL_DEPTH];
static int depth;

static void on_call(cpu_t *c, uint32_t slot, int after)
{
    struct call *k;
    if (!after) {
        loader_calls++;
        if (slot < SLOTS)
            per_slot[slot / 8]++;
        if (slot == 0x0C8) {
            if (c->r[5] < IOCTL_CMDS)
                per_ioctl[c->r[5]]++;
            else
                other_ioctls++;
        }
        if (depth < CALL_DEPTH) {
            k = &calls[depth];
            *k = (struct call){.n = loader_calls, .slot = slot,
                               .irq = (m_status() & ST_EXL) != 0, .sp = c->r[29]};
            memcpy(k->a, &c->r[4], sizeof k->a);
            if (slot == 0x088) /* the name before the stand-in upper-cases it */
                for (uint32_t i = 0; i < NAME_MAX_BYTES && mem_is_ram(c->r[4] + i, 1); i++) {
                    uint8_t b = (uint8_t)mem_r8(g_ram, c, c->r[4] + i);
                    if (!b)
                        break;
                    k->name[k->name_len++] = b;
                }
        }
        depth++;
        return;
    }
    depth--;
    if (!out || depth >= CALL_DEPTH)
        return; /* deeper than kept: not written (the game nests at most twice) */
    k = &calls[depth];
    if (k->n <= LOADER_LINES) {
        line_head("loader");
        fprintf(out, " %" PRIu64 " 0x%03" PRIX32 " %" PRIu32 " 0x%08" PRIX32 " 0x%08" PRIX32
                " 0x%08" PRIX32 " 0x%08" PRIX32 " 0x%08" PRIX32 " 0x%08" PRIX32 "\n", k->n,
                k->slot, k->irq, k->a[0], k->a[1], k->a[2], k->a[3], k->sp, c->r[2]);
    }
    if (slot == 0x088) {
        line_head("open");
        fprintf(out, " 0x%08" PRIX32 " 0x%08" PRIX32 " ", k->a[1], c->r[2]);
        put_escaped(k->name, k->name_len);
        fputc('\n', out);
    }
}

/* --- the tasks ---------------------------------------------------------------------------- */

static struct task {
    uint32_t record, fn;
} seen[TASKS_SEEN];
static int n_seen;

static int read_list(struct task *list)
{
    uint32_t rec;
    int n = 0;
    if (!ram_word(TASK_HEAD, &rec))
        return 0;
    while (rec && n < TASKS_SEEN) {
        uint32_t fn = 0, next;
        ram_word(rec + TASK_FN, &fn);
        list[n++] = (struct task){rec, fn};
        if (!ram_word(rec, &next))
            break;
        rec = next;
    }
    return n;
}

static int find(const struct task *list, int n, struct task t, int by_record)
{
    for (int i = 0; i < n; i++)
        if (list[i].record == t.record && (by_record || list[i].fn == t.fn))
            return i;
    return -1;
}

static void task_line(const char *event, struct task t)
{
    if (!out)
        return;
    line_head("task");
    fprintf(out, " %s 0x%08" PRIX32 " 0x%08" PRIX32 "\n", event, t.record, t.fn);
}

static void scan_tasks(void)
{
    struct task list[TASKS_SEEN];
    int n = read_list(list), gone[TASKS_SEEN] = {0};
    if (n > tasks_max)
        tasks_max = n;
    for (int i = 0; i < n_seen; i++)
        gone[i] = find(list, n, seen[i], 0) < 0;
    /* exits whose record a creation now reuses, then the creations oldest first, then the
     * other exits */
    for (int i = 0; i < n_seen; i++)
        if (gone[i] && find(list, n, seen[i], 1) >= 0) {
            task_line("exit", seen[i]);
            gone[i] = 0;
        }
    for (int i = n - 1; i >= 0; i--)
        if (find(seen, n_seen, list[i], 0) < 0)
            task_line("create", list[i]);
    for (int i = 0; i < n_seen; i++)
        if (gone[i])
            task_line("exit", seen[i]);
    memcpy(seen, list, sizeof list[0] * (size_t)n);
    n_seen = n;
}

static void on_switch(uint8_t *ram, cpu_t *c, int kind)
{
    static const char *const names[] = {"resume", "yield", "exit"};
    uint32_t record = 0, fn = 0, spin;
    (void)ram, (void)c;
    scan_tasks();
    if (kind == RT_SWITCH_RESUME && ram_word(SPIN_COUNT, &spin)) {
        if (spin > spin_max)
            spin_max = spin;
        if (spin != spin_last && out) {
            line_head("spin");
            fprintf(out, " %" PRIu32 "\n", spin);
        }
        spin_last = spin;
    }
    if (!out)
        return;
    if (ram_word(TASK_CURRENT, &record))
        ram_word(record + TASK_FN, &fn);
    line_head("switch");
    fprintf(out, " %s 0x%08" PRIX32 " 0x%08" PRIX32 "\n",
            kind >= 0 && kind <= 2 ? names[kind] : "?", record, fn);
}

/* --- the rest ------------------------------------------------------------------------------ */

static void on_interp(uint32_t addr)
{
    if (!out)
        return;
    line_head("interp");
    fprintf(out, " 0x%08" PRIX32 "\n", addr);
}

static void on_stop(int status, const char *message)
{
    if (!out)
        return;
    for (int i = 0; i < depth && i < CALL_DEPTH; i++) {
        const struct call *k = &calls[i];
        line_head("pending");
        fprintf(out, " %" PRIu64 " 0x%03" PRIX32 " %" PRIu32 " 0x%08" PRIX32 " 0x%08" PRIX32
                " 0x%08" PRIX32 " 0x%08" PRIX32 " 0x%08" PRIX32 "\n", k->n, k->slot, k->irq,
                k->a[0], k->a[1], k->a[2], k->a[3], k->sp);
    }
    line_head("stop");
    fprintf(out, " %d %s\n", status, message);
}

static void on_dma(uint32_t records, uint32_t n_other, uint64_t lfb_bytes, uint64_t delay)
{
    if (!out)
        return;
    line_head("dma");
    fprintf(out, " %" PRIu32 " %" PRIu32 " %" PRIu64 " %" PRIu64 "\n", records, n_other,
            lfb_bytes, delay);
}

/* --- the feature census (CARNEVIL_CENSUS; docs/analysis/frame-capture.md) ------------------
 *
 * Off unless the environment variable CARNEVIL_CENSUS names a file: then voodoo_fb.c counts,
 * for every triangle, fastfill and LFB write, every feature it needs that the model does not
 * implement (hw.h, vfb_census_*), and the file gets, decimal unless 0x:
 *   frame F T TRI TRI_OK FILL FILL_OK LFB LFB_OK 0xTRIMASK 0xLFBMASK
 *                          at each VBLANK interrupt (F its number from 1, T the time), the
 *                          draws since the one before, how many of them are drawable today,
 *                          and the union of their feature masks (bits as below)
 * and at the end:
 *   total KIND N N_OK      KIND triangle, fastfill or lfb
 *   reason KIND BIT N NAME the draws needing feature BIT, in pipeline order, N > 0 only
 *   combo KIND 0xMASK N NAMES   each distinct mask, NAMES joined by "; " ("-" for none)
 *   mode KIND REG VALUE N  the draws per value of each mode register (reg number, 0x)
 *   errors N               the census's own errors (hw.h, vfb_census_errors), expected 0
 * The census only counts: the run's guest state, trace and outputs are those of a run
 * without it. */
static FILE *census;
static const char *census_path;
static const char *const CENSUS_KIND_NAMES[CENSUS_KINDS] = {"triangle", "fastfill", "lfb"};

static void census_frame(void)
{
    struct vfb_census_frame fr;
    vfb_census_take(&fr);
    fprintf(census, "frame %" PRIu64 " %" PRIu64, vblanks, now());
    for (int k = 0; k < CENSUS_KINDS; k++)
        fprintf(census, " %" PRIu64 " %" PRIu64, fr.draws[k], fr.drawable[k]);
    fprintf(census, " 0x%08" PRIX32 " 0x%08" PRIX32 "\n", fr.mask[CENSUS_TRIANGLE],
            fr.mask[CENSUS_LFB]);
}

static void census_close(void)
{
    FILE *f = census;
    uint32_t mask, reg, value;
    uint64_t n;
    int kind;
    if (!census)
        return;
    for (int k = 0; k < CENSUS_KINDS; k++)
        fprintf(f, "total %s %" PRIu64 " %" PRIu64 "\n", CENSUS_KIND_NAMES[k],
                vfb_census_total(k, 0), vfb_census_total(k, 1));
    for (int k = 0; k < CENSUS_KINDS; k++)
        for (int i = 0, b; (b = vfb_census_bit(i)) >= 0; i++)
            if (vfb_census_reason(k, b))
                fprintf(f, "reason %s %d %" PRIu64 " %s\n", CENSUS_KIND_NAMES[k], b,
                        vfb_census_reason(k, b), vfb_census_name(b));
    for (int k = 0; k < CENSUS_KINDS; k++)
        for (int i = 0; vfb_census_combo(k, i, &mask, &n); i++) {
            const char *sep = " ";
            fprintf(f, "combo %s 0x%08" PRIX32 " %" PRIu64, CENSUS_KIND_NAMES[k], mask, n);
            for (int j = 0, b; (b = vfb_census_bit(j)) >= 0; j++)
                if (mask >> b & 1u) {
                    fprintf(f, "%s%s", sep, vfb_census_name(b));
                    sep = "; ";
                }
            fprintf(f, "%s\n", mask ? "" : " -");
        }
    for (int i = 0; vfb_census_mode(i, &kind, &reg, &value, &n); i++)
        fprintf(f, "mode %s 0x%02" PRIX32 " 0x%08" PRIX32 " %" PRIu64 "\n",
                CENSUS_KIND_NAMES[kind], reg, value, n);
    fprintf(f, "errors %" PRIu64 "\n", vfb_census_errors());
    census = NULL;
    errno = 0;
    if (ferror(f) | fclose(f))
        rt_stop(RT_STOP_STATUS, "the census %s could not be written: %s", census_path,
                errno ? strerror(errno) : "a write failed");
}

static void census_open(void)
{
    const char *path = getenv("CARNEVIL_CENSUS");
    if (!path || !*path)
        return;
    census = fopen(path, "w");
    if (!census)
        rt_stop(RT_STOP_STATUS, "cannot write the census %s (CARNEVIL_CENSUS): %s", path,
                strerror(errno));
    census_path = path;
    setvbuf(census, NULL, _IOFBF, 1u << 20);
    fprintf(census, "# feature census of one run (runtime/main/trace.c, \"the feature "
                    "census\"; docs/analysis/frame-capture.md)\n");
    vfb_census_enable(1);
    rt_at_stop(census_close);
}

static void on_vblank(void)
{
    char how[48];
    vblanks++;
    if (census)
        census_frame();
    if (frame_limit && vblanks == frame_limit) {
        snprintf(how, sizeof how, "frames %" PRIu64, frame_limit);
        trace_end(how);
    }
}

static int end_quiet;

_Noreturn void trace_end(const char *how)
{
    /* the task changes since the last switch first, so that only the totals follow "end" */
    scan_tasks();
    if (out) {
        line_head("end");
        fprintf(out, " %s\n", how);
    }
    if (!end_quiet) {
        uint8_t d[32];
        sha256(g_ram, RAM_SIZE, d);
        fprintf(stderr, "carnevil: ran %" PRIu64 " ns of guest time; RAM SHA-256 ", now());
        for (int i = 0; i < 32; i++)
            fprintf(stderr, "%02x", d[i]);
        fputc('\n', stderr);
    }
    rt_exit(0);
}

_Noreturn void trace_interrupted(int sig)
{
    const char *name = sig == SIGINT    ? "SIGINT"
                       : sig == SIGTERM ? "SIGTERM"
                       : sig == SIGHUP  ? "SIGHUP"
                                        : "a signal";
    scan_tasks(); /* as in trace_end: only the totals follow "end" */
    if (out) {
        line_head("end");
        fprintf(out, " interrupted %s\n", name);
    }
    if (!end_quiet)
        fprintf(stderr, "carnevil: interrupted by %s at %" PRIu64 " ns of guest time\n", name,
                now());
    rt_exit(RT_INTERRUPT_STATUS);
}

void trace_close(void)
{
    FILE *f = out;
    if (!out)
        return;
    scan_tasks();
    line_head("count");
    fprintf(out, " vblank %" PRIu64 "\n", vblanks);
    line_head("count");
    fprintf(out, " spin_max %" PRIu64 "\n", spin_max);
    line_head("count");
    fprintf(out, " tasks_max %d\n", tasks_max);
    line_head("count");
    fprintf(out, " loader_calls %" PRIu64 "\n", loader_calls);
    for (uint32_t i = 0; i < SLOTS / 8; i++)
        if (per_slot[i]) {
            line_head("count");
            fprintf(out, " slot 0x%03" PRIX32 " %" PRIu64 "\n", i * 8, per_slot[i]);
        }
    for (uint32_t i = 0; i < IOCTL_CMDS; i++)
        if (per_ioctl[i]) {
            line_head("count");
            fprintf(out, " ioctl 0x%04" PRIX32 " %" PRIu64 "\n", i, per_ioctl[i]);
        }
    if (other_ioctls) {
        line_head("count");
        fprintf(out, " ioctl_other %" PRIu64 "\n", other_ioctls);
    }
    for (uint32_t r = 0; r < NREGS_VOODOO; r++) {
        if (voodoo_reg_writes(r)) {
            line_head("count");
            fprintf(out, " voodoo_reg 0x%02" PRIX32 " %" PRIu32 "\n", r, voodoo_reg_writes(r));
        }
        if (voodoo_alt_writes(r)) {
            line_head("count");
            fprintf(out, " voodoo_alt 0x%02" PRIX32 " %" PRIu32 "\n", r, voodoo_alt_writes(r));
        }
    }
    line_head("count");
    fprintf(out, " voodoo_tex %" PRIu64 "\n", voodoo_tex_writes());
    {
        uint64_t cpu, cpu_ns, dma;
        voodoo_hold_counts(&cpu, &cpu_ns, &dma);
        line_head("count");
        fprintf(out, " hold_cpu %" PRIu64 "\n", cpu);
        line_head("count");
        fprintf(out, " hold_cpu_ns %" PRIu64 "\n", cpu_ns);
        line_head("count");
        fprintf(out, " hold_dma %" PRIu64 "\n", dma);
    }
    for (int i = 0; i < DROP_COUNT; i++) {
        line_head("count");
        fprintf(out, " dropped %d %" PRIu32 " %s\n", i, vfb_dropped(i), vfb_drop_name(i));
    }
    line_head("count");
    fprintf(out, " sndfifo %" PRIu64 "\n", sndfifo_writes());
    line_head("count");
    fprintf(out, " dcs_data %" PRIu64 "\n", dcs_data_words());
    for (int i = n_seen - 1; i >= 0; i--) {
        line_head("alive");
        fprintf(out, " 0x%08" PRIX32 " 0x%08" PRIX32 "\n", seen[i].record, seen[i].fn);
    }
    /* the buffered tail is flushed by the close; a failed write or flush is a stop (which,
     * from an at-stop function, does not skip the others: machine.h) */
    out = NULL;
    errno = 0;
    if (ferror(f) | fclose(f))
        rt_stop(RT_STOP_STATUS, "the trace %s could not be written: %s", trace_path,
                errno ? strerror(errno) : "a write failed");
}

int trace_open(const char *path, char *err, size_t errlen)
{
    out = fopen(path, "w");
    if (!out) {
        snprintf(err, errlen, "cannot write the trace %s: %s", path, strerror(errno));
        return -1;
    }
    trace_path = path;
    setvbuf(out, NULL, _IOFBF, 1u << 20);
    return 0;
}

void trace_attach(uint8_t *ram, cpu_t *c, uint64_t frames, int quiet)
{
    g_ram = ram;
    g_cpu = c;
    frame_limit = frames;
    end_quiet = quiet;
    loader_set_console_hook(on_console);
    loader_set_call_hook(on_call);
    loader_set_dma_hook(on_dma);
    tasks_set_switch_hook(on_switch);
    rt_log_unrecompiled = on_interp;
    rt_set_stop_hook(on_stop);
    irq_set_vblank_hook(on_vblank);
    rt_at_stop(trace_close);
    census_open();
}
