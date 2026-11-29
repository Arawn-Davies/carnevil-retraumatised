/* frames.h: the --dump-frames output (frames.c). carnevil.c checks the folder before any host
 * file is created (frames_dir_error, one line and exit 2 when it is not usable) and, once the
 * run's host-I/O errors stop the runtime, starts the dump (frames_begin). */
#ifndef CARNEVIL_FRAMES_H
#define CARNEVIL_FRAMES_H

#include <stdint.h>

/* NULL when `dir` can hold the dump (an existing, writable directory), else the reason, for
 * carnevil.c to refuse with. */
const char *frames_dir_error(const char *dir);

/* Start dumping into `dir`: write frames.txt (its header now) and, every `every`-th frame,
 * NNNNN.rgb; install the once-per-frame hook. A host-I/O failure stops the runtime (rt_stop),
 * naming the file. */
void frames_begin(const char *dir, uint32_t every);

/* frames_dump_frame: write the current frame's dump line (and pixels, every N-th), as the
 * once-per-frame hook does. For --window --dump-frames together, where carnevil.c's own frame
 * hook drives both the window and the dump (only one card frame hook exists); frames_begin must
 * have been called first. */
void frames_dump_frame(void);

#endif
