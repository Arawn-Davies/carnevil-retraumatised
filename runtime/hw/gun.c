/* gun.c: the CarnEvil gun's eight byte registers at physical 0x16800000, as the game sees
 * them with no input.
 *
 * docs/analysis/hardware-usage.md: "GAME.EXE" ("CarnEvil gun": byte reads of all eight
 * registers, P1 X low, X high, Y low, Y high at offsets 0x00 to 0x0C and P2 at 0x10 to 0x1C,
 * and writes of offsets 0 and 4) and "Measured values the runtime answers with" (the value
 * every read returned with no input, from mame/m2-facts/inputs.txt; offset 0 written by the
 * `sw` at 0x800D5430, offset 4 by the `sb` at 0x800D50C0). There is no state: the reads
 * return the measured values and the two writes are accepted without effect, since what they
 * do on the board was not measured. Every other offset or size stops.
 *
 * SPIKE (mouse light-gun, exploratory, out-of-milestone -- NOT part of any milestone, no
 * oracle): gun_set_aim() lets the UI thread inject a P1 aim position and trigger/reload. The
 * machine thread reads it in gun_read. The UI (SDL event) thread writes a pending atomic word;
 * the machine thread copies it to the live state, which gun_read uses, once per frame at the
 * retrace (gun_latch, from carnevil.c's frame hook), so the game sees an input change at the same
 * point of its run every time: that is what lets an input recording replay exactly
 * (CARNEVIL_INPUT_RECORD / CARNEVIL_INPUT_REPLAY; a replay sets the live state with gun_set_live).
 * Until an aim is set at least once the reads return the measured no-input values byte for
 * byte, so a headless run (window_none.c never calls gun_set_aim) is unchanged.
 *
 * Register encoding, reverse-engineered from the measured no-input bytes so that aim = centre
 * (0x80,0x80), trigger off reproduces them exactly (MAME seattle.cpp carnevil_gun_r form):
 *   off 0x00  P1 X low  = (x8 << 4) & 0xFF            x8 = 0x80 -> 0x00  (measured 0x00)
 *   off 0x04  P1 X high = ((x8 >> 4) & 0x0F) | 0x40   x8 = 0x80 -> 0x48  (measured 0x48)
 *                         | TRIGGER_MASK when firing  (0x40 is a constant presence/status bit)
 *   off 0x08  P1 Y low  = (y8 << 2) & 0xFF            y8 = 0x80 -> 0x00  (measured 0x00)
 *   off 0x0C  P1 Y high = (y8 >> 6) & 0x03            y8 = 0x80 -> 0x02  (measured 0x02)
 * P2 (0x10-0x1C) is always the no-input value (no second gun is modelled).
 *
 * UNVERIFIED: no aim was ever measured (MAME's facts runs only ever pulled the trigger with the
 * gun at centre), so the full-scale mapping and the exact trigger/off-screen encoding are
 * inferred, not confirmed. TRIGGER_MASK defaults to 0x10 (MAME's FAKE "P1 Trigger" bit, which
 * lands at X-high bit 4); override with CARNEVIL_GUN_TRIGGER_MASK. Off-screen position defaults
 * to (0,0); override with CARNEVIL_GUN_OFFSCREEN.
 */
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#include "hw.h"

/* the no-input values by register (offset / 4), measured */
static const uint8_t NO_INPUT[8] = {0x00, 0x48, 0x00, 0x02, 0x00, 0x48, 0x00, 0x02};

/* Packed injected state (UI thread writes, machine thread reads). Bit layout:
 *   [11:0]  x_full   P1 raw ADC X, 12-bit (0x800 = the no-input centre)
 *   [21:12] y_full   P1 raw ADC Y, 10-bit (0x200 = the no-input centre)
 *   [22]    trigger  1 = firing
 *   [23]    onscreen 1 = aim is on the picture (0 = off-screen / reload)
 *   [24]    active   1 = the UI has injected at least once (else return NO_INPUT) */
#define G_XMASK 0x00000FFFu
#define G_YMASK 0x003FF000u
#define G_TRIGGER (1u << 22)
#define G_ONSCREEN (1u << 23)
#define G_ACTIVE (1u << 24)

static _Atomic uint32_t gun_pending; /* UI thread's latest aim, 0 = never set */
static uint32_t gun_live;            /* machine thread only: what the game reads, 0 = no input */

/* The trigger bit inside the X-high register, read once from the environment, on the thread
 * that first needs it (the UI's first aim, or the machine's first replayed one); a UI-side read
 * is published to the machine thread by the pending store's release. */
static unsigned trig_mask = 0x10u;
static int cfg_read;

static unsigned env_u(const char *name, unsigned dflt);

static void gun_config(void)
{
    if (!cfg_read) {
        trig_mask = env_u("CARNEVIL_GUN_TRIGGER_MASK", 0x10u) & 0xFFu;
        cfg_read = 1;
    }
}

static unsigned env_u(const char *name, unsigned dflt)
{
    const char *s = getenv(name);
    char *end;
    unsigned long v;
    if (!s || !*s)
        return dflt;
    v = strtoul(s, &end, 0);
    return *end ? dflt : (unsigned)v;
}

/* gun_set_aim: the UI thread injects a P1 aim in GAME SCREEN coordinates (screen_x 1..400,
 * screen_y 1..256). These are turned into the raw 12-bit X / 10-bit Y the ADC reports, under the
 * linear calibration carnevil.c injects into the game's calib constants (raw = screen * scale),
 * so the game recovers exactly screen_x/screen_y. onscreen 0 = off-screen (reload); trigger = fire. */
void gun_set_aim(int screen_x, int screen_y, int onscreen, int trigger)
{
    uint32_t v, xf, yf;
    int xraw, yraw;
    gun_config();
    if (screen_x < 1) screen_x = 1; else if (screen_x > 400) screen_x = 400;
    if (screen_y < 1) screen_y = 1; else if (screen_y > 256) screen_y = 256;
    xraw = screen_x * GUN_CAL_SCL_X; /* raw ADC units = screen * scale (matches the injected calib) */
    yraw = screen_y * GUN_CAL_SCL_Y;
    if (xraw > 0xFFF) xraw = 0xFFF;
    if (yraw > 0x3FF) yraw = 0x3FF;
    xf = (uint32_t)xraw & 0xFFFu;
    yf = (uint32_t)yraw & 0x3FFu;
    v = xf | (yf << 12) | G_ACTIVE;
    if (trigger)
        v |= G_TRIGGER;
    if (onscreen)
        v |= G_ONSCREEN;
    /* Release so trig_mask (set once above, before the first store) is published to the machine
     * thread's acquire-load in gun_read: a load that observes G_ACTIVE synchronises-with this. */
    atomic_store_explicit(&gun_pending, v, memory_order_release);
    if (getenv("CARNEVIL_GUN_DEBUG"))
        fprintf(stderr, "carnevil: SPIKE GUN set screen=(%d,%d) raw=(0x%03X,0x%03X) on=%d trig=%d\n",
                screen_x, screen_y, (unsigned)xf, (unsigned)yf, onscreen, trigger ? 1 : 0);
}

/* gun_latch: the machine thread, once per frame, takes the UI's latest aim as what the game reads
 * from now on, and returns it (the packed word, for an input recording). */
uint32_t gun_latch(void)
{
    gun_live = atomic_load_explicit(&gun_pending, memory_order_acquire);
    return gun_live;
}

/* gun_set_live: the machine thread sets what the game reads directly (an input replay). */
void gun_set_live(uint32_t packed)
{
    gun_config();
    gun_live = packed;
}

/* Fill regs[0..7] (P1 X-low,X-high,Y-low,Y-high, P2 x4) from a packed injected state. */
static void encode(uint32_t v, uint8_t regs[8])
{
    unsigned xf = v & G_XMASK, yf = (v & G_YMASK) >> 12; /* raw 12-bit X, 10-bit Y */
    regs[0] = (uint8_t)(xf & 0xFFu);           /* X low 8 bits */
    /* Bit 0x40 of X-high is the on-screen/valid flag: confirmed from the game's own gun poll
     * (fn_800D4F6C latches it to 0x801E70B8; the loop at 0x800D52AC treats flag==0 as "no
     * position"/off-screen = -1). Set it only when the aim is on the picture; an off-screen aim
     * (reload) clears it, so the game reads a genuine off-screen shot, not a corner hit. */
    regs[1] = (uint8_t)(((xf >> 8) & 0x0Fu)    /* X high 4 bits */
                        | ((v & G_ONSCREEN) ? 0x40u : 0u)
                        | ((v & G_TRIGGER) ? trig_mask : 0u));
    regs[2] = (uint8_t)(yf & 0xFFu);           /* Y low 8 bits */
    regs[3] = (uint8_t)((yf >> 8) & 0x03u);    /* Y high 2 bits */
    regs[4] = NO_INPUT[4]; /* P2: no second gun */
    regs[5] = NO_INPUT[5];
    regs[6] = NO_INPUT[6];
    regs[7] = NO_INPUT[7];
}

uint32_t gun_read(cpu_t *c, uint32_t off, int size)
{
    uint32_t v;
    if (size != 1 || (off & 3u))
        hw_stop(c, GUN_PHYS + off, size, 0, 0, "the gun is read with lbu at its eight word "
                "addresses only (hardware-usage.md, \"CarnEvil gun\")");
    v = gun_live;
    if (v & G_ACTIVE) {
        uint8_t regs[8];
        /* Debug: the machine thread logs each time the injected trigger/off-screen state it
         * reads changes, which proves the UI thread's writes crossed to it (CARNEVIL_GUN_DEBUG,
         * cached to keep the hot read path clean). */
        static int mdbg = -1, last = -1;
        if (mdbg < 0)
            mdbg = getenv("CARNEVIL_GUN_DEBUG") ? 1 : 0;
        if (mdbg) {
            int st = (int)((v >> 22) & 0x3u); /* trigger | onscreen */
            if (st != last) {
                last = st;
                fprintf(stderr, "carnevil: SPIKE GUN read(machine): rawX=0x%03X rawY=0x%03X "
                        "trig=%d on=%d\n", (unsigned)(v & G_XMASK),
                        (unsigned)((v & G_YMASK) >> 12),
                        (v & G_TRIGGER) ? 1 : 0, (v & G_ONSCREEN) ? 1 : 0);
            }
        }
        encode(v, regs);
        return regs[off / 4];
    }
    return NO_INPUT[off / 4];
}

void gun_write(cpu_t *c, uint32_t off, int size, uint32_t value)
{
    if (!(off == 0 && size == 4) && !(off == 4 && size == 1))
        hw_stop(c, GUN_PHYS + off, size, 1, value, "the game writes the gun only with sw at "
                "offset 0 and sb at offset 4 (hardware-usage.md, \"CarnEvil gun\")");
}
