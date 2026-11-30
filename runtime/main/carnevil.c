/* carnevil.c: the program. GAME.EXE, recompiled, run headless on the runtime from the user's
 * own disk image.
 *
 *   carnevil --disk FILE [--overlay FILE] [--nvram FILE] [--seconds N | --frames N]
 *            [--trace FILE] [--dump-frames DIR [--dump-every N]] [--quiet]
 *            [--window [--scale N] [--fullscreen] [--unpaced]]
 *
 * With --window the picture is shown in a host window (runtime/ui/ui.h) and the machine runs at
 * the board's speed (runtime/main/pace.c), unless --unpaced. SDL wants its window and its event
 * loop on the first thread, so in --window mode the machine runs on a thread of its own, which
 * becomes the scheduler's context, and `main` runs ui_loop; --scale sets a whole-factor window
 * size and --fullscreen a full-screen one. Closing the window or pressing Escape ends the run
 * the way a signal does, but with exit status 0; in --window mode SIGINT, SIGTERM and SIGHUP
 * also end it with status 0 (an interactive window's interrupt is a quit, not an error).
 *
 * --disk is the raw image of the game's hard disk (the user's carnevil.raw), opened
 * read-only; every write the game makes goes to the overlay (runtime/disk/image.c gives its
 * format) and the CMOS to the NVRAM file, both by default next to the raw image as
 * carnevil.overlay and carnevil.nvram, created when absent. --seconds N and --frames N end
 * the run after N seconds of virtual time (from GAME.EXE's entry) or at the N-th VBLANK
 * interrupt; without either the game runs until it stops. --trace writes the trace
 * (runtime/main/trace.c lists its lines); --quiet sends the game's console writes only to
 * the trace and leaves out the closing line on stderr.
 *
 * Exit status: 0 when the requested time has run, 2 for a usage or file error (one line on
 * stderr naming the file), 3 for a stop of the runtime (rt_stop: "carnevil: stop: ..." names
 * what was not modelled, or the host file that could not be written), 130 when SIGINT,
 * SIGTERM or SIGHUP ended the run. A signal only sets a flag; the run then ends at the next
 * check point through the same path as a run that reached its limit (trace_interrupted): the
 * NVRAM is saved, the overlay flushed and the trace's totals written and the file closed,
 * after an "end interrupted SIGNAME" line and, unless --quiet, "carnevil: interrupted by
 * SIGNAME at N ns of guest time" on stderr. SIGKILL cannot be caught: what survives it is in
 * docs/getting-started.md.
 *
 * Start-up, in this order:
 * 1. The options, then the four resets, each once: machine_reset first (the clock, its event
 *    queue and the at-stop list, which the later steps fill), hw_reset (the devices; the
 *    Voodoo's reset cancels its own clock event, so it comes after the queue is emptied),
 *    loader_reset (the stand-ins: descriptors 0 to 5 open, the measured input ports, no
 *    hooks), tasks_reset (which makes this thread the scheduler's context).
 * 2. The files: the raw image must be a regular file of the supported disk's size; GAME.EXE
 *    is read from its partition 1 through the file system, without the overlay, and its
 *    SHA-256 must be the one the generated code was made from (recomp_exe_sha256, written
 *    into func_table.c from manifest.toml). Only then are the overlay, the NVRAM file and the
 *    trace opened or created, and GAME.EXE is read again through the overlay (what the game's
 *    disk now holds) and checked again.
 * 3. RAM: all zero, then the image placed at its load address as docs/analysis/exe-format.md
 *    says (load_image, the one place that writes RAM directly). Nothing is placed below it:
 *    the stand-ins own their areas (the argument block, the partition-table copy) and write
 *    them when called (boot-handoff.md, "Decisions for the runtime", item 4).
 * 4. The entry state from boot_state.h (config/boot_state.toml): the general registers, hi,
 *    lo, FCSR and Status; slice 0, so the first check point enters rt_tick and the clock
 *    starts from it.
 * 5. The observers (trace.c), the at-stop functions (the CMOS save, registered by cmos_load,
 *    the overlay's flush, the trace), the end of the run as a clock event, and the call of
 *    the entry, which does not return: `_start` jumps to main, which runs the scheduler.
 */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "../core/tasks.h"
#include "buildinfo.h" /* $(BUILD)/buildinfo.h: BUILD_COMMIT, BUILD_DATE, BUILD_VERSION */
#include "../disk/disk.h"
#include "../hw/hw.h"
#include "../hw/vdraw.h"
#include "../loader/loader.h"
#include "../ui/gpu/gpu.h"
#include "../ui/ui.h"
#include "boot_state.h"
#include "frames.h"
#include "le.h"
#include "machine.h"
#include "pace.h"
#include "recomp.h"
#include "trace.h"

/* The supported disk: 0x0080730C sectors of 512 bytes, the drive size word the loader holds
 * (measured: loader-services.md section 7) and the size of the user's image of it. */
#define DISK_BYTES 4310046720ull
#define GAME_EXE "GAME.EXE"
#define EXE_HEADER 8u
#define NS_PER_SECOND 1000000000ull
/* The largest --seconds (final review M3): every time base of the runtime must hold the end
 * of the run. The narrowest is the Voodoo's, picoseconds since power-on in 64 bits (hw.h,
 * voodoo.c: virtual ns x 1000 + VOODOO_ENTRY_PS), which wraps after 18,446,744 s, about
 * 213.5 days; the virtual clock's nanoseconds wrap after about 584 years. 18,000,000 s
 * (about 208 days) leaves the card more than 400,000 s for its own times past the end (a
 * retrace or a command end comes at most a frame or a few milliseconds later). */
#define MAX_SECONDS 18000000ull
/* The largest --frames: MAX_SECONDS of the game's frames, 291 rows at 15,750 Hz (measured:
 * hardware-usage.md, the video timing), 974,226,804 frames, so a frame limit ends within the
 * card's clock as the largest --seconds does. The 57 Hz frames before the game programs its
 * timing are shorter and only bring the end earlier. Only a mode with shorter frames, which
 * the game is not known to program, could pass the wrap, and that ends in the card's named
 * stop. */
#define FRAME_ROWS 291ull
#define LINE_HZ 15750ull
#define MAX_FRAMES (MAX_SECONDS * LINE_HZ / FRAME_ROWS)
#define EXIT_FILES 2
#define MAX_SCALE 64ull /* a whole-factor window size; past this the window is larger than any screen */
/* The window's read-out buffer: the largest a visible area can be (as frames.c's MAX_PIXELS). */
#define WIN_MAX_PIXELS (1u << 22) /* room for the card's frame (voodoo_screen) */
#define HD_MAX_PIXELS (1u << 23)  /* room for an ENHANCED or GPU frame up to 8x (gpunative) */

static const char USAGE[] = "usage: carnevil --disk FILE [--overlay FILE] [--nvram FILE] "
                            "[--sound-rom FILE [--wav FILE]] [--seconds N | --frames N] [--trace FILE] "
                            "[--dump-frames DIR [--dump-every N]] [--quiet] [--window [--scale N] "
                            "[--fullscreen] [--unpaced]]; exit status 0 at the limit or when the "
                            "window is closed, 2 for a usage or file error, 3 for a stop, 130 when "
                            "interrupted by a signal in a headless run";

static struct {
    const char *disk, *overlay, *nvram, *trace, *dump, *soundrom, *wav;
    uint64_t seconds, frames, dump_every, scale;
    int quiet, window, fullscreen, unpaced;
} opt;

static uint8_t *ram;
static cpu_t cpu;
static uint32_t *win_xrgb;        /* the window's frame read-out (--window, machine thread) */
static uint32_t *hd_xrgb;         /* the ENHANCED frame's read-out (--window, render thread) */
static int audio_on;              /* the DCS audio device opened (--window; audio is optional) */
static FILE *wav_file;            /* the --wav capture, open for the run (machine thread only) */
static uint64_t wav_frames;       /* stereo frames written to it so far */
static atomic_int quit_requested; /* set by the UI thread, read by the machine thread: atomic so
                                   * the thread sanitizer sees the hand-off as race-free */

/* One line on stderr, exit 2: a usage or file error. */
static _Noreturn void refuse(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static _Noreturn void refuse(const char *fmt, ...)
{
    va_list ap;
    fflush(stdout);
    fputs("carnevil: ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(EXIT_FILES);
}

/* --- options ------------------------------------------------------------------------------ */

static uint64_t count_arg(const char *name, const char *text, uint64_t max)
{
    char *end;
    unsigned long long v;
    errno = 0;
    v = text[0] >= '0' && text[0] <= '9' ? strtoull(text, &end, 10) : 0;
    if (v == 0 || errno || *end != '\0' || v > max)
        refuse("%s %s: not a whole number from 1 to %" PRIu64 " (%s)", name, text, max, USAGE);
    return v;
}

/* path's folder joined with name: the default overlay and NVRAM paths. */
static char *beside(const char *path, const char *name)
{
    const char *slash = strrchr(path, '/');
    size_t dir = slash ? (size_t)(slash - path) + 1 : 0;
    char *p = malloc(dir + strlen(name) + 1);
    if (!p)
        refuse("out of memory");
    memcpy(p, path, dir);
    strcpy(p + dir, name);
    return p;
}

static void parse(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char **value = strcmp(a, "--disk") == 0         ? &opt.disk
                             : strcmp(a, "--overlay") == 0     ? &opt.overlay
                             : strcmp(a, "--nvram") == 0       ? &opt.nvram
                             : strcmp(a, "--trace") == 0       ? &opt.trace
                             : strcmp(a, "--sound-rom") == 0   ? &opt.soundrom
                             : strcmp(a, "--wav") == 0         ? &opt.wav
                             : strcmp(a, "--dump-frames") == 0 ? &opt.dump
                                                               : NULL;
        if (strcmp(a, "--quiet") == 0) {
            opt.quiet = 1;
            continue;
        }
        if (strcmp(a, "--window") == 0) {
            opt.window = 1;
            continue;
        }
        if (strcmp(a, "--fullscreen") == 0) {
            opt.fullscreen = 1;
            continue;
        }
        if (strcmp(a, "--unpaced") == 0) {
            opt.unpaced = 1;
            continue;
        }
        if (!value && strcmp(a, "--seconds") != 0 && strcmp(a, "--frames") != 0 &&
            strcmp(a, "--dump-every") != 0 && strcmp(a, "--scale") != 0)
            refuse("%s: not an option (%s)", a, USAGE);
        if (i + 1 == argc)
            refuse("%s needs a value (%s)", a, USAGE);
        if (value) {
            *value = argv[++i];
        } else if (strcmp(a, "--seconds") == 0) {
            opt.seconds = count_arg(a, argv[++i], MAX_SECONDS);
        } else if (strcmp(a, "--frames") == 0) {
            opt.frames = count_arg(a, argv[++i], MAX_FRAMES);
        } else if (strcmp(a, "--scale") == 0) {
            opt.scale = count_arg(a, argv[++i], MAX_SCALE);
        } else {
            opt.dump_every = count_arg(a, argv[++i], MAX_FRAMES);
        }
    }
    if (!opt.disk)
        refuse("no --disk (%s)", USAGE);
    if (opt.seconds && opt.frames)
        refuse("--seconds and --frames together (%s)", USAGE);
    if (opt.wav && !opt.soundrom)
        refuse("--wav needs --sound-rom: there is no board to capture without it (%s)", USAGE);
    if (opt.dump_every && !opt.dump)
        refuse("--dump-every without --dump-frames (%s)", USAGE);
    if ((opt.scale || opt.fullscreen || opt.unpaced) && !opt.window)
        refuse("--scale, --fullscreen and --unpaced need --window (%s)", USAGE);
    if (!opt.overlay)
        opt.overlay = beside(opt.disk, "carnevil.overlay");
    if (!opt.nvram)
        opt.nvram = beside(opt.disk, "carnevil.nvram");
}

/* --- the files ------------------------------------------------------------------------------ */

static void check_disk(void)
{
    struct stat st;
    if (stat(opt.disk, &st) != 0)
        refuse("%s: %s", opt.disk, strerror(errno));
    if (!S_ISREG(st.st_mode))
        refuse("%s: not a regular file", opt.disk);
    if ((uint64_t)st.st_size != DISK_BYTES)
        refuse("%s: %" PRIu64 " bytes, not the %llu of the supported disk image", opt.disk,
               (uint64_t)st.st_size, DISK_BYTES);
}

/* The NVRAM file must be the CMOS's size if it exists, and its folder must exist and be
 * writable either way: the file is created there on a first run and replaced through a
 * temporary file and a rename at every save (dev_cmos.c), so a folder the program cannot
 * write would otherwise fail only at the end of the run (final review M1). cmos_load's own
 * refusals are stops, and these are the user's files, so they are checked here, before any
 * file is created. */
static void check_nvram(void)
{
    struct stat st;
    char *dir = beside(opt.nvram, ".");
    if (stat(opt.nvram, &st) == 0) {
        if (!S_ISREG(st.st_mode))
            refuse("%s: not a regular file, so not an NVRAM file", opt.nvram);
        if ((uint64_t)st.st_size != CMOS_SIZE)
            refuse("%s: %" PRIu64 " bytes, not the CMOS's %u", opt.nvram, (uint64_t)st.st_size,
                   CMOS_SIZE);
    } else if (errno != ENOENT) {
        refuse("%s: %s", opt.nvram, strerror(errno));
    }
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode))
        refuse("%s: its folder does not exist", opt.nvram);
    if (access(dir, W_OK | X_OK) != 0)
        refuse("%s: cannot write its folder (%s), where the NVRAM is saved", opt.nvram,
               strerror(errno));
    free(dir);
}

/* --sound-rom FILE: the DCS2 boot EPROM (sound102.u95), validated and loaded here -- before any
 * run file is created -- when the user gives it. A bad or wrong-size path refuses in one line, as
 * the disk and NVRAM paths do. It is optional at this milestone: the board is not clocked into the
 * run yet (that is a later task, where the EPROM becomes mandatory and defaults beside --disk), so
 * a plain run without --sound-rom is unaffected and stays trace-neutral. Loading the EPROM resets
 * and boots the board's (otherwise idle) memory system, which nothing in the run observes. */
static void check_sound_rom(void)
{
    struct stat st;
    FILE *f;
    uint8_t *buf;
    size_t n;
    char err[256];
    if (!opt.soundrom)
        return;
    if (stat(opt.soundrom, &st) != 0)
        refuse("%s: %s", opt.soundrom, strerror(errno));
    if (!S_ISREG(st.st_mode))
        refuse("%s: not a regular file, so not a sound ROM", opt.soundrom);
    if ((uint64_t)st.st_size != DCS_BOOTROM_BYTES)
        refuse("%s: %" PRIu64 " bytes, not the %u of the DCS sound EPROM (sound102.u95)",
               opt.soundrom, (uint64_t)st.st_size, (unsigned)DCS_BOOTROM_BYTES);
    buf = malloc(DCS_BOOTROM_BYTES);
    if (!buf)
        refuse("out of memory for the sound ROM");
    f = fopen(opt.soundrom, "rb");
    n = f ? fread(buf, 1, DCS_BOOTROM_BYTES, f) : 0;
    if (f)
        fclose(f);
    if (n != DCS_BOOTROM_BYTES)
        refuse("%s: cannot read the sound ROM", opt.soundrom);
    if (dcs_load_bootrom(buf, DCS_BOOTROM_BYTES, err, sizeof err) != 0)
        refuse("%s: %s", opt.soundrom, err);
    free(buf);
    /* clock the booted board into the run: the live DCS ioctls now reach the real DSP+SDRC board,
     * which the virtual clock advances on the machine thread so SPORT1 streams into the PCM ring
     * (the window frame tick drains it to audio). Without --sound-rom the board stays inactive and
     * the synthesised stub serves the run, trace-neutral. */
    dcs_activate();
}

/* The PCM the live board streamed, reported at the end of a run (an at-stop function, machine
 * thread). Only when the board was clocked in and not --quiet: the proof a --sound-rom run played. */
static void report_sound(void)
{
    uint64_t produced = 0, dropped = 0;
    uint32_t high_water = 0;
    if (opt.quiet || !dcs_active())
        return;
    dcs_pcm_stats(&produced, &dropped, &high_water);
    fprintf(stderr, "carnevil: DCS audio: %" PRIu64 " PCM frames produced, %" PRIu64 " dropped, "
            "ring high-water %" PRIu32 "\n", produced, dropped, high_water);
}

/* GAME.EXE from the open image's file system, checked against recomp_exe_sha256; its size in
 * *size. */
static uint8_t *read_game_exe(uint32_t *size, const char *through)
{
    struct fs_stat st;
    uint8_t digest[32], *data;
    char got[65];
    int h, n;
    if (fs_find(GAME_EXE, &st) != 0)
        refuse("%s: no %s on the disk's partition 1%s", opt.disk, GAME_EXE, through);
    if (st.size < EXE_HEADER || st.size > EXE_HEADER + RAM_SIZE || st.size % 4)
        refuse("%s: %s is %" PRIu32 " bytes, not an EXE that fits RAM%s", opt.disk, GAME_EXE,
               st.size, through);
    data = malloc(st.size);
    if (!data)
        refuse("out of memory");
    h = fs_open(GAME_EXE, 0);
    n = h < 0 ? -1 : fs_read(h, data, st.size);
    if (h >= 0)
        fs_close(h);
    if (n != (int)st.size)
        refuse("%s: cannot read %s from the disk's file system%s", opt.disk, GAME_EXE, through);
    sha256(data, st.size, digest);
    hex_of(digest, 32, got);
    if (strcmp(got, recomp_exe_sha256) != 0)
        refuse("%s: %s has SHA-256 %s%s; this program was generated from the one with SHA-256 "
               "%s", opt.disk, GAME_EXE, got, through, recomp_exe_sha256);
    *size = st.size;
    return data;
}

/* --- RAM and the entry state ----------------------------------------------------------- */

/* exe-format.md: header word 1 is the load address (and the entry), the image is file bytes
 * 8 on, copied to it. The only code that fills guest RAM directly. */
static void load_image(const uint8_t *exe, uint32_t size)
{
    uint32_t load = le32(exe + 4), n = size - EXE_HEADER;
    if (load != BOOT_ENTRY)
        refuse("%s: %s loads at 0x%08" PRIX32 ", not at the entry 0x%08X of "
               "config/boot_state.toml", opt.disk, GAME_EXE, load, BOOT_ENTRY);
    if (!mem_is_ram(load, n) || load < 0x80000000u)
        refuse("%s: %s's image 0x%08" PRIX32 " + 0x%" PRIX32 " is not inside kseg0 RAM",
               opt.disk, GAME_EXE, load, n);
    memcpy(ram + (load & 0x1FFFFFFFu), exe + EXE_HEADER, n);
}

/* The boot screen (drawn by 0x800C65D4) shows the version, then the serial number and the
 * manufacture date the U96 security chip reports. Those three sprintf formats are replaced in RAM
 * with this build's: the port's version, the short commit hash and the build date (buildinfo.h,
 * written by the Makefile). The new texts hold no '%', so the game's sprintf prints them as they
 * are and ignores its arguments. Each is checked against the original first and must fit in that
 * string's own slot (its length plus the NUL, before the next string), so nothing around it moves.
 * The game's arcade font has no lower case, so the hash is upper case. */

static void patch_string(uint32_t addr, const char *orig, uint32_t slot, const char *text)
{
    uint8_t *p = ram + (addr & 0x1FFFFFFFu);
    char buf[64];
    if (strlen(text) + 1 > slot || slot > sizeof buf)
        return; /* never spill into the next string */
    if (memcmp(p, orig, strlen(orig) + 1) != 0)
        return; /* not the supported image's text: leave it */
    memset(buf, 0, sizeof buf);
    memcpy(buf, text, strlen(text));
    memcpy(p, buf, slot);
}

static void patch_boot_screen(void)
{
    char text[64];
    snprintf(text, sizeof text, "CARNEVIL V%s", BUILD_VERSION);
    patch_string(0x8016E248u, "CARNEVIL V%d.%d.%d", 0x14u, text);
    snprintf(text, sizeof text, "COMMIT %s", BUILD_COMMIT[0] ? BUILD_COMMIT : "UNKNOWN");
    patch_string(0x8016E274u, "SERIAL NUMBER: %d", 0x14u, text);
    snprintf(text, sizeof text, "BUILD DATE %s", BUILD_DATE);
    patch_string(0x8016E288u, "MANUFACTURE DATE %02d/%02d/%02d", 0x20u, text);
}

static void entry_state(void)
{
    static const uint32_t gpr[32] = BOOT_GPR;
    memset(&cpu, 0, sizeof cpu);
    memcpy(cpu.r, gpr, sizeof cpu.r);
    cpu.r[0] = 0;
    cpu.hi = BOOT_HI;
    cpu.lo = BOOT_LO;
    cpu.pc = BOOT_ENTRY;
    cpu.slice = 0; /* the first check point ticks (machine_reset left slice_loaded at 0) */
    rt_set_fcsr(&cpu, BOOT_FCSR);
    m_status_set(BOOT_STATUS, 0xFFFFFFFFu);
}

static void host_io_failed(const char *message)
{
    rt_stop(RT_STOP_STATUS, "%s", message);
}

static void time_up(void *arg)
{
    char how[48];
    (void)arg;
    snprintf(how, sizeof how, "seconds %" PRIu64, opt.seconds);
    trace_end(how);
}

/* --- the WAV capture (--wav) ---------------------------------------------------------------- */

static void put_le(uint8_t *p, uint32_t v, int bytes)
{
    for (int i = 0; i < bytes; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

/* The 44-byte header of a 16-bit stereo PCM WAV of `frames` frames at `rate` Hz. */
static void wav_header(uint8_t h[44], uint32_t rate, uint64_t frames)
{
    uint32_t data = (uint32_t)(frames * 4 > 0xFFFFFFD0u ? 0xFFFFFFD0u : frames * 4);
    memcpy(h, "RIFF", 4);
    put_le(h + 4, data + 36, 4);
    memcpy(h + 8, "WAVEfmt ", 8);
    put_le(h + 16, 16, 4);
    put_le(h + 20, 1, 2); /* PCM */
    put_le(h + 22, 2, 2); /* stereo */
    put_le(h + 24, rate, 4);
    put_le(h + 28, rate * 4, 4);
    put_le(h + 32, 4, 2);  /* block align */
    put_le(h + 34, 16, 2); /* bits */
    memcpy(h + 36, "data", 4);
    put_le(h + 40, data, 4);
}

/* dcs_pcm_rate follows the DSP's timer registers, which the firmware reprograms while it boots,
 * so a single read at an arbitrary moment can be a transient value (seen: 48780, 65573 at a stop
 * 1 s and 20 s in). The rate of the file is the one that carried the most frames. */
#define WAV_RATES 8
static struct { uint32_t rate; uint64_t frames; } wav_rates[WAV_RATES];

static void wav_note_rate(uint64_t frames)
{
    uint32_t rate = dcs_pcm_rate();
    for (int i = 0; i < WAV_RATES; i++) {
        if (wav_rates[i].frames == 0 || wav_rates[i].rate == rate) {
            wav_rates[i].rate = rate;
            wav_rates[i].frames += frames;
            return;
        }
    }
}

static uint32_t wav_rate(void)
{
    int best = 0;
    for (int i = 1; i < WAV_RATES; i++)
        if (wav_rates[i].frames > wav_rates[best].frames)
            best = i;
    return wav_rates[best].frames ? wav_rates[best].rate : dcs_pcm_rate();
}

/* Machine thread: pop everything the board has streamed and append it to the WAV. Lock-free and
 * wall-clock-free; called from the once-per-frame hook, the same cadence that feeds audio_push. */
static void wav_drain(void)
{
    int16_t out[1024 * 2];
    uint8_t bytes[sizeof out];
    size_t n;
    if (!wav_file)
        return;
    while ((n = dcs_pcm_drain(out, 1024)) > 0) {
        wav_note_rate(n);
        for (size_t i = 0; i < n * 2; i++)
            put_le(bytes + i * 2, (uint16_t)out[i], 2);
        if (fwrite(bytes, 4, n, wav_file) != n)
            rt_stop(RT_STOP_STATUS, "%s: cannot write the WAV capture: %s", opt.wav,
                    strerror(errno));
        wav_frames += n;
        if (audio_on) /* a --window --wav run: the one drain feeds both */
            audio_push(out, n);
    }
}

/* At stop: the last frames, then the header's sizes fixed up, then closed. */
static void wav_close(void)
{
    uint8_t h[44];
    uint32_t rate;
    if (!wav_file)
        return;
    wav_drain();
    rate = wav_rate();
    wav_header(h, rate, wav_frames);
    if (fseek(wav_file, 0, SEEK_SET) != 0 || fwrite(h, 1, sizeof h, wav_file) != sizeof h)
        fprintf(stderr, "carnevil: %s: cannot finish the WAV header\n", opt.wav);
    if (fclose(wav_file) != 0)
        fprintf(stderr, "carnevil: %s: cannot close the WAV: %s\n", opt.wav, strerror(errno));
    wav_file = NULL;
    if (!opt.quiet)
        fprintf(stderr, "carnevil: WAV capture: %" PRIu64 " stereo frames at %" PRIu32 " Hz to %s\n",
                wav_frames, rate, opt.wav);
}

/* The ring's full hook for a --wav run (machine thread, the producer's own): drain to the file
 * now. The board streams before the card's first retrace, the frame hook's only drain, so the
 * start of every capture would otherwise overrun the ring. */
static void wav_ring_full(void *arg)
{
    (void)arg;
    wav_drain();
}

/* --wav: create the file (placeholder header), register its close, and drain a full ring on the
 * spot. Before the run starts. */
static void wav_begin(void)
{
    uint8_t h[44];
    if (!opt.wav)
        return;
    wav_file = fopen(opt.wav, "wb");
    wav_header(h, dcs_pcm_rate(), 0);
    if (!wav_file || fwrite(h, 1, sizeof h, wav_file) != sizeof h)
        refuse("%s: %s", opt.wav, strerror(errno));
    rt_at_stop(wav_close);
    dcs_pcm_set_full_hook(wav_ring_full, NULL);
}

/* The headless frame hook of a --wav run (machine thread, at the retrace): drain the ring to the
 * file, and keep a --dump-frames dump going, as the window's tick does. */
/* CARNEVIL_INPUT_SCRIPT (headless --wav runs, diagnostic): press PORT1 buttons at fixed VIRTUAL
 * times so a run is reproducible and can be lined up against a MAME capture driven the same way.
 * Format "kind@seconds[,kind@seconds...]", kind = coin | start | fire (fire = the P1 gun trigger,
 * held 0.25 s); seconds of guest time since power-on. Each press holds 0.25 s. The PORT1 bits are
 * active-low: COIN1 0x0001, START1 0x0004 (the same bits the window's keyboard uses). */
#define SCRIPT_MAX 32
static struct { int kind; uint64_t at_ns; } script[SCRIPT_MAX];
static int script_n = -1;

static void input_script_tick(void)
{
    static const uint16_t bit[2] = {0x0001u, 0x0004u}; /* coin, start */
    uint64_t now = machine.now, hold = 250000000ull;
    uint16_t clear = 0;
    int fire = 0;
    if (script_n < 0) {
        const char *s = getenv("CARNEVIL_INPUT_SCRIPT");
        script_n = 0;
        while (s && *s && script_n < SCRIPT_MAX) {
            int kind = !strncmp(s, "coin@", 5) ? 0 : !strncmp(s, "start@", 6) ? 1
                     : !strncmp(s, "fire@", 5) ? 2 : -1;
            const char *at = strchr(s, '@');
            if (kind < 0 || !at)
                break;
            script[script_n].kind = kind;
            script[script_n].at_ns = (uint64_t)(atof(at + 1) * 1e9);
            script_n++;
            s = strchr(s, ',');
            s = s ? s + 1 : NULL;
        }
    }
    for (int i = 0; i < script_n; i++) {
        if (now < script[i].at_ns || now >= script[i].at_ns + hold)
            continue;
        if (script[i].kind == 2)
            fire = 1;
        else
            clear |= bit[script[i].kind];
    }
    if (script_n > 0) {
        ioasic_live_clear_port1(clear);
        gun_set_aim(200, 128, 1, fire);
    }
}

/* --- input: the per-frame latch, recording and replay --------------------------------------- */

/* Every input the game can see reaches it at the retrace, once per frame, on the machine thread:
 * input_frame takes the window's (or the input script's) latest gun aim and PORT1 mask as the
 * live ones (gun_latch, ioasic_port1_latch), and the options menu's cheats are applied right after.
 * So the game's whole run is a function of (frame number -> gun, PORT1, cheats), and:
 *
 *   CARNEVIL_INPUT_RECORD=FILE  writes that function, one line per frame where it changes:
 *                               "FRAME GUN PORT1 CHEATS" (decimal, then hex), after a header line;
 *   CARNEVIL_INPUT_REPLAY=FILE  (headless only) sets the live inputs from such a file instead, and
 *                               applies the window's per-frame patches (the gun calibration and
 *                               the recorded cheats) as the window did.
 *
 * A replay of a window run's recording, on the same disk image, NVRAM and overlay files as they
 * were when the recording started, runs the game exactly as the window did: a window run with no
 * input writes the same trace as a headless one (tests/test_window.py), and the input arrives at
 * the same frames. Copy the NVRAM and overlay before recording; the run changes them. */
static uint32_t input_frame_no;
static FILE *rec_file;
static uint32_t rec_gun;
static int rec_p1 = -1, rec_cheats = -1;
struct input_rec { uint32_t frame, gun; uint16_t p1; uint8_t cheats; };
static struct input_rec *replay;
static size_t replay_n, replay_i;
static int replay_on;
static unsigned replay_cheats;

static void input_rec_close(void)
{
    if (rec_file)
        fclose(rec_file);
    rec_file = NULL;
}

/* input_begin: open the recording and/or load the replay named in the environment (run start,
 * before any frame). A file that cannot be opened or a malformed replay line refuses the run. */
static void input_begin(void)
{
    const char *rec = getenv("CARNEVIL_INPUT_RECORD"), *rep = getenv("CARNEVIL_INPUT_REPLAY");
    if (rep && *rep) {
        FILE *f = fopen(rep, "r");
        char line[256];
        size_t cap = 0;
        if (opt.window)
            refuse("CARNEVIL_INPUT_REPLAY replays headless; run it without --window");
        if (!f)
            refuse("%s: %s", rep, strerror(errno));
        while (fgets(line, sizeof line, f)) {
            struct input_rec r;
            unsigned p1, ch;
            if (line[0] == '#' || line[0] == '\n')
                continue;
            if (sscanf(line, "%" SCNu32 " %" SCNx32 " %x %x", &r.frame, &r.gun, &p1, &ch) != 4)
                refuse("%s: not an input recording line: %.60s", rep, line);
            r.p1 = (uint16_t)p1;
            r.cheats = (uint8_t)ch;
            if (replay_n == cap) {
                cap = cap ? cap * 2 : 256;
                replay = realloc(replay, cap * sizeof *replay);
                if (!replay)
                    refuse("%s: out of memory", rep);
            }
            replay[replay_n++] = r;
        }
        fclose(f);
        replay_on = 1;
    }
    if (rec && *rec) {
        rec_file = fopen(rec, "w");
        if (!rec_file)
            refuse("%s: %s", rec, strerror(errno));
        fprintf(rec_file, "# carnevil input recording v1, build %s: FRAME GUN PORT1 CHEATS\n",
                BUILD_COMMIT);
        rt_at_stop(input_rec_close);
    }
}

/* input_frame: at each retrace, make the frame's inputs live and return the cheats to apply.
 * `cheats_now` is the options menu's (window) or 0 (headless). */
static unsigned input_frame(unsigned cheats_now)
{
    uint32_t frame = input_frame_no++, gun;
    uint16_t p1;
    unsigned cheats;
    if (replay_on) {
        while (replay_i < replay_n && replay[replay_i].frame <= frame) {
            gun_set_live(replay[replay_i].gun);
            ioasic_port1_set_live(replay[replay_i].p1);
            replay_cheats = replay[replay_i].cheats;
            replay_i++;
        }
        return replay_cheats;
    }
    gun = gun_latch();
    p1 = ioasic_port1_latch();
    cheats = cheats_now;
    if (rec_file && (gun != rec_gun || (int)p1 != rec_p1 || (int)cheats != rec_cheats)) {
        fprintf(rec_file, "%" PRIu32 " %08" PRIX32 " %04X %02X\n", frame, gun, (unsigned)p1,
                cheats);
        rec_gun = gun;
        rec_p1 = (int)p1;
        rec_cheats = (int)cheats;
    }
    return cheats;
}

static void inject_gun_calib(void);
static void apply_cheats(unsigned on);

/* The headless frame hook of a --wav run or an input replay (machine thread, at the retrace):
 * the input script, the inputs' latch (or the replay), the window's per-frame patches when
 * replaying, the WAV drain, and a --dump-frames dump, as the window's tick does. */
static void wav_frame_tick(void *arg)
{
    unsigned cheats;
    (void)arg;
    input_script_tick();
    cheats = input_frame(0);
    if (replay_on) {
        inject_gun_calib();
        apply_cheats(cheats);
    }
    if (opt.wav)
        wav_drain();
    if (opt.dump)
        frames_dump_frame();
}

/* --- the window (--window) ----------------------------------------------------------------- */

/* The end of a --window run the user asked to quit (the window's close, Escape, or a signal in
 * window mode): the clean shutdown, like a signal's, but exit 0 -- the NVRAM is saved, the
 * overlay flushed and the trace closed by the at-stop functions. Runs on the machine thread
 * (the one holding the task baton: trace_end reads the guest state), from the frame hook or from
 * rt_poll_signal. */
static _Noreturn void end_window(void)
{
    trace_end("window closed");
}

/* rt_catch_signals' end in --window mode: a signal is a quit, not an interruption (exit 0). */
static _Noreturn void window_signal_end(int sig)
{
    (void)sig;
    end_window();
}

/* ui_quit_request's callback, called on the UI (main) thread when the user closes the window or
 * presses Escape: it only sets the flag the machine thread's frame hook reads, so the shutdown
 * runs on the machine thread through the same path a signal takes. */
static void request_quit(void)
{
    atomic_store(&quit_requested, 1);
}

/* SPIKE verification (CARNEVIL_GUN_DEBUG): read back the game's OWN gun-poll results from guest
 * RAM, so we see whether the game accepted our injected aim as a live on-screen crosshair, not
 * just that the ADC registers held our bytes. fn_800D4F6C latches, for P1: the raw 12-bit X at
 * 0x801E70B0 and raw Y at 0x70B4, the on-screen/valid flag (X-high bit 0x40) at 0x70B8, and the
 * calibrated screen position (clamped to 1..399 / 1..255) at 0x70CC (X) and 0x70D0 (Y). Logged
 * only when they change, to keep the frame hook quiet. */
static void gun_debug_readback(void)
{
    static int on = -1;
    static uint32_t last_x = 0xFFFFFFFFu, last_f = 0xFFFFFFFFu;
    uint32_t rawx, rawy, flag, scrx, scry;
    if (on < 0)
        on = getenv("CARNEVIL_GUN_DEBUG") ? 1 : 0;
    if (!on)
        return;
    rawx = mem_r32(ram, &cpu, 0x801E70B0u);
    rawy = mem_r32(ram, &cpu, 0x801E70B4u);
    flag = mem_r32(ram, &cpu, 0x801E70B8u);
    scrx = mem_r32(ram, &cpu, 0x801E70CCu);
    scry = mem_r32(ram, &cpu, 0x801E70D0u);
    if (scrx == last_x && flag == last_f)
        return;
    last_x = scrx;
    last_f = flag;
    fprintf(stderr, "carnevil: SPIKE GUN game-poll: rawX=0x%03X rawY=0x%03X onscreen-flag=0x%02X "
            "-> screen (%d,%d)\n", (unsigned)(rawx & 0xFFFu), (unsigned)(rawy & 0x3FFu),
            (unsigned)(flag & 0xFFu), (int)scrx, (int)scry);
}

/* SPIKE: inject a known linear gun calibration into the game's calib constants every frame, so
 * the mouse aim (sent in screen coordinates) lands the crosshair where the mouse points. The
 * game's gun poll (fn_800D4F6C) computes screenX = (rawX - offX)/sclX and screenY = Cy -
 * (rawY - offY)/sclY, with offX/sclX at 0x801E70C4/70BC, offY/sclY at 0x801E70C8/70C0, and the
 * ROM constant Cy at 0x8016FC6C. Choosing sclX = +SCL_X, offX = 0, sclY = -SCL_Y, offY = SCL_Y*Cy
 * makes the game recover screenX = rawX/SCL_X and screenY = rawY/SCL_Y exactly, i.e. the screen
 * position gun_set_aim encoded (raw = screen*scale). The game's own (default/NVRAM) calibration is
 * overwritten each frame, so an uncalibrated NVRAM no longer matters for aiming. Machine thread,
 * same as the game's poll -- no cross-thread access. Disable with CARNEVIL_GUN_NOCALIB. */
static void inject_gun_calib(void)
{
    static int on = -1;
    static uint32_t sclx_b, offx_b, scly_b, offy_b;
    static int ready;
    if (on < 0)
        on = getenv("CARNEVIL_GUN_NOCALIB") ? 0 : 1;
    if (!on)
        return;
    if (!ready) {
        uint32_t cy_b = mem_r32(ram, &cpu, 0x8016FC6Cu);
        float cy, sclx = (float)GUN_CAL_SCL_X, offx = 0.0f;
        float scly = -(float)GUN_CAL_SCL_Y, offy;
        memcpy(&cy, &cy_b, 4);
        offy = (float)GUN_CAL_SCL_Y * cy;
        memcpy(&sclx_b, &sclx, 4);
        memcpy(&offx_b, &offx, 4);
        memcpy(&scly_b, &scly, 4);
        memcpy(&offy_b, &offy, 4);
        ready = 1;
        if (getenv("CARNEVIL_GUN_DEBUG"))
            fprintf(stderr, "carnevil: SPIKE GUN calib injected: sclX=%g offX=%g sclY=%g "
                    "offY=%g (Cy=%g)\n", (double)sclx, (double)offx, (double)scly, (double)offy,
                    (double)cy);
    }
    mem_w32(ram, &cpu, 0x801E70BCu, sclx_b); /* sclX */
    mem_w32(ram, &cpu, 0x801E70C4u, offx_b); /* offX */
    mem_w32(ram, &cpu, 0x801E70C0u, scly_b); /* sclY */
    mem_w32(ram, &cpu, 0x801E70C8u, offy_b); /* offY */
}

/* The options menu's cheats (ui_cheats, UI_CHEAT_*), applied once per frame to the two player
 * structs: P1 at 0x801E0F60, P2 0x120 bytes on (GAME.EXE initialises both from 0x800E2FE4 and
 * updates them from 0x800E3DE8). Found from the code and checked by RAM snapshots of a scripted
 * game (a shot steps the ammo 6, 5, ... 0; the health bar stays full with MAX HEALTH on):
 *   +0x04 state: 4 while the player is in play (decrement_health, 0x800E2A34, does nothing
 *         otherwise), so nothing is written on the attract, select or continue screens;
 *   +0x24 health and +0x28 its maximum, floats (set together at the player's start, 0x800E2D48;
 *         the health-up path, 0x800E2A08, caps at +0x28);
 *   +0x9C rounds left and +0xA0 the clip size, ints (a shot, 0x800D5E78, decrements +0x9C; a
 *         reload, 0x800D5A14, copies +0xA0 into it; a weapon pick-up sets both).
 * Only values the game itself writes there are written, so turning a cheat off just lets the game
 * carry on from them. */
#define PLAYER_BASE    0x801E0F60u
#define PLAYER_STRIDE  0x120u
#define PLAYER_STATE   0x04u
#define PLAYER_HEALTH  0x24u
#define PLAYER_HEALTH_MAX 0x28u
#define PLAYER_AMMO    0x9Cu
#define PLAYER_CLIP    0xA0u
#define PLAYER_IN_PLAY 4u

static void apply_cheats(unsigned on)
{
    if (!on)
        return;
    for (uint32_t p = 0; p < 2; p++) {
        uint32_t base = PLAYER_BASE + p * PLAYER_STRIDE;
        uint32_t clip, ammo;
        if (mem_r32(ram, &cpu, base + PLAYER_STATE) != PLAYER_IN_PLAY)
            continue;
        if (on & UI_CHEAT_HEALTH)
            mem_w32(ram, &cpu, base + PLAYER_HEALTH, mem_r32(ram, &cpu, base + PLAYER_HEALTH_MAX));
        clip = mem_r32(ram, &cpu, base + PLAYER_CLIP);
        ammo = mem_r32(ram, &cpu, base + PLAYER_AMMO);
        if (clip == 0 || clip > 1000) /* no weapon set up yet */
            continue;
        if ((on & UI_CHEAT_AMMO) || ((on & UI_CHEAT_RELOAD) && ammo == 0))
            mem_w32(ram, &cpu, base + PLAYER_AMMO, clip);
    }
}

/* Esc-pause (window.c publishes it through ui_paused): a REAL pause -- freeze virtual time here, at
 * the frame boundary on the machine thread, so no guest instructions run and enemies stop. The
 * wait always has two escapes so the window can still close: the UI thread's own quit (the close
 * button / Cmd-Q sets quit_requested) and a signal (SIGINT/TERM/HUP, which rt_poll_signal turns
 * into the clean window shutdown). The UI thread can always clear the pause (Esc again), so there
 * is no deadlock. nanosleep keeps it idle, not a busy spin. */
static void pause_wait(void)
{
    while (ui_paused()) {
        struct timespec ts = {0, 8 * 1000 * 1000}; /* 8 ms */
        rt_poll_signal();              /* a pending signal ends the run here (does not return) */
        if (atomic_load(&quit_requested))
            end_window();              /* close / Cmd-Q while paused: clean exit 0 (does not return) */
        nanosleep(&ts, NULL);
    }
}

/* CARNEVIL_FRAME_STATS (diagnostic): the host time between consecutive frame ticks, without
 * the pacing's sleep, kept for the run and summarised on stderr at its end: percentiles and the
 * frames over the board's frame time (where a paced window has to catch up: visible stutter). */
static struct { int on; uint64_t last, *ms100; size_t n, cap; uint64_t slept; } fstats;

static uint64_t host_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static void frame_stats_end(void)
{
    size_t over = 0;
    if (!fstats.n)
        return;
    qsort(fstats.ms100, fstats.n, sizeof *fstats.ms100, cmp_u64);
    for (size_t i = 0; i < fstats.n; i++)
        over += fstats.ms100[i] > 1852; /* 18.52 ms: the board's 54 Hz frame */
    fprintf(stderr, "carnevil: frame stats: %zu frames, ms p50 %.2f p90 %.2f p99 %.2f max %.2f, "
            "%zu over 18.5 ms\n", fstats.n, fstats.ms100[fstats.n / 2] / 100.0,
            fstats.ms100[fstats.n * 9 / 10] / 100.0, fstats.ms100[fstats.n * 99 / 100] / 100.0,
            fstats.ms100[fstats.n - 1] / 100.0, over);
    {
        unsigned long u[5]; /* the GPU's texture upscale, when it upscaled anything */
        gpu_upscale_stats(u);
        if (u[0])
            fprintf(stderr, "carnevil: texture upscale: %lu textures upscaled in %lu ms "
                    "(longest %lu us), %lu given up to the budget, %lu MB held\n", u[0], u[3],
                    u[4], u[1], u[2]);
    }
}

static void frame_stats_tick(uint64_t slept_ns)
{
    uint64_t now;
    if (!fstats.on) {
        if (!getenv("CARNEVIL_FRAME_STATS"))
            return;
        fstats.on = 1;
        rt_at_stop(frame_stats_end);
        fstats.last = host_ns();
        return;
    }
    now = host_ns();
    if (fstats.n == fstats.cap) {
        fstats.cap = fstats.cap ? fstats.cap * 2 : 4096;
        fstats.ms100 = realloc(fstats.ms100, fstats.cap * sizeof *fstats.ms100);
    }
    if (fstats.ms100)
        fstats.ms100[fstats.n++] = (now - fstats.last - slept_ns) / 10000u;
    fstats.last = now;
}

/* CARNEVIL_VDRAW_COUNT (diagnostic): count the draw events the model emits (runtime/hw/vdraw.h)
 * and write the totals on stderr at the end of the run, one line. It turns the event hooks on
 * without a renderer, so a run can show the events change nothing the machine does. */
static void vdraw_count_end(void)
{
    char line[256];
    vdraw_count_line(line, sizeof line);
    fprintf(stderr, "%s\n", line);
    vdraw_batch_line(line, sizeof line); /* and the batches, when a renderer took them */
    if (line[0])
        fprintf(stderr, "%s\n", line);
}

static void vdraw_count_begin(void)
{
    if (!getenv("CARNEVIL_VDRAW_COUNT"))
        return;
    vdraw_count_enable(1);
    rt_at_stop(vdraw_count_end);
}

/* CARNEVIL_SNAP_DIR=DIR (diagnostic): every 270th frame the window shows, as DIR/NNNNN.ppm,
 * exactly what it was handed and took (the card's frame from the machine thread, or the
 * ENHANCED or GPU renderer's from the render thread; a frame the window drops, ui.h, is not
 * snapped). window.c adds DIR/pause-K-before.ppm, -held.ppm and -after.ppm around the K-th
 * Esc pause. Two refinements, for
 * the GPU tests (tests/test_gpu.py): CARNEVIL_SNAP_FRAMES=N[,N...] snaps those frames instead
 * of every 270th; CARNEVIL_SNAP_RESIZE=1 snaps as well every frame whose size differs from the
 * frame shown before it (the first frame after a rescale). These are read once at the start
 * (snap_begin), before either thread hands a frame. */
#define SNAP_LIST_MAX 64
static const char *snap_dir;
static int snap_list[SNAP_LIST_MAX], snap_list_n, snap_resize;
static _Atomic unsigned snap_last_size; /* w << 16 | h of the last frame shown */

static void snap_begin(void)
{
    const char *s = getenv("CARNEVIL_SNAP_FRAMES"), *r = getenv("CARNEVIL_SNAP_RESIZE");
    snap_dir = getenv("CARNEVIL_SNAP_DIR");
    snap_resize = r && strcmp(r, "1") == 0;
    while (s && *s && snap_list_n < SNAP_LIST_MAX) {
        char *end;
        long n = strtol(s, &end, 10);
        if (end == s || n < 0)
            break;
        snap_list[snap_list_n++] = (int)n;
        s = *end == ',' ? end + 1 : NULL;
    }
}

static int snap_wanted(int number, int w, int h)
{
    unsigned size = (unsigned)(w & 0xFFFF) << 16 | (unsigned)(h & 0xFFFF);
    unsigned was = atomic_exchange(&snap_last_size, size);
    if (snap_resize && was != size)
        return 1;
    if (!snap_list_n)
        return number % 270 == 0;
    for (int i = 0; i < snap_list_n; i++)
        if (snap_list[i] == number)
            return 1;
    return 0;
}

static void snap_frame(int number, const uint32_t *xrgb, int w, int h)
{
    char path[1024];
    FILE *fp;
    const char *dir = snap_dir;
    if (!dir || !snap_wanted(number, w, h))
        return;
    snprintf(path, sizeof path, "%s/%05d.ppm", dir, number);
    fp = fopen(path, "wb");
    if (!fp)
        return;
    fprintf(fp, "P6\n%d %d\n255\n", w, h);
    for (int i = 0; i < w * h; i++) {
        uint8_t px[3] = {(uint8_t)(xrgb[i] >> 16), (uint8_t)(xrgb[i] >> 8), (uint8_t)xrgb[i]};
        fwrite(px, 1, 3, fp);
    }
    fclose(fp);
}

/* The render thread's consumer (vdraw_consumer_start, --window): every batch, in order, to the
 * renderers. The CPU ENHANCED renderer takes them (vhd_replay; it does nothing unless an
 * ENHANCED VD_RESEED is in force) and, once a batch ends with its frame's VD_FRAME, hands that
 * frame to the window and the snapshots. The GPU backend (runtime/ui/gpu/gpu.h) takes them
 * too (gpu_replay; it does nothing unless it was opened and a GPU VD_RESEED is in force) and,
 * when it has a frame read back, hands that instead; whether it does is told to the machine
 * thread (vhd_gpu_shows), which shows the card's picture until then, and again if the backend
 * stops (it fails, or a reseed turns it off). The one frame a GPU reseed leaves without a
 * read-back (a rescale) does not count as stopping: the window keeps the last GPU frame for it,
 * rather than the machine slipping in one 1x card frame. With CARNEVIL_GPU_NULL=1 the backend
 * is never opened: the null backend of ruling R4. The window drops a frame older than the one
 * it holds (ui.h), so where the machine's picture and the render thread's queued frames
 * overlap at a switch the picture never steps back. */
static void render_batch(const struct vdraw_batch *b, void *arg)
{
    int w = 0, h = 0, number;
    (void)arg;
    vhd_replay(b);
    gpu_replay(b);
    if (b->frame == VDRAW_NO_FRAME)
        return;
    number = voodoo_screen_hd(hd_xrgb, (int)HD_MAX_PIXELS, &w, &h);
    if (number < 0) {
        number = gpu_frame(hd_xrgb, (int)HD_MAX_PIXELS, &w, &h);
        if (number >= 0 || !gpu_drawing())
            vhd_gpu_shows(number >= 0);
    }
    if (number >= 0 && ui_frame(hd_xrgb, number, w, h))
        snap_frame(number, hd_xrgb, w, h);
}

/* The card's once-per-frame hook in --window mode (machine thread, at the retrace): end the run
 * if the user has asked to quit, freeze while Esc-paused, hand the displayed frame to the window
 * (the card's own; with the ENHANCED renderer on, the render thread hands its frame instead),
 * keep the gun calibration injected, drain the DCS PCM ring to audio, dump it when --dump-frames
 * is also set, then pace to the board's speed unless --unpaced. */
static void window_frame_tick(void *arg)
{
    int w = 0, h = 0, number;
    unsigned cheats;
    (void)arg;
    if (atomic_load(&quit_requested))
        end_window();
    pause_wait(); /* if Esc-paused, block here until resumed / quit -- virtual time stops */
    cheats = input_frame(ui_cheats()); /* this frame's inputs go live (and are recorded) */
    {
        /* CARNEVIL_RENDER_SCRIPT's entries due at this game time, and the card's visible size
         * for gpunative (window.c); a request lands at this retrace's vhd_apply */
        uint32_t vw = 0, vh = 0;
        (void)vvid_visible(&vw, &vh);
        ui_render_tick(machine.now, vw, vh);
    }
    if (!vhd_shows()) { /* the card's own picture */
        number = voodoo_screen(win_xrgb, (int)WIN_MAX_PIXELS, &w, &h);
        if (number >= 0 && ui_frame(win_xrgb, number, w, h))
            snap_frame(number, win_xrgb, w, h);
    }
    inject_gun_calib();   /* keep the mouse aim landing the crosshair (game's NVRAM calib is unset) */
    apply_cheats(cheats); /* the options menu's CHEATS page */
    gun_debug_readback(); /* CARNEVIL_GUN_DEBUG: observe the game's own gun poll */
    /* drain the DCS PCM ring to the audio device. The drain is lock-free and never blocks the
     * machine thread; a small stack buffer flushes the whole ring in chunks. Until the board is
     * clocked into the live run (Task 9) the ring is empty, so this is a no-op here. */
    if (wav_file) {
        wav_drain(); /* also feeds the audio device when it is open */
    } else if (audio_on) {
        int16_t out[1024 * 2];
        size_t n;
        while ((n = dcs_pcm_drain(out, 1024)) > 0)
            audio_push(out, n);
    }
    if (opt.dump)
        frames_dump_frame();
    {
        uint64_t t0 = fstats.on ? host_ns() : 0;
        if (!opt.unpaced)
            pace_frame(voodoo_ps_to_ns(voodoo_frame_time_ps()));
        frame_stats_tick(fstats.on ? host_ns() - t0 : 0);
    }
}

/* --- the run ------------------------------------------------------------------------------- */

/* Start-up and the run (carnevil.c's top comment). In --window mode this runs on the machine
 * thread, which becomes the scheduler's context (tasks_reset); headless it runs on main. It does
 * not return: the run ends through trace_end, trace_interrupted or rt_stop, which exit. */
static _Noreturn void run_machine(void)
{
    char err[1024];
    uint8_t *exe;
    uint32_t size;

    machine_reset();
    hw_reset();
    loader_reset();
    tasks_reset();
    /* from here a signal only sets a flag; the first check point after it ends the run.
     * Headless, a signal interrupts (exit 130); in --window mode it is a quit (exit 0). */
    rt_catch_signals(opt.window ? window_signal_end : trace_interrupted);

    check_disk();
    check_nvram();
    check_sound_rom();
    /* the dump folder is checked here, before the overlay and the NVRAM are created: a
     * folder the program cannot write is the user's error, refused in one line (Review
     * Focus 5), not a stop part way through a run that has already made files. */
    if (opt.dump) {
        const char *why = frames_dir_error(opt.dump);
        if (why)
            refuse("--dump-frames %s: %s", opt.dump, why);
    }
    if (img_open(opt.disk, NULL, err, sizeof err) != 0)
        refuse("%s", err);
    free(read_game_exe(&size, ""));
    if (opt.trace && trace_open(opt.trace, err, sizeof err) != 0)
        refuse("%s", err);
    if (img_open(opt.disk, opt.overlay, err, sizeof err) != 0)
        refuse("%s", err);
    exe = read_game_exe(&size, " (through the overlay)");
    cmos_load(opt.nvram);
    rt_at_stop(img_flush);
    rt_at_stop(report_sound); /* the PCM the live board streamed, at the end of a --sound-rom run */
    if (opt.window) {
        /* the render thread the draw events go to a frame at a time (vdraw.h). Its stop
         * consumes every batch and joins it, so it never runs past the exit; it is registered
         * before the count's line, which then counts every batch consumed. */
        snap_begin();
        if (vdraw_consumer_start(render_batch, NULL) != 0)
            refuse("cannot start the render thread");
        rt_at_stop(vdraw_consumer_stop);
    }
    vdraw_count_begin(); /* CARNEVIL_VDRAW_COUNT: the draw events, counted */
    wav_begin();              /* --wav: the capture file, drained once per frame */
    /* from here a host I/O error on the image or the overlay stops, naming the file: it is
     * not the game's disk error, so it must not reach the game as the loader's -1 */
    img_set_host_error(host_io_failed);

    ram = calloc(1, RAM_SIZE);
    if (!ram)
        refuse("out of memory for the guest's RAM");
    load_image(exe, size);
    patch_boot_screen();
    free(exe);
    entry_state();

    loader_set_console_echo(!opt.quiet);
    trace_attach(ram, &cpu, opt.frames, opt.quiet);
    if (opt.seconds)
        vclock_at(opt.seconds * NS_PER_SECOND, time_up, NULL);
    /* the dump's frames.txt is opened here, where a host-I/O error is a stop: the folder was
     * checked above, so this fails only on something unknowable until the run (a file in the
     * way, a full disk), which stops the runtime naming the file. */
    if (opt.dump)
        frames_begin(opt.dump, opt.dump_every);
    /* in --window mode the card's frame hook drives the window (and the dump too, if any), so it
     * takes the hook after frames_begin; the pacing starts here, at the entry (virtual time 0) */
    input_begin();
    if ((opt.wav || replay_on) && !opt.window)
        voodoo_set_frame_hook(wav_frame_tick, NULL);
    if (opt.window) {
        char aerr[256];
        voodoo_set_frame_hook(window_frame_tick, NULL);
        /* open the audio device at the board's stereo output rate. Audio is optional: on -1 the
         * window runs silent (audio_open names the reason). The frame tick drains the ring into it. */
        audio_on = audio_open((int)dcs_pcm_rate(), 2, aerr, sizeof aerr) == 0;
        if (!audio_on && !opt.quiet)
            fprintf(stderr, "carnevil: %s; the window runs without sound\n", aerr);
        if (!opt.unpaced)
            pace_start();
    }

    rt_call(ram, &cpu, BOOT_ENTRY);
    rt_stop(RT_STOP_STATUS, "GAME.EXE's entry 0x%08X returned (pc as last stored 0x%08" PRIX32
            "): `_start` ends in a jump to main, whose scheduler never returns", BOOT_ENTRY,
            cpu.pc);
}

static void *machine_thread(void *arg)
{
    (void)arg;
    run_machine(); /* does not return: the run ends by exiting the whole program */
}

int main(int argc, char **argv)
{
    parse(argc, argv);

    if (!opt.window) {
        run_machine(); /* headless: never returns */
        return 0;      /* unreachable */
    }

    /* --window: open the window before any run file is created (so a window that cannot start is
     * one clean line and exit 2, like the other file errors), then run the machine on its own
     * thread and keep this, the first thread, for the window's event loop (ui_loop). */
    {
        char err[1024];
        pthread_t t;
        if (ui_open((int)opt.scale, opt.fullscreen, err, sizeof err) != 0)
            refuse("%s", err);
        win_xrgb = malloc((size_t)WIN_MAX_PIXELS * sizeof *win_xrgb);
        hd_xrgb = malloc((size_t)HD_MAX_PIXELS * sizeof *hd_xrgb);
        if (!win_xrgb || !hd_xrgb)
            refuse("out of memory for the window's frame buffer");
        ui_quit_request(request_quit);
        if (pthread_create(&t, NULL, machine_thread, NULL) != 0)
            refuse("cannot start the machine thread: %s", strerror(errno));
        ui_loop();          /* until the machine ends the program, or the user quits */
        pthread_join(t, NULL); /* the machine thread ends the program; this is for tidiness */
        return 0;
    }
}
