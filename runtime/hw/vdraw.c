/* vdraw.c: the draw-event layer's dispatch (vdraw.h): the one sink the software Voodoo's
 * hooks send their events to, the flag that turns the hooks on, the counter behind
 * CARNEVIL_VDRAW_COUNT, and the batches that carry a frame's events to the render thread.
 *
 * The flag is the hooks' only cost when nobody listens, so it is a plain int the inline
 * vdraw_on() reads; it is set whenever a sink or the counter is on. The sink, the counter and
 * the batch being filled are the machine thread's, as the emission is.
 *
 * The queue is a list of batches under one mutex, with a condition for each side: the machine
 * thread waits for room (pending < VDRAW_QUEUE_FRAMES), the render thread for a batch, and a
 * machine thread that needs the render thread idle (vdraw_queue_wait_empty) for that. Consumed
 * batches go to a short free list with their memory, so a frame's batch is normally filled
 * into memory a recent one already had and the machine thread rarely allocates.
 */
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

/* --- the batches ------------------------------------------------------------------------- */

#define HEADER 4u     /* uint16_t kind, uint16_t payload size */
#define BULK_ALIGN 16u /* a VD_RESEED's copies start aligned, so they are read in place */
#define FREE_MAX (VDRAW_QUEUE_FRAMES + 2)
#define FB_BYTES ((size_t)VFB_PIXELS * sizeof(uint16_t))
#define KNOWN_BYTES ((size_t)TMU_TEX_BYTES / 8)

static pthread_mutex_t qlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t q_room = PTHREAD_COND_INITIALIZER;  /* pending fell below the limit */
static pthread_cond_t q_batch = PTHREAD_COND_INITIALIZER; /* a batch, or stop */
static pthread_cond_t q_idle = PTHREAD_COND_INITIALIZER;  /* a batch consumed */
static struct vdraw_batch *qhead, *qtail, *freelist;
static size_t pending, max_pending, nfree;
static int busy; /* the render thread is consuming a batch it popped */

/* machine thread: the batch being filled, and the counts */
static struct vdraw_batch *cur;
static uint64_t made, made_bytes;
static size_t max_bytes;
static uint32_t max_frame;
static uint64_t consumed; /* under qlock */

/* The payload an event stores: the members it uses (vdraw.h). */
static size_t payload_size(const struct vdraw_event *e)
{
    switch (e->kind) {
    case VD_TRIANGLE:
        return e->u.tri.textured ? sizeof e->u.tri : offsetof(struct vdraw_tri, tmu);
    case VD_FASTFILL: return sizeof e->u.fill;
    case VD_LFB_PIXEL:
        return e->u.lfb.pipeline ? sizeof e->u.lfb : offsetof(struct vdraw_lfb, in);
    case VD_TEX_WRITE: return sizeof e->u.tex;
    case VD_SWAP: return sizeof e->u.swap;
    case VD_CLUT: return sizeof e->u.clut;
    case VD_FRAME: return sizeof e->u.frame;
    case VD_RESEED: return sizeof e->u.reseed;
    default: return 0;
    }
}

static int reseed_has_bulk(const struct vdraw_reseed *rs)
{
    return rs->scale && rs->fb && rs->tex && rs->tex_known;
}

static size_t align_up(size_t v, size_t a)
{
    return (v + a - 1) / a * a;
}

static struct vdraw_batch *batch_get(void)
{
    struct vdraw_batch *b;
    pthread_mutex_lock(&qlock);
    b = freelist;
    if (b) {
        freelist = b->next;
        nfree--;
    }
    pthread_mutex_unlock(&qlock);
    if (!b) {
        b = calloc(1, sizeof *b);
        if (!b)
            return NULL;
    }
    b->frame = VDRAW_NO_FRAME;
    b->n = 0;
    b->bytes = 0;
    b->next = NULL;
    return b;
}

void vdraw_batch_free(struct vdraw_batch *b)
{
    if (!b)
        return;
    pthread_mutex_lock(&qlock);
    if (nfree < FREE_MAX) {
        b->next = freelist;
        freelist = b;
        nfree++;
        b = NULL;
    }
    pthread_mutex_unlock(&qlock);
    if (b) {
        free(b->data);
        free(b);
    }
}

/* Room for need more bytes in b: 0, or -1 with no memory. */
static int reserve(struct vdraw_batch *b, size_t need)
{
    size_t cap;
    unsigned char *p;
    if (b->bytes + need <= b->cap)
        return 0;
    cap = b->cap ? b->cap : 64 * 1024;
    while (cap < b->bytes + need)
        cap *= 2;
    p = realloc(b->data, cap);
    if (!p)
        return -1;
    b->data = p;
    b->cap = cap;
    return 0;
}

static void put_reseed_bulk(struct vdraw_batch *b, const struct vdraw_reseed *rs)
{
    size_t at = align_up(b->bytes, BULK_ALIGN);
    memcpy(b->data + at, rs->fb, FB_BYTES);
    memcpy(b->data + at + FB_BYTES, rs->tex, TMU_TEX_BYTES);
    memcpy(b->data + at + FB_BYTES + TMU_TEX_BYTES, rs->tex_known, KNOWN_BYTES);
    b->bytes = at + FB_BYTES + TMU_TEX_BYTES + KNOWN_BYTES;
}

void vdraw_batch_sink(const struct vdraw_event *e, void *arg)
{
    size_t size = payload_size(e);
    uint16_t hdr[2] = {(uint16_t)e->kind, (uint16_t)size};
    int bulk = e->kind == VD_RESEED && reseed_has_bulk(&e->u.reseed);
    size_t extra = bulk ? BULK_ALIGN + FB_BYTES + TMU_TEX_BYTES + KNOWN_BYTES : 0;
    (void)arg;
    if (!cur && !(cur = batch_get()))
        return; /* no memory: the event is lost to the renderer only, never to the machine */
    if (reserve(cur, HEADER + size + extra) != 0)
        return;
    memcpy(cur->data + cur->bytes, hdr, HEADER);
    memcpy(cur->data + cur->bytes + HEADER, &e->u, size);
    cur->bytes += HEADER + size;
    if (bulk)
        put_reseed_bulk(cur, &e->u.reseed);
    cur->n++;
    if (e->kind == VD_FRAME) {
        cur->frame = e->u.frame.number;
        vdraw_queue_push(cur);
        cur = NULL;
    }
}

void vdraw_batch_flush(void)
{
    if (cur && cur->n) {
        vdraw_queue_push(cur);
        cur = NULL;
    }
}

int vdraw_batch_next(const struct vdraw_batch *b, size_t *pos, struct vdraw_event *e)
{
    uint16_t hdr[2];
    size_t at = *pos;
    if (at + HEADER > b->bytes)
        return 0;
    memcpy(hdr, b->data + at, HEADER);
    e->kind = (enum vdraw_kind)hdr[0];
    memcpy(&e->u, b->data + at + HEADER, hdr[1]);
    at += HEADER + hdr[1];
    if (e->kind == VD_RESEED && reseed_has_bulk(&e->u.reseed)) {
        at = align_up(at, BULK_ALIGN);
        e->u.reseed.fb = (const uint16_t *)(const void *)(b->data + at);
        e->u.reseed.tex = b->data + at + FB_BYTES;
        e->u.reseed.tex_known = b->data + at + FB_BYTES + TMU_TEX_BYTES;
        at += FB_BYTES + TMU_TEX_BYTES + KNOWN_BYTES;
    }
    *pos = at;
    return 1;
}

/* --- the queue --------------------------------------------------------------------------- */

void vdraw_queue_push(struct vdraw_batch *b)
{
    made++;
    made_bytes += b->bytes;
    if (b->bytes > max_bytes) {
        max_bytes = b->bytes;
        max_frame = b->frame;
    }
    b->next = NULL;
    pthread_mutex_lock(&qlock);
    while (pending >= VDRAW_QUEUE_FRAMES)
        pthread_cond_wait(&q_room, &qlock);
    if (qtail)
        qtail->next = b;
    else
        qhead = b;
    qtail = b;
    if (++pending > max_pending)
        max_pending = pending;
    pthread_cond_signal(&q_batch);
    pthread_mutex_unlock(&qlock);
}

static struct vdraw_batch *pop_locked(void)
{
    struct vdraw_batch *b = qhead;
    if (!b)
        return NULL;
    qhead = b->next;
    if (!qhead)
        qtail = NULL;
    b->next = NULL;
    pending--;
    pthread_cond_signal(&q_room);
    return b;
}

struct vdraw_batch *vdraw_queue_pop(void)
{
    struct vdraw_batch *b;
    pthread_mutex_lock(&qlock);
    b = pop_locked();
    pthread_mutex_unlock(&qlock);
    return b;
}

size_t vdraw_queue_max_pending(void)
{
    size_t m;
    pthread_mutex_lock(&qlock);
    m = max_pending;
    pthread_mutex_unlock(&qlock);
    return m;
}

/* --- the render thread ------------------------------------------------------------------- */

static pthread_t render_thread;
static int running, stopping;
static vdraw_consume_fn consume;
static void *consume_arg;

void vdraw_queue_wait_empty(void)
{
    pthread_mutex_lock(&qlock);
    while (running && (qhead || busy))
        pthread_cond_wait(&q_idle, &qlock);
    pthread_mutex_unlock(&qlock);
}

static void *render_main(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&qlock);
    for (;;) {
        struct vdraw_batch *b;
        while (!qhead && !stopping)
            pthread_cond_wait(&q_batch, &qlock);
        b = pop_locked();
        if (!b)
            break; /* stopping, and every batch consumed */
        busy = 1;
        pthread_mutex_unlock(&qlock);
        consume(b, consume_arg);
        vdraw_batch_free(b);
        pthread_mutex_lock(&qlock);
        busy = 0;
        consumed++;
        pthread_cond_broadcast(&q_idle);
    }
    pthread_mutex_unlock(&qlock);
    return NULL;
}

int vdraw_consumer_start(vdraw_consume_fn fn, void *arg)
{
    if (running)
        return 0;
    consume = fn;
    consume_arg = arg;
    stopping = 0;
    if (pthread_create(&render_thread, NULL, render_main, NULL) != 0)
        return -1;
    running = 1;
    return 0;
}

void vdraw_consumer_stop(void)
{
    if (!running)
        return;
    vdraw_batch_flush();
    pthread_mutex_lock(&qlock);
    stopping = 1;
    pthread_cond_signal(&q_batch);
    pthread_mutex_unlock(&qlock);
    pthread_join(render_thread, NULL);
    running = 0;
}

int vdraw_consumer_running(void)
{
    return running;
}

void vdraw_batch_line(char *buf, size_t n)
{
    uint64_t done;
    pthread_mutex_lock(&qlock);
    done = consumed;
    pthread_mutex_unlock(&qlock);
    if (!made) {
        if (n)
            buf[0] = '\0';
        return;
    }
    snprintf(buf, n,
             "carnevil: vdraw: %" PRIu64 " batches, %" PRIu64 " consumed, %" PRIu64
             " bytes a batch on average, at most %zu (frame %" PRIu32 "), at most %zu pending",
             made, done, made_bytes / made, max_bytes, max_frame, vdraw_queue_max_pending());
}
