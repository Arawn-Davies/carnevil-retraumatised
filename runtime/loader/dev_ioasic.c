/* dev_ioasic.c: the IOASIC's registers, `ioasic:` (descriptor 4 at the hand-off).
 *
 * docs/analysis/loader-services.md section 3 (`ioasic:`): plain register accessors; a read
 * stores register & 0xFFFF through arg, a write takes arg & 0xFFFF. The input ports start
 * at the measured no-input values and ioasic_set_inputs replaces them; INTCTL is machine_t's
 * word (the dispatcher clears and sets its bit 14 around every exception), and a write of it
 * re-derives the IP3 level; INTSTAT and the sound-board commands come from the sound board's
 * model (runtime/hw/dcs.c). Section 2: only init and ioctl, so open, close, read and
 * write are the shared return-0 routine.
 */
#include <stdatomic.h>
#include <stdio.h>

#include "../hw/hw.h"
#include "loader.h"
#include "machine.h"

/* The INTCTL bits the game's writes set (see 0x690F below). */
#define INTCTL_MEASURED 0x4009u

/* PORT0 to PORT3 with no input, as the game read them in MAME (measured: loader-services.md
 * section 3, `ioasic:`, "With no input"). */
#define PORT0_IDLE 0xBDFEu
#define PORT1_IDLE 0xFFFFu
#define PORT2_IDLE 0xFFFFu
#define PORT3_IDLE 0xFFFFu

static uint16_t ports[4]; /* PORT0 to PORT3 */

/* SPIKE (out-of-milestone): a live PORT1 override the UI/window thread sets for on-demand coin
 * and Start keypresses. PORT1 is active-low; the bits set here are forced CLEAR (pressed) on the
 * machine thread's read, AND'd under the measured/injected base. The UI thread writes a pending
 * atomic word; the machine thread copies it to the live mask the ioctl below uses once per frame
 * at the retrace (ioasic_port1_latch), so a press lands at the same point of the run every time,
 * which an input recording needs to replay exactly (ioasic_port1_set_live). ports[] and the live
 * mask stay machine-thread-only. */
static _Atomic uint16_t port1_pending_clear;
static uint16_t port1_live_clear;

void ioasic_live_clear_port1(uint16_t mask)
{
    atomic_store_explicit(&port1_pending_clear, mask, memory_order_relaxed);
}

uint16_t ioasic_port1_latch(void)
{
    port1_live_clear = atomic_load_explicit(&port1_pending_clear, memory_order_relaxed);
    return port1_live_clear;
}

void ioasic_port1_set_live(uint16_t mask)
{
    port1_live_clear = mask;
}

void ioasic_set_inputs(const uint16_t p[4])
{
    for (int i = 0; i < 4; i++)
        ports[i] = p[i];
}

void ld_ioasic_reset(void)
{
    ports[0] = PORT0_IDLE;
    ports[1] = PORT1_IDLE;
    ports[2] = PORT2_IDLE;
    ports[3] = PORT3_IDLE;
}

/* ioctl: section 3, `ioasic:` */
static int ioasic_ioctl(int fd, uint32_t cmd, uint32_t arg)
{
    switch (cmd) {
    case 0x6901: { /* PORT1 (bus word 4, player inputs): apply the UI live coin/Start override */
        uint16_t v = ports[1] & (uint16_t)~port1_live_clear;
        ld_put32(arg, v);
        return 0;
    }
    case 0x6900: /* PORT0 (bus word 3, DIP switches) */
    case 0x6902: /* PORT2 (bus word 2) */
    case 0x6903: /* PORT3 (bus word 1) */
        ld_put32(arg, ports[cmd - 0x6900]);
        return 0;
    case 0x6905: /* COIN register write: a coin counter pulse (section 3, measured), logged */
        fprintf(stderr, "carnevil: ioasic: ioctl 0x6905 (COIN register write) 0x%X, ra "
                "0x%08X\n", (unsigned)(arg & 0xFFFFu), (unsigned)ld.c->r[31]);
        return 0;
    case 0x6906: /* SOUNDCTL write */
    case 0x6907: /* SOUNDCTL read */
    case 0x6908: /* SOUNDOUT write */
    case 0x6909: /* SOUNDSTAT read */
    case 0x690A: /* SOUNDIN read */
    case 0x6911: { /* SOUNDIN write, the acknowledgement */
        /* the sound board's model gives a read's word to store, or the reason it refuses the
         * request, which stops here with the call (hw.h, dcs_ioctl) */
        uint32_t value = 0;
        const char *why = NULL;
        int done = dcs_ioctl(ld.c, cmd, arg, &value, &why);
        if (done < 0)
            ld_stop("%s", why);
        if (done > 0)
            ld_put32(arg, value);
        return 0;
    }
    case 0x690E: /* INTSTAT read */
        ld_put32(arg, dcs_intstat(ld.c) & 0xFFFFu);
        return 0;
    case 0x690F: /* INTCTL write: its enables decide the IP3 level (dcs.c) */
        /* the game wrote 0x4000 6 times, 0x4008 once and 0x4009 once (measured,
         * dcs-trace.txt): bits 14, 3 and 0. Another enable could make an INTSTAT bit the model
         * holds steady (0x0080 is always set) a permanent IP3, which the board never showed.
         * Bit 14 is among them; the dispatcher's own sets of it do not come through here. */
        if ((arg & 0xFFFFu) & ~INTCTL_MEASURED)
            ld_stop("INTCTL write 0x%04X enables bits the game was never seen to (it wrote "
                    "0x4000, 0x4008 and 0x4009)", (unsigned)(arg & 0xFFFFu));
        machine.intctl = arg & 0xFFFFu;
        dcs_irq_update(ld.c);
        return 0;
    case 0x6910: /* INTCTL read */
        ld_put32(arg, machine.intctl & 0xFFFFu);
        return 0;
    default: /* 0x6904 (COIN read), 0x690B to 0x690D (the PIC registers): not issued */
        ld_bad_ioctl(fd, cmd, arg);
    }
}

const struct ldev ld_ioasic = {"ioasic:", ld_ret0_open, ld_ret0_close, ld_ret0_rw, ld_ret0_rw,
                               ioasic_ioctl};
