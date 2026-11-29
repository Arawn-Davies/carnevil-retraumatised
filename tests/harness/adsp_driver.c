/* adsp_driver.c: drive the ADSP-2115 core (runtime/hw/adsp2115.c) for tests/test_adsp.py. It
 * links only adsp2115.c (no runtime), backs the Harvard bus with flat external arrays, records
 * every bus access, and runs the commands on stdin. All numbers are hexadecimal.
 *
 *   set <which> <val>    adsp2115_set_reg(which, val)      (which is an ADSP_* enum index)
 *   greg <which>         prints "reg <which> <val>"        (adsp2115_reg)
 *   wpm <addr> <val>     adsp2115_write_pm (internal 0x000-0x3ff, else the bus)
 *   wdm <addr> <val>     adsp2115_write_dm (internal 0x3800-0x3fff, else the bus)
 *   rpm <addr>           prints "pm <addr> <val>"          (adsp2115_read_pm)
 *   rdm <addr>           prints "dm <addr> <val>"          (adsp2115_read_dm)
 *   buspm <addr> <val>   preload the EXTERNAL program backing array (no record)
 *   busdm <addr> <val>   preload the EXTERNAL data backing array (no record)
 *   run <n>              adsp2115_run(n); prints "ran <count>"
 *   irq <line> <state>   adsp2115_set_irq(line, state)
 *   pulseirq <line>      adsp2115_pulse_irq(line): one-shot edge latch (the reg-timer's IRQ1 pulse)
 *   armreg <period>      adsp2115_arm_reg_timer(period): arm (period!=0) / disarm (0) the SPORT timer
 *   regfires             prints "regfires <n>": times the reg-timer callback has fired
 *   ibase <ireg>         prints "ibase <val>": adsp2115_ibase(ireg), the DAG circular-buffer base
 *   tfires               prints "tfires <n>": times the timer-fired callback has run
 *   txwords              prints "tx <i> <port> <val>" per recorded SPORT TX register write, then "txend"
 *   bootbyte <off> <val> set one byte of the staging boot page (off masked to 0x000-0xfff)
 *   bootload             adsp2115_load_boot_data(staging page)
 *   bench <n>            M5 Task 4 real-time budget: run n instructions of each representative loop
 *                        (idle poll, MAC-heavy decode) from a fresh core, in 4096-cycle quanta, and
 *                        print "bench <name> <instrs> <ns>" per loop (wall clock, monotonic)
 *   reset                adsp2115_reset onto the bus (also clears the timer/SPORT records)
 *   bw                   prints "bw <space> <addr> <val>" per recorded bus WRITE, then "bwend"
 *                        (space 0 = PM, 1 = DM)
 *   state                prints "state <hex>": the register file, then the internal data RAM,
 *                        then the recorded bus writes, as a byte blob for the determinism hash
 *
 * Commands run in order; the driver exits 0 at end of input.
 */
#define _POSIX_C_SOURCE 199309L
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "adsp2115.h"

#define EXT_WORDS 0x4000

struct record { uint8_t space; uint16_t addr; uint32_t val; };

static uint32_t ext_pm[EXT_WORDS];
static uint16_t ext_dm[EXT_WORDS];

static struct record *writes;
static size_t writes_n, writes_cap;
static struct record *reads;
static size_t reads_n, reads_cap;

static void push(struct record **arr, size_t *n, size_t *cap, uint8_t sp, uint16_t addr, uint32_t val)
{
	if (*n == *cap) {
		*cap = *cap ? *cap * 2 : 64;
		*arr = realloc(*arr, *cap * sizeof **arr);
		if (!*arr) { fprintf(stderr, "out of memory\n"); exit(1); }
	}
	(*arr)[*n].space = sp;
	(*arr)[*n].addr = addr;
	(*arr)[*n].val = val;
	(*n)++;
}

static uint32_t bus_pm_read(void *ctx, uint16_t addr)
{
	(void)ctx;
	uint32_t v = ext_pm[addr & (EXT_WORDS - 1)] & 0xffffff;
	push(&reads, &reads_n, &reads_cap, 0, addr, v);
	return v;
}
static void bus_pm_write(void *ctx, uint16_t addr, uint32_t data24)
{
	(void)ctx;
	ext_pm[addr & (EXT_WORDS - 1)] = data24 & 0xffffff;
	push(&writes, &writes_n, &writes_cap, 0, addr, data24 & 0xffffff);
}
static uint16_t bus_dm_read(void *ctx, uint16_t addr)
{
	(void)ctx;
	uint16_t v = ext_dm[addr & (EXT_WORDS - 1)];
	push(&reads, &reads_n, &reads_cap, 1, addr, v);
	return v;
}
static void bus_dm_write(void *ctx, uint16_t addr, uint16_t data16)
{
	(void)ctx;
	ext_dm[addr & (EXT_WORDS - 1)] = data16;
	push(&writes, &writes_n, &writes_cap, 1, addr, data16);
}

static struct adsp_bus bus = {
	bus_pm_read, bus_pm_write, bus_dm_read, bus_dm_write, NULL
};

// --- board callbacks the core invokes: count timer fires + reg-timer fires, log each SPORT TX -----
static unsigned g_timer_fires;
static unsigned g_reg_fires;

struct txword { int port; uint32_t data; };
static struct txword g_tx[0x1000];
static size_t g_tx_n;

static uint8_t g_bootpage[0x1000];

static void on_timer_fired(void *ctx)
{
	(void)ctx;
	g_timer_fires++;
}
static void on_sport_tx(void *ctx, int port, uint32_t data)
{
	(void)ctx;
	if (g_tx_n < sizeof g_tx / sizeof g_tx[0]) {
		g_tx[g_tx_n].port = port;
		g_tx[g_tx_n].data = data;
		g_tx_n++;
	}
}
static void on_reg_timer(void *ctx)
{
	(void)ctx;
	g_reg_fires++;
}

// Register all three board callbacks on `a`; adsp2115_reset's memset clears them, so this runs
// after each reset (as the real board's dcs_mem_reset re-registers its callbacks).
static void register_callbacks(adsp2115_t *a)
{
	adsp2115_set_timer_fired(a, on_timer_fired, NULL);
	adsp2115_set_sport_tx(a, on_sport_tx, NULL);
	adsp2115_set_reg_timer_fired(a, on_reg_timer, NULL);
}

static void put_le(const uint8_t *p, size_t n)
{
	for (size_t i = 0; i < n; i++)
		printf("%02x", p[i]);
}
static void put_u32(uint32_t v)
{
	uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
	put_le(b, 4);
}
static void put_u16(uint16_t v)
{
	uint8_t b[2] = { (uint8_t)v, (uint8_t)(v >> 8) };
	put_le(b, 2);
}

// --- bench: the two extremes of what OSYS/the banks run, hand-assembled (field layout as in
// tests/test_adsp.py): an idle poll loop and a MAC-heavy decode loop. Each is a tight JUMP-back loop
// in internal PM, so the measure is pure interpreter cost with no bus callbacks.
static uint32_t bn_dm_read0(unsigned reg, unsigned addr) { return (0x80u << 16) | ((addr & 0x3fff) << 4) | (reg & 0xf); }
static uint32_t bn_alu_ar(unsigned f, unsigned x, unsigned y) { return (0x11u << 17) | (f << 13) | (y << 11) | (x << 8) | 0xf; }
static uint32_t bn_mac_mr(unsigned f, unsigned x, unsigned y) { return (0x10u << 17) | (f << 13) | (y << 11) | (x << 8) | 0xf; }
static uint32_t bn_shift_imm(unsigned f, unsigned x, unsigned sc) { return (0x0fu << 16) | (f << 11) | (x << 8) | (sc & 0xff); }
static uint32_t bn_pmread(unsigned f, unsigned x, unsigned y, unsigned dst) { return (0x52u << 16) | (f << 13) | (y << 11) | (x << 8) | (dst << 4); }
static uint32_t bn_jump(unsigned addr) { return (0x18u << 16) | ((addr & 0x3fff) << 4) | 0xf; }

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static void bench_loop(adsp2115_t *a, const char *name, const uint32_t *prog, size_t len, uint32_t n)
{
	adsp2115_reset(a, &bus);
	for (size_t i = 0; i < len; i++)
		adsp2115_write_pm(a, (uint16_t)i, prog[i]);
	uint32_t done = 0;
	uint64_t t0 = now_ns();
	while (done < n)
	{
		uint32_t q = n - done < 4096 ? n - done : 4096;
		uint32_t r = adsp2115_run(a, q);
		if (!r) { fprintf(stderr, "bench: core stalled\n"); exit(3); }
		done += r;
	}
	uint64_t t1 = now_ns();
	printf("bench %s %u %llu\n", name, done, (unsigned long long)(t1 - t0));
}

static void bench(adsp2115_t *a, uint32_t n)
{
	// idle poll: read a status word, test it, loop (OSYS waiting on the mailbox)
	const uint32_t idle[] = {
		bn_dm_read0(0x01, 0x3820), bn_alu_ar(0x03, 0, 0), bn_jump(0),
	};
	// decode: MACs interleaved with ALU/shift/pm-read, as the bank decoders' inner loops do
	const uint32_t mac[] = {
		bn_dm_read0(0x01, 0x3820), bn_mac_mr(0x08, 0, 0), bn_alu_ar(0x03, 0, 0), bn_mac_mr(0x08, 1, 1),
		bn_shift_imm(0, 0, 1), bn_mac_mr(0x08, 0, 0), bn_pmread(0x03, 0, 0, 0x1), bn_mac_mr(0x08, 1, 1),
		bn_jump(0),
	};
	bench_loop(a, "idle", idle, sizeof idle / sizeof idle[0], n);
	bench_loop(a, "mac", mac, sizeof mac / sizeof mac[0], n);
}

int main(void)
{
	adsp2115_t *a = calloc(1, sizeof *a);
	if (!a) { fprintf(stderr, "out of memory\n"); return 1; }
	adsp2115_reset(a, &bus);
	register_callbacks(a);

	char line[128];
	while (fgets(line, sizeof line, stdin))
	{
		char cmd[16];
		unsigned long x, y;
		int fields = sscanf(line, "%15s %lx %lx", cmd, &x, &y);
		if (fields < 1)
			continue;

		if (!strcmp(cmd, "set") && fields >= 3) {
			adsp2115_set_reg(a, (int)x, (uint32_t)y);
		} else if (!strcmp(cmd, "greg") && fields >= 2) {
			printf("reg %lx %x\n", x, adsp2115_reg(a, (int)x));
		} else if (!strcmp(cmd, "wpm") && fields >= 3) {
			adsp2115_write_pm(a, (uint16_t)x, (uint32_t)y);
		} else if (!strcmp(cmd, "wdm") && fields >= 3) {
			adsp2115_write_dm(a, (uint16_t)x, (uint16_t)y);
		} else if (!strcmp(cmd, "rpm") && fields >= 2) {
			printf("pm %lx %x\n", x, adsp2115_read_pm(a, (uint16_t)x));
		} else if (!strcmp(cmd, "rdm") && fields >= 2) {
			printf("dm %lx %x\n", x, adsp2115_read_dm(a, (uint16_t)x));
		} else if (!strcmp(cmd, "buspm") && fields >= 3) {
			ext_pm[x & (EXT_WORDS - 1)] = (uint32_t)y & 0xffffff;
		} else if (!strcmp(cmd, "busdm") && fields >= 3) {
			ext_dm[x & (EXT_WORDS - 1)] = (uint16_t)y;
		} else if (!strcmp(cmd, "run") && fields >= 2) {
			printf("ran %x\n", adsp2115_run(a, (uint32_t)x));
		} else if (!strcmp(cmd, "irq") && fields >= 3) {
			adsp2115_set_irq(a, (int)x, (int)y);
		} else if (!strcmp(cmd, "pulseirq") && fields >= 2) {
			adsp2115_pulse_irq(a, (int)x);
		} else if (!strcmp(cmd, "armreg") && fields >= 2) {
			adsp2115_arm_reg_timer(a, (uint32_t)x);
		} else if (!strcmp(cmd, "regfires")) {
			printf("regfires %x\n", g_reg_fires);
		} else if (!strcmp(cmd, "ibase") && fields >= 2) {
			printf("ibase %x\n", adsp2115_ibase(a, (int)x));
		} else if (!strcmp(cmd, "tfires")) {
			printf("tfires %x\n", g_timer_fires);
		} else if (!strcmp(cmd, "txwords")) {
			for (size_t i = 0; i < g_tx_n; i++)
				printf("tx %zx %d %x\n", i, g_tx[i].port, g_tx[i].data);
			printf("txend\n");
		} else if (!strcmp(cmd, "bootbyte") && fields >= 3) {
			g_bootpage[x & 0xfff] = (uint8_t)y;
		} else if (!strcmp(cmd, "bootload")) {
			adsp2115_load_boot_data(a, g_bootpage);
		} else if (!strcmp(cmd, "bench") && fields >= 2) {
			bench(a, (uint32_t)x);
			register_callbacks(a);
		} else if (!strcmp(cmd, "reset")) {
			adsp2115_reset(a, &bus);
			register_callbacks(a);
			writes_n = reads_n = 0;
			g_timer_fires = 0;
			g_reg_fires = 0;
			g_tx_n = 0;
		} else if (!strcmp(cmd, "bw")) {
			for (size_t i = 0; i < writes_n; i++)
				printf("bw %u %x %x\n", writes[i].space, writes[i].addr, writes[i].val);
			printf("bwend\n");
		} else if (!strcmp(cmd, "state")) {
			printf("state ");
			for (int w = 0; w < ADSP_REG_COUNT; w++)
				put_u32(adsp2115_reg(a, w));
			for (uint16_t i = 0; i < ADSP_INTERNAL_DM_WORDS; i++)
				put_u16(adsp2115_read_dm(a, (uint16_t)(ADSP_INTERNAL_DM_BASE + i)));
			for (size_t i = 0; i < writes_n; i++) {
				uint8_t sp = writes[i].space;
				put_le(&sp, 1);
				put_u16(writes[i].addr);
				put_u32(writes[i].val);
			}
			printf("\n");
		} else {
			fprintf(stderr, "bad command: %s", line);
			return 2;
		}
	}

	free(a);
	free(writes);
	free(reads);
	return 0;
}
