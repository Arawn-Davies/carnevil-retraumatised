/* pace.h: real-time pacing for the window (runtime/main/pace.c).
 *
 * Headless, the runtime runs as fast as the host can; with --window the picture must play at
 * the board's speed. pace maps the virtual clock's nanoseconds (machine.h: time since
 * GAME.EXE's entry, counted from the work the CPU does) onto host monotonic time: a linear map
 * anchored at pace_start (virtual 0 at the host time of the call). Once per frame, at the
 * card's retrace, pace_frame sleeps until the host time the frame's virtual time maps to.
 *
 * When the machine has fallen more than PACE_RESYNC_NS behind the host (a host that stalled, or
 * a stretch the machine could not keep up with), the old anchor would make it sleep nothing for
 * a long run of frames while it caught up; instead pace drops the anchor onto the present and
 * counts a resync, so the picture goes on from now at the board's speed rather than racing.
 */
#ifndef CARNEVIL_PACE_H
#define CARNEVIL_PACE_H

#include <stddef.h>
#include <stdint.h>

/* More than this far behind the host (ns), pace_frame re-anchors and counts a resync. */
#define PACE_RESYNC_NS 100000000ull /* 100 ms */

/* pace_start: anchor the map at the present (host time now <-> virtual time 0); call once,
 * before the first frame, from the thread that will call pace_frame. */
void pace_start(void);

/* pace_frame: with the frame's virtual time (ns since the entry), sleep until the host time it
 * maps to. When the machine is more than PACE_RESYNC_NS behind the host, re-anchor on the
 * present and count a resync instead (and do not sleep). Never sleeps for less than zero; after
 * a resync no single sleep is longer than the gap to the next frame. */
void pace_frame(uint64_t virtual_ns);

/* pace_resyncs: how many times pace_frame has re-anchored since pace_start. */
uint64_t pace_resyncs(void);

/* pace_set_clock: replace the host clock (monotonic ns) and the sleep (ns) for tests; either
 * may be NULL to keep the default. Call before pace_start. */
void pace_set_clock(uint64_t (*now_ns)(void), void (*sleep_ns)(uint64_t));

#endif
