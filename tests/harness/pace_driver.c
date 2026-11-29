/* pace_driver.c: drive runtime/main/pace.c with a clock the test controls, for
 * tests/test_pace.py's test_pace_maps_time. It links only pace.c (no runtime), installs a fake
 * monotonic clock whose "sleep" simply advances the clock, and runs the commands on stdin:
 *
 *   start            pace_set_clock(fake) once, then pace_start()
 *   advance N        move the fake clock forward N ns with no sleep (work, or a host stall)
 *   frame V          pace_frame(V); prints "slept N" (the ns this frame slept)
 *   resyncs          prints "resyncs N" (pace_resyncs())
 *   now              prints "now N" (the fake clock)
 *
 * All numbers are decimal nanoseconds. The fake clock starts at a non-zero value so the test
 * exercises a real host_base, not zero.
 */
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "pace.h"

static uint64_t fake_now = 1000000000ull; /* a non-zero monotonic base */
static uint64_t frame_slept;

static uint64_t now_fn(void)
{
    return fake_now;
}

static void sleep_fn(uint64_t ns)
{
    fake_now += ns;
    frame_slept += ns;
}

int main(void)
{
    char line[256];
    while (fgets(line, sizeof line, stdin)) {
        uint64_t n;
        if (strncmp(line, "start", 5) == 0) {
            pace_set_clock(now_fn, sleep_fn);
            pace_start();
        } else if (sscanf(line, "advance %" SCNu64, &n) == 1) {
            fake_now += n;
        } else if (sscanf(line, "frame %" SCNu64, &n) == 1) {
            frame_slept = 0;
            pace_frame(n);
            printf("slept %" PRIu64 "\n", frame_slept);
        } else if (strncmp(line, "resyncs", 7) == 0) {
            printf("resyncs %" PRIu64 "\n", pace_resyncs());
        } else if (strncmp(line, "now", 3) == 0) {
            printf("now %" PRIu64 "\n", fake_now);
        }
    }
    return 0;
}
