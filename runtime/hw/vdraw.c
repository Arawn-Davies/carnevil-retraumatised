/* vdraw.c: the draw-event layer's dispatch (vdraw.h): the one sink the software Voodoo's
 * hooks send their events to, the flag that turns the hooks on, and the counter behind
 * CARNEVIL_VDRAW_COUNT.
 *
 * The flag is the hooks' only cost when nobody listens, so it is a plain int the inline
 * vdraw_on() reads; it is set whenever a sink or the counter is on. Everything here is on the
 * machine thread, as the emission is.
 */
#include <inttypes.h>
#include <stdio.h>

#include "vdraw.h"

int vdraw_active;

static vdraw_sink_fn sink;
static void *sink_arg;
static int counting;
static uint64_t counts[VD_KINDS];

static void update(void)
{
    vdraw_active = sink != NULL || counting;
}

void vdraw_set_sink(vdraw_sink_fn fn, void *arg)
{
    sink = fn;
    sink_arg = arg;
    update();
}

vdraw_sink_fn vdraw_sink(void)
{
    return sink;
}

void vdraw_emit(const struct vdraw_event *e)
{
    if (counting && (unsigned)e->kind < VD_KINDS)
        counts[e->kind]++;
    if (sink)
        sink(e, sink_arg);
}

void vdraw_count_enable(int on)
{
    counting = on;
    update();
}

uint64_t vdraw_count(enum vdraw_kind kind)
{
    return (unsigned)kind < VD_KINDS ? counts[kind] : 0;
}

void vdraw_count_line(char *buf, size_t n)
{
    snprintf(buf, n,
             "carnevil: vdraw: %" PRIu64 " triangles, %" PRIu64 " fastfills, %" PRIu64
             " lfb pixels, %" PRIu64 " texture writes, %" PRIu64 " swaps, %" PRIu64
             " cluts, %" PRIu64 " frames, %" PRIu64 " reseeds",
             counts[VD_TRIANGLE], counts[VD_FASTFILL], counts[VD_LFB_PIXEL],
             counts[VD_TEX_WRITE], counts[VD_SWAP], counts[VD_CLUT], counts[VD_FRAME],
             counts[VD_RESEED]);
}
