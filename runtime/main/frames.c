/* frames.c: the --dump-frames output. Once per frame, at the Voodoo's retrace (the hook
 * voodoo_set_frame_hook installs), the displayed buffer is read out through the card's output
 * stage (voodoo_screen) as 24-bit RGB and written to disk: a line per frame in frames.txt
 * (number, time in ns since power-on, visible width and height, and the SHA-256 of the pixels
 * as 24-bit RGB rows) and, every N-th frame, the pixels themselves as NNNNN.rgb. This is the
 * format MAME's capture used (docs/analysis/frame-capture.md, "The frames"); a replay of
 * MAME's write stream (tests/harness/frames_driver.c) is compared against it.
 *
 * The folder is checked before the run (frames_dir_error, which carnevil.c refuses on); a
 * write that fails during the run stops the runtime the way its other host-I/O errors do
 * (rt_stop, naming the file).
 */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../disk/disk.h"
#include "../hw/hw.h"
#include "frames.h"
#include "le.h"
#include "machine.h"

/* The frame buffer's pixels (2 MB of 16-bit pixels): the largest a visible area can be. */
#define MAX_PIXELS (1u << 20)

static struct {
    const char *dir;
    uint32_t every;
    FILE *list;
    uint32_t *xrgb;
    uint8_t *rgb;
    char path[1200];
} fr;

const char *frames_dir_error(const char *dir)
{
    struct stat st;
    if (stat(dir, &st) != 0)
        return strerror(errno);
    if (!S_ISDIR(st.st_mode))
        return "not a directory";
    if (access(dir, W_OK | X_OK) != 0)
        return strerror(errno);
    return NULL;
}

static _Noreturn void stop_io(const char *path, const char *why)
{
    rt_stop(RT_STOP_STATUS, "the frame dump could not write %s: %s", path, why);
}

/* Read the displayed buffer and write its line (and, every N-th, its pixels). */
static void frame_tick(void *arg)
{
    uint8_t digest[32];
    char sha[65];
    int w = 0, h = 0, number;
    uint64_t pixels, i;
    (void)arg;
    number = voodoo_screen(fr.xrgb, (int)MAX_PIXELS, &w, &h);
    if (number < 0) /* before the video timing is programmed: no frame */
        return;
    pixels = (uint64_t)w * (uint64_t)h;
    for (i = 0; i < pixels; i++) {
        fr.rgb[3 * i] = (uint8_t)(fr.xrgb[i] >> 16);
        fr.rgb[3 * i + 1] = (uint8_t)(fr.xrgb[i] >> 8);
        fr.rgb[3 * i + 2] = (uint8_t)fr.xrgb[i];
    }
    sha256(fr.rgb, (size_t)(pixels * 3), digest);
    hex_of(digest, 32, sha);
    if (fprintf(fr.list, "%u %" PRIu64 " %d %d %s\n", (unsigned)number,
                voodoo_frame_time_ps() / 1000u, w, h, sha) < 0 || fflush(fr.list) != 0) {
        snprintf(fr.path, sizeof fr.path, "%s/frames.txt", fr.dir);
        stop_io(fr.path, strerror(errno));
    }
    if (fr.every != 0 && (unsigned)number % fr.every == 0) {
        FILE *f;
        snprintf(fr.path, sizeof fr.path, "%s/%05u.rgb", fr.dir, (unsigned)number);
        f = fopen(fr.path, "wb");
        if (!f || fwrite(fr.rgb, 1, (size_t)(pixels * 3), f) != pixels * 3 ||
            fclose(f) != 0) {
            const char *why = strerror(errno);
            if (f)
                fclose(f);
            stop_io(fr.path, why);
        }
    }
}

void frames_begin(const char *dir, uint32_t every)
{
    char path[1200];
    fr.dir = dir;
    fr.every = every ? every : 1;
    fr.xrgb = malloc((size_t)MAX_PIXELS * sizeof *fr.xrgb);
    fr.rgb = malloc((size_t)MAX_PIXELS * 3);
    if (!fr.xrgb || !fr.rgb)
        rt_stop(RT_STOP_STATUS, "out of memory for the frame dump's buffers");
    snprintf(path, sizeof path, "%s/frames.txt", dir);
    fr.list = fopen(path, "w");
    if (!fr.list || fprintf(fr.list, "# frame time_ns width height sha256\n") < 0)
        stop_io(path, strerror(errno));
    voodoo_set_frame_hook(frame_tick, NULL);
}

void frames_dump_frame(void)
{
    frame_tick(NULL);
}
