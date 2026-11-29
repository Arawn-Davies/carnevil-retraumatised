/* voodoo_video.c: the Voodoo Graphics card's video timing, its vertical retrace (which is
 * also the board's VBLANK interrupt) and its buffer swaps; voodoo.c brings the card up to
 * date and calls in here at each retrace start and swap command.
 *
 * docs/analysis/hardware-usage.md, "The Voodoo model", "Video timing and retrace" and the
 * swap rules there, from MAME's model (MAME 0.276's voodoo.cpp and screen.cpp:
 * recompute_video_timing, screen_device::configure and time_until_pos,
 * adjust_vblank_start_timer, vblank_start, vblank_stop, reg_swapbuffer_w, swap_buffers).
 * Times are the card's, picoseconds since power-on (hw.h, VOODOO_ENTRY_PS). Before the game
 * programs the video timing the screen is MAME's default; once it has, the retrace raises the
 * board's VBLANK interrupt (irq.c, vblank_raise) through a clock event.
 */
#include <string.h>

#include "hw.h"
#include "machine.h"

/* The screen before the game programs the video timing: MAME's seattle.cpp, 57 Hz, 640 x 480
 * all visible, VBLANK at every frame from power-on (measured: the capture's frame counter
 * steps at multiples of 1/57 s since power-on, 296 x 17,543,859.6 ns at 5.1930 s). */
#define AS_PER_S 1000000000000000000ull
#define AS_PER_PS 1000000ull
#define DEFAULT_HZ 57u
#define DEFAULT_HEIGHT 480u
#define DEFAULT_WIDTH 640u
/* the line rates MAME's recompute_video_timing chooses between: standard, medium, VGA */
#define LINE_HZ_STD 15750u
#define LINE_HZ_MED 25000u
#define LINE_HZ_VGA 31500u

static struct {
    /* swaps (MAME's reg_swapbuffer_w, vblank_start, swap_buffers) */
    uint32_t swaps_pending, vblank_count, swap_interval;
    int swap_waiting;
    /* the screen: VBLANK starts at ref + k * frame; its rows, its width in pixels, and the
     * first row after the visible area */
    uint64_t ref_ps, frame_as, frame_ps;
    uint32_t height, width, vis_end;
    /* the visible area the screen shows (MAME's m_width, m_height) and the screen's frame
     * number (MAME's screen counts frames from power-on) */
    uint32_t vis_w, vis_h, frame_number;
    /* the card's retrace, once the video timing is programmed */
    int armed;
    uint64_t retrace_next, retrace_len, irq_next;
} vv;

/* --- video timing and the retrace (MAME's recompute_video_timing, screen_device::configure
 * and time_until_pos, adjust_vblank_start_timer, vblank_start, vblank_stop) --------------- */

static void retrace_event(void *arg)
{
    (void)arg;
    vblank_raise();
    vv.irq_next += vv.frame_ps;
    vclock_at(voodoo_ps_to_ns(vv.irq_next), retrace_event, NULL);
}

/* The next time after `now` the beam reaches the start of row `row`: rows count from the
 * screen's VBLANK start, which is vis_end rows after row 0; a time within half a pixel
 * counts as past. */
static uint64_t until_row(uint64_t now, uint32_t row)
{
    uint64_t scan = vv.frame_ps / vv.height, pixel = vv.frame_ps / ((uint64_t)vv.height * vv.width);
    uint64_t cur = now - vv.ref_ps, target = ((row + vv.height - vv.vis_end) % vv.height) * scan;
    if (target <= cur + pixel / 2)
        target += vv.frame_ps;
    while (target <= cur)
        target += vv.frame_ps;
    return vv.ref_ps + target;
}

int vvid_in_retrace(uint64_t now)
{
    uint64_t last;
    if (!vv.armed || vv.retrace_next < vv.frame_ps || vv.retrace_next <= now)
        return 0;
    last = vv.retrace_next - vv.frame_ps;
    return last <= now && now < last + vv.retrace_len;
}

static uint64_t abs_diff(uint64_t a, uint64_t b)
{
    return a > b ? a - b : b - a;
}

/* reg_video_w: once hSync, vSync, backPorch and videoDimensions are all non-zero (in their
 * register widths), the screen takes vtotal rows at the standard, medium or VGA line rate
 * whose frame is closest to its current one; it keeps the time of its last VBLANK start,
 * unless that is a new frame ago, when VBLANK starts now. The card's retrace runs from row
 * vSync-off to row 0. */
void vvid_timing(cpu_t *c, uint64_t now, uint32_t n, uint32_t value)
{
    uint32_t hs = voodoo_reg(VREG_HSYNC) & 0x3FFFFFFu, vs = voodoo_reg(VREG_VSYNC) & 0xFFFFFFFu;
    uint32_t bp = voodoo_reg(VREG_BACKPORCH) & 0xFFFFFFu;
    uint32_t dim = voodoo_reg(VREG_VIDEODIM) & 0x3FFFFFFu;
    uint32_t vtotal, vbp, vvis, vmax, vsyncoff;
    uint64_t std, med, vga, ds, dm, dv, frame, last;
    if (!hs || !vs || !bp || !dim)
        return;
    if (vvid_in_retrace(now))
        hw_stop(c, VOODOO_PHYS + 4 * n, 4, 1, value, "the video timing reprogrammed during "
                "the vertical retrace: when MAME's model ends that retrace is not modelled");
    vsyncoff = (vs >> 16) & 0xFFFu;
    vtotal = vsyncoff + (vs & 0xFFFu);
    /* every quantity the clock divides or steps by must be non-zero: the frame's rows (and
     * so its period and its row period) and the row's pixels (hSync's fields plus 2, never
     * zero) */
    if (vtotal == 0 || ((hs >> 16) & 0x3FFu) + 1 + (hs & 0xFFu) + 1 == 0)
        hw_stop(c, VOODOO_PHYS + 4 * n, 4, 1, value, "Voodoo video timing with zero total "
                "lines or pixels (hSync 0x%08X, vSync 0x%08X, backPorch 0x%08X, "
                "videoDimensions 0x%08X): MAME's model divides by them", (unsigned)hs,
                (unsigned)vs, (unsigned)bp, (unsigned)dim);
    vbp = (bp >> 16) & 0xFFu;
    vvis = (dim >> 16) & 0x3FFu;
    vmax = vbp + (vvis ? vvis - 1 : 0);
    if (vmax > vtotal - 1)
        vmax = vtotal - 1;
    std = AS_PER_S / LINE_HZ_STD * vtotal;
    med = AS_PER_S / LINE_HZ_MED * vtotal;
    vga = AS_PER_S / LINE_HZ_VGA * vtotal;
    ds = abs_diff(std, vv.frame_as), dm = abs_diff(med, vv.frame_as);
    dv = abs_diff(vga, vv.frame_as);
    frame = ds < dm && ds < dv ? std : dm < dv ? med : vga;
    last = vv.ref_ps + (now - vv.ref_ps) / vv.frame_ps * vv.frame_ps;
    /* MAME's screen counts frames from power-on; the number is seeded from the time at the
     * first programming (before this, the model has no per-frame events), then stepped at each
     * retrace. */
    if (!vv.armed)
        vv.frame_number = (uint32_t)(now / vv.frame_ps);
    vv.frame_as = frame;
    vv.frame_ps = (frame + AS_PER_PS / 2) / AS_PER_PS;
    if (now - last >= vv.frame_ps)
        last = now;
    vv.ref_ps = last;
    vv.height = vtotal;
    vv.width = ((hs >> 16) & 0x3FFu) + 1 + (hs & 0xFFu) + 1;
    vv.vis_end = vmax + 1;
    vv.vis_w = dim & 0x3FFu;         /* videoDimensions xwidth (MAME's hvis) */
    vv.vis_h = vvis;                 /* its yheight (MAME's vvis) */
    vv.retrace_next = until_row(now, vsyncoff);
    vv.retrace_len = until_row(vv.retrace_next, 0) - vv.retrace_next;
    vv.armed = 1;
    vv.irq_next = vv.retrace_next;
    vclock_cancel(retrace_event, NULL);
    vclock_at(voodoo_ps_to_ns(vv.irq_next), retrace_event, NULL);
    vclock_reload(c); /* so the current slice ends at the first retrace */
}

int voodoo_vsync(uint64_t *next_ps, uint64_t *len_ps, uint64_t *period_ps)
{
    if (!vv.armed)
        return 0;
    *next_ps = vv.retrace_next, *len_ps = vv.retrace_len, *period_ps = vv.frame_ps;
    return 1;
}

int vvid_armed(void)
{
    return vv.armed;
}

uint64_t vvid_retrace_next(void)
{
    return vv.retrace_next;
}

/* vblank_start: the next retrace start a frame on, the VBLANK count (at most 250), and
 * whether a waiting swap's interval has now passed */
int vvid_vblank_start(void)
{
    vv.retrace_next += vv.frame_ps;
    vv.frame_number++;
    if (vv.vblank_count < 250)
        vv.vblank_count++;
    return vv.swap_waiting && vv.vblank_count >= vv.swap_interval;
}

int vvid_visible(uint32_t *w, uint32_t *h)
{
    if (!vv.armed)
        return 0;
    *w = vv.vis_w, *h = vv.vis_h;
    return 1;
}

uint32_t vvid_frame_number(void)
{
    return vv.frame_number;
}

/* --- swaps -------------------------------------------------------------------------------- */

void vvid_swap_queued(void)
{
    vv.swaps_pending++;
}

uint32_t vvid_swaps_pending(void)
{
    return vv.swaps_pending;
}

int vvid_swap_waiting(void)
{
    return vv.swap_waiting;
}

uint32_t vvid_swapbuffer(uint32_t value)
{
    vv.swap_waiting = 1;
    vv.swap_interval = (value >> 1) & 0xFFu;
    return vv.swap_interval;
}

void vvid_swap(void)
{
    vfb_swap();
    if (vv.swaps_pending)
        vv.swaps_pending--;
    vv.vblank_count = 0;
    vv.swap_waiting = 0;
}

void vvid_reset(void)
{
    vclock_cancel(retrace_event, NULL);
    memset(&vv, 0, sizeof vv);
    vv.frame_as = AS_PER_S / DEFAULT_HZ;
    vv.frame_ps = (vv.frame_as + AS_PER_PS / 2) / AS_PER_PS;
    vv.height = DEFAULT_HEIGHT;
    vv.width = DEFAULT_WIDTH;
    vv.vis_end = DEFAULT_HEIGHT;
}
