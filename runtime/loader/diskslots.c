#include <stdio.h>
#include <stdlib.h>
/* diskslots.c: the disk slots that are not about files: 0x118 select partition, 0x128 the
 * partition table, 0x158 raw sector read, 0x1D8 the completion callback and 0x220 the
 * process hooks.
 *
 * docs/analysis/loader-services.md section 1 (each slot), section 4 ("Transfer mechanism",
 * "The movie player", "Stand-in recommendation for the disk"), section 8, and open questions
 * 5 and 6 (measured). Transfers complete synchronously from the image (runtime/disk/disk.h);
 * the completion callback or the wake hook, which on the board run at interrupt level from
 * the IDE completion path, are called before the slot returns, with the argument in a0 and
 * ra = LD_DISK_CALLBACK_RA, on the caller's stack, at the exception level (Status EXL set, so
 * nothing is delivered inside them; measured: disk-hooks.txt, Status 0x30015C03 in every
 * callback and wake call), and with the registers the dispatcher saves (every GPR but k0, HI,
 * LO, Status, the FPRs, FCSR) put back afterwards by the dispatcher's own restore
 * (exc_hook_call, machine.h; final review M9). Open question 5 measured that completing early
 * is harmless provided the slot never calls wait(), which 0x158 never does; 0x1D8 and 0x220
 * never wait either. A FILE read's cache fills are the exception: with the process hook
 * installed the reading task sleeps in the game's scheduler for the IDE time (wait(), then
 * wake(cookie) from the IP4 completion service), as on the board, so the game's other tasks --
 * the movie player above all -- keep running through a load (ld_disk_wait_transfer below). The selected partition (0x118) is kept but changes nothing yet: the file
 * system reads partition 1, the only one the game selects.
 *
 * The partition table copy lives at LD_PART_TABLE, 0x800B7160: the address the board's
 * loader hands out (section 1, slot 0x128), in the loader's BSS. It is free because the
 * loader code that used it (these slots and the IDE driver) is replaced here, and no other
 * stand-in uses 0x800B7160 to 0x800B735F (the argument block is at 0x800B6E30, the exception
 * frame at 0x80014328, the exception stack below 0x800C1400); keeping the board's address
 * keeps the pointer the game stores equal to MAME's.
 */
#include "../disk/disk.h"
#include "le.h"
#include "loader.h"
#include "machine.h"
#include "recomp.h"

/* the loader's partition numbering (section 1, slot 0x118): 1 is selected at the hand-off */
#define PARTITION_AT_HANDOFF 1u

static struct {
    uint32_t partition;          /* 0x118's n: 0 the whole disk, 1 the disk's first */
    uint32_t callback;           /* 0x1D8's cb, 0 for none */
    uint32_t proc, wait, wake;   /* 0x220's arguments */
} dk;

/* Transfers in flight on the IDE for a waiting process (loader-services.md section 4): each
 * completes at `due` (virtual time) and the IP4 service then calls wake(cookie). */
#define IDE_PENDING 16
static struct { uint64_t due; uint32_t cookie; } ide[IDE_PENDING];
static int ide_n;

static void ide_service(uint8_t *ram, cpu_t *c);

void ld_disk_reset(void)
{
    dk.partition = PARTITION_AT_HANDOFF;
    dk.callback = dk.proc = dk.wait = dk.wake = 0;
    ide_n = 0;
    irq_set_ide_service(ide_service);
}

/* The header as slot 0x128 hands it out, and its partition count; no image stops. */
static const uint8_t *header(uint32_t *count)
{
    const uint8_t *h = img_header();
    if (!h)
        ld_stop("no disk image is open");
    *count = le32(h + 4);
    return h;
}

/* fn(arg) as the IDE completion path calls it from its interrupt: exc_hook_call (machine.h),
 * at the exception level and with the dispatcher's registers put back by its restore. */
static void call_hook(cpu_t *c, uint32_t fn, uint32_t arg)
{
    exc_hook_call(ld.ram, c, fn, arg, LD_DISK_CALLBACK_RA);
}

/* 0x118 select partition(n): section 8; n above the table's count word returns 2 */
void ld_slot_disk_select(cpu_t *c)
{
    uint32_t count, n = c->r[4];
    header(&count);
    if (n > count) {
        c->r[2] = 2;
        return;
    }
    dk.partition = n;
    c->r[2] = 0;
}

/* 0x128 partition table(): section 8; the magic, the count and the count + 1 entries of 12
 * bytes from + 8 (entry 0, the whole disk, has the total sector count at + 0xC) */
void ld_slot_disk_table(cpu_t *c)
{
    uint32_t count;
    const uint8_t *h = header(&count);
    uint32_t size = 8 + 12 * (count + 1);
    if (size > IMG_SECTOR)
        ld_stop("the disk header's partition count %u does not fit its sector",
                (unsigned)count);
    for (uint32_t i = 0; i < size; i++)
        mem_w8(ld.ram, c, LD_PART_TABLE + i, h[i]);
    c->r[2] = LD_PART_TABLE;
}

/* 0x158 disk_read_sectors(lba, buf, count): section 8 */
void ld_slot_disk_read(cpu_t *c)
{
    uint32_t lba = c->r[4], buf = c->r[5], count = c->r[6], total, parts;
    uint8_t sector[IMG_SECTOR];
    int failed = 0;
    header(&parts);
    total = img_sectors();
    if ((int32_t)count <= 0)
        ld_stop("count %d: the game reads 1 or more sectors; what the loader does with this "
                "is not documented", (int)(int32_t)count);
    /* out of range, as the loader tests it: lba or lba + count at or beyond the drive size;
     * no transfer, the callback (if any) gets the count */
    if (lba >= total || (uint64_t)lba + count >= total) {
        if (dk.callback)
            call_hook(c, dk.callback, count);
        c->r[2] = count;
        return;
    }
    if ((uint64_t)buf + (uint64_t)count * IMG_SECTOR > 0x100000000ull)
        ld_stop("the buffer 0x%08X of %u sectors wraps the address space", (unsigned)buf,
                (unsigned)count);
    for (uint32_t i = 0; i < count && !failed; i++) {
        uint32_t at = buf + (uint32_t)((uint64_t)i * IMG_SECTOR);
        if (img_read(lba + i, sector, 1) != 0) {
            failed = 1;
            break;
        }
        for (uint32_t j = 0; j < IMG_SECTOR; j++)
            mem_w8(ld.ram, c, at + j, sector[j]);
    }
    if (dk.callback) {
        call_hook(c, dk.callback, failed ? 1 : 0);
        c->r[2] = 0;
        return;
    }
    if (failed)
        ld_stop("host read error at sector %u..%u with no completion callback: what the "
                "loader returns then (after its retries) is not documented", (unsigned)lba,
                (unsigned)(lba + count - 1));
    if (dk.proc) {
        uint32_t cookie = mem_r32(ld.ram, c, dk.proc);
        if (cookie) {
            if (!dk.wake)
                ld_stop("a disk process hook with cookie 0x%08X but no wake routine",
                        (unsigned)cookie);
            call_hook(c, dk.wake, cookie);
            c->r[2] = 0;
            return;
        }
    }
    c->r[2] = count;
}

/* 0x1D8 disk_set_callback(cb): section 8, store; the queue is always empty, so no wait; no
 * return value */
void ld_slot_disk_callback(cpu_t *c)
{
    dk.callback = c->r[4];
}

/* 0x220 install_disk_info(proc, wait, wake): section 8, store the three words; never wait;
 * no return value */
void ld_slot_disk_info(cpu_t *c)
{
    dk.proc = c->r[4];
    dk.wait = c->r[5];
    dk.wake = c->r[6];
}

/* --- a process sleeping on a file read's IDE transfers ----------------------------------- */

/* The IDE completes: raise IP4; the dispatcher's default IP4 work runs ide_service. */
static void ide_complete(void *arg)
{
    (void)arg;
    irq_raise(4);
}

/* The loader's completion service 0x80012158, from the default IP4 work at the exception
 * level: every transfer now due completes with wake(cookie) (section 8: the wake hook, as the
 * process hook takes the completion instead of the slot-0x1D8 callback); the line drops once
 * none is due, and rises again from the next one's event. */
static void ide_service(uint8_t *ram, cpu_t *c)
{
    uint64_t now = vclock_now(c);
    int i = 0;
    while (i < ide_n) {
        if (ide[i].due <= now) {
            uint32_t cookie = ide[i].cookie;
            ide[i] = ide[--ide_n];
            if (getenv("CARNEVIL_SOUND_LOG"))
                fprintf(stderr, "SNDLOG t=%.3f diskwake cookie=0x%08X pending=%d\n",
                        (double)now / 1e9, (unsigned)cookie, ide_n);
            /* already at the exception level, inside the dispatcher's default work, which
             * puts the registers back afterwards: called as the dispatcher calls a handler */
            c->r[4] = cookie;
            exc_call(ram, c, dk.wake);
        } else {
            i++;
        }
    }
    irq_clear(4);
}

/* ld_disk_wait_transfer (loader.h): a file read whose cache fills take ns of IDE time. With
 * the process hook installed and a non-zero cookie, and not inside an exception, the loader
 * queues the transfer, sets IM4 and IE (the transfer start, 0x80012518), and calls the game's
 * wait(): the reading process sleeps in the game's scheduler while the other tasks run, until
 * the IDE interrupt's wake(cookie) (section 4, "Transfer mechanism"; read, 0x80011DE4). The
 * data is already in the caller's buffer, which the game cannot see before the call returns.
 * Returns 1 when it waited (the time passed in the scheduler), 0 when the caller spins
 * instead (the caller charges the time). */
int ld_disk_wait_transfer(cpu_t *c, uint64_t ns)
{
    uint32_t cookie, saved[32], hi, lo;
    if (!ns || !dk.proc || !dk.wait || !dk.wake || (machine.status & ST_EXL) ||
        ide_n == IDE_PENDING)
        return 0;
    cookie = mem_r32(ld.ram, c, dk.proc);
    if (!cookie)
        return 0;
    ide[ide_n].due = vclock_now(c) + ns;
    ide[ide_n].cookie = cookie;
    vclock_at(ide[ide_n].due, ide_complete, NULL);
    ide_n++;
    if (getenv("CARNEVIL_SOUND_LOG"))
        fprintf(stderr, "SNDLOG t=%.3f disksleep cookie=0x%08X ide_ms=%.1f pending=%d\n",
                (double)vclock_now(c) / 1e9, (unsigned)cookie, (double)ns / 1e6, ide_n);
    machine.status |= 0x1000u | ST_IE; /* IM4 and IE, as the transfer start sets them */
    /* wait() is a call from the loader: the slot's own registers (v0 the read's result, the
     * game's callee-saved set) are put back after it, as the loader's frame keeps them */
    for (int r = 0; r < 32; r++)
        saved[r] = c->r[r];
    hi = c->hi;
    lo = c->lo;
    c->r[31] = LD_DISK_WAIT_RA;
    rt_call(ld.ram, c, dk.wait);
    for (int r = 0; r < 32; r++)
        c->r[r] = saved[r];
    c->hi = hi;
    c->lo = lo;
    return 1;
}
