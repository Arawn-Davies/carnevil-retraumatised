/* pace.c: map the virtual clock onto host time, a frame at a time (pace.h).
 *
 * The map is y = host_base + (virtual_ns - virtual_base): a line of slope one (a nanosecond of
 * virtual time is a nanosecond of host time, the board's own speed), re-anchored by pace_start
 * and by a resync. pace_frame reads the host clock, works out the host time this frame should
 * display at, and sleeps the difference when the frame is early; when it is late by more than
 * PACE_RESYNC_NS it re-anchors on the present so the backlog is not slept away all at once.
 *
 * The host clock and the sleep are indirected through function pointers so a test can drive the
 * map with a clock it controls (pace_set_clock); the defaults are CLOCK_MONOTONIC and a
 * nanosleep that completes across a signal.
 */
#define _POSIX_C_SOURCE 200809L

#include "pace.h"

#include <errno.h>
#include <time.h>

static uint64_t host_now_default(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void host_sleep_default(uint64_t ns)
{
    struct timespec req;
    req.tv_sec = (time_t)(ns / 1000000000ull);
    req.tv_nsec = (long)(ns % 1000000000ull);
    /* nanosleep writes the time left into req on a signal, so the loop completes the full
     * duration (a window-mode signal only ends the run at the next check point, not here). */
    while (nanosleep(&req, &req) != 0 && errno == EINTR)
        ;
}

static uint64_t (*now_fn)(void) = host_now_default;
static void (*sleep_fn)(uint64_t) = host_sleep_default;

static uint64_t host_base;    /* host time (ns) of the anchor */
static uint64_t virtual_base; /* virtual time (ns) of the anchor */
static uint64_t resyncs;

void pace_set_clock(uint64_t (*now_ns)(void), void (*sleep_ns)(uint64_t))
{
    now_fn = now_ns ? now_ns : host_now_default;
    sleep_fn = sleep_ns ? sleep_ns : host_sleep_default;
}

void pace_start(void)
{
    host_base = now_fn();
    virtual_base = 0;
    resyncs = 0;
}

void pace_frame(uint64_t virtual_ns)
{
    uint64_t now = now_fn();
    /* the host time this frame should display at */
    uint64_t target = host_base + (virtual_ns >= virtual_base ? virtual_ns - virtual_base : 0);
    if (now >= target) {
        /* the machine is at or behind schedule: fall through with no sleep, but if it is more
         * than PACE_RESYNC_NS behind, re-anchor so the backlog is not chased frame by frame */
        if (now - target > PACE_RESYNC_NS) {
            host_base = now;
            virtual_base = virtual_ns;
            resyncs++;
        }
        return;
    }
    sleep_fn(target - now);
}

uint64_t pace_resyncs(void)
{
    return resyncs;
}
