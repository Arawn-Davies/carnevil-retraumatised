// license:BSD-3-Clause
// copyright-holders:Aaron Giles
// adapted for carnevil-recomp from src/devices/cpu/adsp2100/adsp2100.cpp
//
// The ADSP-2115 core for the DCS audio board: the datapath, the four DAGs, the Harvard program
// and data spaces, and the opcode decode and loop/PC stacks -- adapted from MAME's ADSP-21xx
// device to plain C over the adsp_bus vtable. The 2115 configuration only; see adsp2115.h for
// what is kept and what is dropped. Interrupts, the timer, the SPORTs and boot are Task 3.
//
// Integer only: there is no float or double anywhere in this file or adsp2115_ops.h (the ADSP
// is a fixed-point DSP), which keeps the run a deterministic pure function of state and memory.

#include "adsp2115.h"

#include <string.h>

// --- small helpers the op bodies need, defined before the include ---------------------------

// sign-extend the low `bits` of v, branchlessly and without UB (no signed shift into the sign)
static inline int32_t sext_bits(uint32_t v, int bits)
{
	uint32_t m = 1u << (bits - 1);
	v &= (m << 1) - 1u;
	return (int32_t)(v ^ m) - (int32_t)m;
}
static inline int32_t sext14(uint32_t v) { return sext_bits(v, 14); }
static inline int32_t sext5(uint32_t v)  { return sext_bits(v, 5); }

// count leading zeros / ones of a 32-bit word, with the std::countl_* value for 0
static inline int adsp_clz32(uint32_t x) { return x ? __builtin_clz(x) : 32; }
static inline int adsp_clo32(uint32_t x) { return adsp_clz32(~x); }

// --- the constant lookup tables (adsp2100.cpp create_tables), shared and built once ---------

static uint16_t s_reverse_table[0x4000];
static uint16_t s_mask_table[0x4000];
static uint8_t  s_condition_table[0x1000];
static int      s_tables_ready = 0;

static void create_tables(void)
{
	if (s_tables_ready)
		return;

	for (int i = 0; i < 0x4000; i++)
	{
		uint16_t data = 0;
		data |= (i >> 13) & 0x0001;
		data |= (i >> 11) & 0x0002;
		data |= (i >> 9)  & 0x0004;
		data |= (i >> 7)  & 0x0008;
		data |= (i >> 5)  & 0x0010;
		data |= (i >> 3)  & 0x0020;
		data |= (i >> 1)  & 0x0040;
		data |= (i << 1)  & 0x0080;
		data |= (i << 3)  & 0x0100;
		data |= (i << 5)  & 0x0200;
		data |= (i << 7)  & 0x0400;
		data |= (i << 9)  & 0x0800;
		data |= (i << 11) & 0x1000;
		data |= (i << 13) & 0x2000;
		s_reverse_table[i] = data;
	}

	for (int i = 0; i < 0x4000; i++)
	{
		if (i > 0x2000)      s_mask_table[i] = 0x0000;
		else if (i > 0x1000) s_mask_table[i] = 0x2000;
		else if (i > 0x0800) s_mask_table[i] = 0x3000;
		else if (i > 0x0400) s_mask_table[i] = 0x3800;
		else if (i > 0x0200) s_mask_table[i] = 0x3c00;
		else if (i > 0x0100) s_mask_table[i] = 0x3e00;
		else if (i > 0x0080) s_mask_table[i] = 0x3f00;
		else if (i > 0x0040) s_mask_table[i] = 0x3f80;
		else if (i > 0x0020) s_mask_table[i] = 0x3fc0;
		else if (i > 0x0010) s_mask_table[i] = 0x3fe0;
		else if (i > 0x0008) s_mask_table[i] = 0x3ff0;
		else if (i > 0x0004) s_mask_table[i] = 0x3ff8;
		else if (i > 0x0002) s_mask_table[i] = 0x3ffc;
		else if (i > 0x0001) s_mask_table[i] = 0x3ffe;
		else                 s_mask_table[i] = 0x3fff;
	}

	for (int i = 0; i < 0x100; i++)
	{
		int az = ((i & ADSP_ZFLAG) != 0);
		int an = ((i & ADSP_NFLAG) != 0);
		int av = ((i & ADSP_VFLAG) != 0);
		int ac = ((i & ADSP_CFLAG) != 0);
		int mv = ((i & ADSP_MVFLAG) != 0);
		int as = ((i & ADSP_SFLAG) != 0);

		s_condition_table[i | 0x000] = az;
		s_condition_table[i | 0x100] = !az;
		s_condition_table[i | 0x200] = !((an ^ av) | az);
		s_condition_table[i | 0x300] = (an ^ av) | az;
		s_condition_table[i | 0x400] = an ^ av;
		s_condition_table[i | 0x500] = !(an ^ av);
		s_condition_table[i | 0x600] = av;
		s_condition_table[i | 0x700] = !av;
		s_condition_table[i | 0x800] = ac;
		s_condition_table[i | 0x900] = !ac;
		s_condition_table[i | 0xa00] = as;
		s_condition_table[i | 0xb00] = !as;
		s_condition_table[i | 0xc00] = mv;
		s_condition_table[i | 0xd00] = !mv;
		s_condition_table[i | 0xe00] = 0;   // code 14 (CE) uses slow_condition, never the table
		s_condition_table[i | 0xf00] = 1;
	}

	s_tables_ready = 1;
}

// forward declaration: the body lives after the ops include, since it calls the stack helpers
// (pc_stack_push / stat_stack_push) defined there. The ops file calls it (check_irqs from
// stat_stack_pop and the IMASK/ICNTL/IFC writes), so it must be visible before it is included.
static void check_irqs(adsp2115_t *a);

// --- Harvard memory accessors: internal vs the bus (adsp2100.cpp program/data_read/write) ---
// PM 0x000-0x3ff and DM 0x3800-0x3fff are internal to the 2115; everything else is external and
// goes through the bus vtable (the SDRC in Task 5, flat arrays in the test driver).

static uint32_t program_read(adsp2115_t *a, uint32_t addr)
{
	addr &= 0x3fff;
	if (addr < ADSP_INTERNAL_PM_WORDS)
		return a->pm[addr] & 0xffffff;
	return a->bus->pm_read(a->bus->ctx, (uint16_t)addr) & 0xffffff;
}

static void program_write(adsp2115_t *a, uint32_t addr, uint32_t data)
{
	addr &= 0x3fff;
	data &= 0xffffff;
	if (addr < ADSP_INTERNAL_PM_WORDS)
		a->pm[addr] = data;
	else
		a->bus->pm_write(a->bus->ctx, (uint16_t)addr, data);
}

static uint16_t data_read(adsp2115_t *a, uint32_t addr)
{
	addr &= 0x3fff;
	if (addr >= ADSP_INTERNAL_DM_BASE)
		return a->dm[addr - ADSP_INTERNAL_DM_BASE];
	return a->bus->dm_read(a->bus->ctx, (uint16_t)addr);
}

#define ADSP_CONTROL_DM_BASE 0x3fe0   // the memory-mapped control registers occupy 0x3fe0-0x3fff

static void data_write(adsp2115_t *a, uint32_t addr, uint16_t data)
{
	addr &= 0x3fff;
	if (addr >= ADSP_INTERNAL_DM_BASE)
	{
		a->dm[addr - ADSP_INTERNAL_DM_BASE] = data;
		// a write to a memory-mapped control register runs the board's adsp_control_w side effects
		// (dcs.cpp): arming the SPORT0 timer, disabling the DAC on autobuffer-off, etc.
		if (addr >= ADSP_CONTROL_DM_BASE && a->control_w)
			a->control_w(a->control_w_ctx, (uint16_t)addr, data);
	}
	else
		a->bus->dm_write(a->bus->ctx, (uint16_t)addr, data);
}

static uint32_t opcode_read(adsp2115_t *a) { return program_read(a, a->pc); }

// the ALU/MAC/shifter op bodies, the stacks, the condition logic, the DAGs and the register
// accessors, included exactly as MAME includes 2100ops.hxx after the accessors above
#include "adsp2115_ops.h"

// --- interrupts: the latch/check/dispatch (adsp2100.cpp generate_irq / check_irqs, 2101 family) --
// The 2115 shares the 2101-family vectors: the service routine for interrupt `indx` (the dispatch
// position, not the line number) is at PM 0x04 + indx*4. IMASK bit (0x20 >> indx) enables it, and
// ICNTL bit 4 (nesting) chooses whether taking it masks only higher-or-equal priority or all.

static int generate_irq(adsp2115_t *a, int which, int indx)
{
	// skip if masked
	if (!(a->imask & ((uint32_t)0x20 >> indx)))
		return 0;

	// clear the latch, push PC and status, vector and stop idling
	a->irq_latch[which] = 0;
	pc_stack_push(a);
	stat_stack_push(a);
	a->pc = (uint32_t)(0x04 + indx * 4);
	a->idle = 0;

	// mask other interrupts based on the nesting bit (ICNTL bit 4)
	if (a->icntl & 0x10) a->imask &= ~((uint32_t)0x3f >> indx);
	else                 a->imask &= ~(uint32_t)0x3f;
	return 1;
}

static void check_irqs(adsp2115_t *a)
{
	uint8_t check;

	// IRQ2: edge (latch) when ICNTL bit 2 set, else level (state)
	check = (a->icntl & 4) ? a->irq_latch[ADSP2115_IRQ2] : a->irq_state[ADSP2115_IRQ2];
	if (check && generate_irq(a, ADSP2115_IRQ2, 0)) return;

	// SPORT0 transmit / receive (always latched)
	check = a->irq_latch[ADSP2115_SPORT0_TX];
	if (check && generate_irq(a, ADSP2115_SPORT0_TX, 1)) return;
	check = a->irq_latch[ADSP2115_SPORT0_RX];
	if (check && generate_irq(a, ADSP2115_SPORT0_RX, 2)) return;

	// IRQ1 / SPORT1 transmit: edge (latch) when ICNTL bit 1 set, else level (state)
	check = (a->icntl & 2) ? a->irq_latch[ADSP2115_IRQ1] : a->irq_state[ADSP2115_IRQ1];
	if (check && generate_irq(a, ADSP2115_IRQ1, 3)) return;

	// IRQ0 / SPORT1 receive: edge (latch) when ICNTL bit 0 set, else level (state)
	check = (a->icntl & 1) ? a->irq_latch[ADSP2115_IRQ0] : a->irq_state[ADSP2115_IRQ0];
	if (check && generate_irq(a, ADSP2115_IRQ0, 4)) return;

	// internal timer (always latched)
	check = a->irq_latch[ADSP2115_TIMER];
	if (check && generate_irq(a, ADSP2115_TIMER, 5)) return;
}

// --- the internal timer: a cycle-stepped TSCALE prescaler driving the TCOUNT down-counter --------
// Adapted from dcs.cpp's cycle-based DCS board timer (update_timer_count / reset_timer), folded into
// the core and stepped once per executed instruction while MSTAT_TIMER is set. The prescaler divides
// by TSCALE+1: every (TSCALE+1) cycles TCOUNT decrements, and on its underflow TCOUNT reloads from
// TPERIOD, the TIMER interrupt latches, and the board's timer_fired callback runs once. The first
// interrupt therefore lands after (TSCALE+1)*(TCOUNT+1) cycles, matching the DCS board's reset_timer.
static void timer_step(adsp2115_t *a)
{
	if (a->timer_prescale != 0)
	{
		a->timer_prescale--;
		return;
	}
	a->timer_prescale = a->dm[ADSP2115_DM_TIMER_SCALE - ADSP_INTERNAL_DM_BASE] & 0xff;

	uint32_t ci = ADSP2115_DM_TIMER_COUNT - ADSP_INTERNAL_DM_BASE;
	if (a->dm[ci] != 0)
	{
		a->dm[ci] = (uint16_t)(a->dm[ci] - 1);
		return;
	}

	// underflow: reload TCOUNT from TPERIOD, latch the interrupt, notify the board
	a->dm[ci] = a->dm[ADSP2115_DM_TIMER_PERIOD - ADSP_INTERNAL_DM_BASE];
	a->irq_latch[ADSP2115_TIMER] = 1;
	if (a->timer_fired)
		a->timer_fired(a->timer_fired_ctx);
}

// --- SPORT "reg" timer: the clocked SPORT1 autobuffer auto-transmit (dcs.cpp's reg_timer) --------
// OSYS arms the autobuffer once (SYSCONTROL bit 0x0800 + S1_AUTOBUF bit 1) and relies on the serial
// clock to auto-stream samples, not on a per-word TX1 write. The board's sound_tx_callback (invoked
// by the TX1 register write) computes the stream period and arms this timer via adsp2115_arm_reg_timer;
// stepped once per executed instruction, on each underflow it reloads and invokes reg_timer_fired --
// the board's dcs_irq, which transmits a half-buffer of samples and pulses IRQ1 on the buffer wrap.
// Independent of the internal timer and MSTAT_TIMER: it runs whenever the core runs and is armed.
// The DCS2 board also owns a second identical clocked timer (the 1 kHz SPORT0 timer), so the step
// is a generic helper over a (period, count, callback) triple.
static void clocked_timer_step(uint32_t period, uint32_t *count, void (*fn)(void *), void *ctx)
{
	if (period == 0)
		return;
	if (*count != 0)
	{
		(*count)--;
		return;
	}
	// underflow: reload the period and notify the board
	*count = period;
	if (fn)
		fn(ctx);
}

// --- the operand and register-group pointer tables (adsp2100.cpp constructor) ---------------

static void setup_pointers(adsp2115_t *a)
{
	a->read0_ptr[0x00] = &a->core.ax0.s;
	a->read0_ptr[0x01] = &a->core.ax1.s;
	a->read0_ptr[0x02] = &a->core.mx0.s;
	a->read0_ptr[0x03] = &a->core.mx1.s;
	a->read0_ptr[0x04] = &a->core.ay0.s;
	a->read0_ptr[0x05] = &a->core.ay1.s;
	a->read0_ptr[0x06] = &a->core.my0.s;
	a->read0_ptr[0x07] = &a->core.my1.s;
	a->read0_ptr[0x08] = &a->core.si.s;
	a->read0_ptr[0x09] = &a->core.se.s;
	a->read0_ptr[0x0a] = &a->core.ar.s;
	a->read0_ptr[0x0b] = &a->core.mr.mrx.mr0.s;
	a->read0_ptr[0x0c] = &a->core.mr.mrx.mr1.s;
	a->read0_ptr[0x0d] = &a->core.mr.mrx.mr2.s;
	a->read0_ptr[0x0e] = &a->core.sr.srx.sr0.s;
	a->read0_ptr[0x0f] = &a->core.sr.srx.sr1.s;

	for (int index = 0; index < 4; index++)
	{
		a->read1_ptr[0x00 + index] = &a->i[0 + index];
		a->read1_ptr[0x04 + index] = (uint32_t *)&a->m[0 + index];
		a->read1_ptr[0x08 + index] = &a->l[0 + index];
		a->read1_ptr[0x0c + index] = &a->l[0 + index];
		a->read2_ptr[0x00 + index] = &a->i[4 + index];
		a->read2_ptr[0x04 + index] = (uint32_t *)&a->m[4 + index];
		a->read2_ptr[0x08 + index] = &a->l[4 + index];
		a->read2_ptr[0x0c + index] = &a->l[4 + index];
	}

	a->alu_xregs[0] = &a->core.ax0;
	a->alu_xregs[1] = &a->core.ax1;
	a->alu_xregs[2] = &a->core.ar;
	a->alu_xregs[3] = &a->core.mr.mrx.mr0;
	a->alu_xregs[4] = &a->core.mr.mrx.mr1;
	a->alu_xregs[5] = &a->core.mr.mrx.mr2;
	a->alu_xregs[6] = &a->core.sr.srx.sr0;
	a->alu_xregs[7] = &a->core.sr.srx.sr1;
	a->alu_yregs[0] = &a->core.ay0;
	a->alu_yregs[1] = &a->core.ay1;
	a->alu_yregs[2] = &a->core.af;
	a->alu_yregs[3] = &a->core.zero;

	a->mac_xregs[0] = &a->core.mx0;
	a->mac_xregs[1] = &a->core.mx1;
	a->mac_xregs[2] = &a->core.ar;
	a->mac_xregs[3] = &a->core.mr.mrx.mr0;
	a->mac_xregs[4] = &a->core.mr.mrx.mr1;
	a->mac_xregs[5] = &a->core.mr.mrx.mr2;
	a->mac_xregs[6] = &a->core.sr.srx.sr0;
	a->mac_xregs[7] = &a->core.sr.srx.sr1;
	a->mac_yregs[0] = &a->core.my0;
	a->mac_yregs[1] = &a->core.my1;
	a->mac_yregs[2] = &a->core.mf;
	a->mac_yregs[3] = &a->core.zero;

	a->shift_xregs[0] = &a->core.si;
	a->shift_xregs[1] = &a->core.si;
	a->shift_xregs[2] = &a->core.ar;
	a->shift_xregs[3] = &a->core.mr.mrx.mr0;
	a->shift_xregs[4] = &a->core.mr.mrx.mr1;
	a->shift_xregs[5] = &a->core.mr.mrx.mr2;
	a->shift_xregs[6] = &a->core.sr.srx.sr0;
	a->shift_xregs[7] = &a->core.sr.srx.sr1;
}

// --- the single-step decode body (adsp2100.cpp execute_run's big switch) ---------------------

static void execute_step(adsp2115_t *a, uint32_t op)
{
	uint32_t temp;

	switch (OPBITS(op, 16, 8))
	{
		case 0x00:
			break;  // NOP
		case 0x01:
			// dst = IO(x) / IO(x) = dst -- ADSP-218x only; NOP on the 2115
			if (ADSP_IS_2181) { /* dropped */ }
			break;
		case 0x02:
			// modify flag out / idle
			if (OPBIT(op, 15))
			{
				a->idle = 1;
			}
			else if (CONDITION(OPBITS(op, 0, 4)))
			{
				if (OPBIT(op, 5)) a->flagout = 0;
				if (OPBIT(op, 4)) a->flagout ^= 1;
				if (ADSP_IS_2101PLUS)
				{
					if (OPBIT(op, 7)) a->fl0 = 0;
					if (OPBIT(op, 6)) a->fl0 ^= 1;
					if (OPBIT(op, 9)) a->fl1 = 0;
					if (OPBIT(op, 8)) a->fl1 ^= 1;
					if (OPBIT(op, 11)) a->fl2 = 0;
					if (OPBIT(op, 10)) a->fl2 ^= 1;
				}
			}
			break;
		case 0x03:
			// call or jump on flag in
			if (OPBIT(op, 1) ? a->flagin : !a->flagin)
			{
				if (OPBIT(op, 0)) pc_stack_push(a);
				a->pc = OPBITS(op, 4, 12) | (OPBITS(op, 2, 2) << 12);
			}
			break;
		case 0x04:
			// stack control
			if (OPBIT(op, 4)) pc_stack_pop_val(a);
			if (OPBIT(op, 3)) loop_stack_pop(a);
			if (OPBIT(op, 2)) cntr_stack_pop(a);
			if (OPBIT(op, 1))
			{
				if (OPBIT(op, 0)) stat_stack_pop(a);
				else stat_stack_push(a);
			}
			break;
		case 0x05:
			// saturate MR
			if (GET_MV)
			{
				if (a->core.mr.mrx.mr2.u & 0x80)
				{
					a->core.mr.mrx.mr2.u = 0xffff; a->core.mr.mrx.mr1.u = 0x8000; a->core.mr.mrx.mr0.u = 0x0000;
				}
				else
				{
					a->core.mr.mrx.mr2.u = 0x0000; a->core.mr.mrx.mr1.u = 0x7fff; a->core.mr.mrx.mr0.u = 0xffff;
				}
			}
			break;
		case 0x06:
			// DIVS
			{
				int xop = OPBITS(op, 8, 3);
				int yop = OPBITS(op, 11, 2);
				xop = ALU_GETXREG_UNSIGNED(xop);
				yop = ALU_GETYREG_UNSIGNED(yop);
				temp = (uint32_t)(xop ^ yop);
				a->astat = (a->astat & ~ADSP_QFLAG) | ((temp >> 10) & ADSP_QFLAG);
				a->core.af.u = (uint16_t)(((uint32_t)yop << 1) | (a->core.ay0.u >> 15));
				a->core.ay0.u = (uint16_t)(((uint32_t)a->core.ay0.u << 1) | (temp >> 15));
			}
			break;
		case 0x07:
			// DIVQ
			{
				int xop = OPBITS(op, 8, 3);
				int res;
				xop = ALU_GETXREG_UNSIGNED(xop);
				if (GET_Q) res = a->core.af.u + xop;
				else       res = a->core.af.u - xop;
				temp = (uint32_t)(res ^ xop);
				a->astat = (a->astat & ~ADSP_QFLAG) | ((temp >> 10) & ADSP_QFLAG);
				a->core.af.u = (uint16_t)(((uint32_t)res << 1) | (a->core.ay0.u >> 15));
				a->core.ay0.u = (uint16_t)(((uint32_t)a->core.ay0.u << 1) | ((~temp >> 15) & 0x0001));
			}
			break;
		case 0x08:
			break;  // reserved
		case 0x09:
			// modify address register
			temp = OPBITS(op, 2, 3);
			modify_address(a, temp, (temp & 4) | (op & 3));
			break;
		case 0x0a:
			// conditional return
			if (CONDITION(OPBITS(op, 0, 4)))
			{
				pc_stack_pop(a);
				if (OPBIT(op, 4)) stat_stack_pop(a);  // RTI
			}
			break;
		case 0x0b:
			// conditional jump (indirect)
			if (CONDITION(OPBITS(op, 0, 4)))
			{
				if (OPBIT(op, 4)) pc_stack_push(a);
				a->pc = a->i[4 + OPBITS(op, 6, 2)] & 0x3fff;
			}
			break;
		case 0x0c:
			// mode control
			if (ADSP_IS_2101PLUS)
			{
				if (OPBIT(op, 3)) a->mstat = OPBIT(op, 2) ? (a->mstat | ADSP_MSTAT_GOMODE) : (a->mstat & ~ADSP_MSTAT_GOMODE);
				if (OPBIT(op, 13)) a->mstat = OPBIT(op, 12) ? (a->mstat | ADSP_MSTAT_INTEGER) : (a->mstat & ~ADSP_MSTAT_INTEGER);
				if (OPBIT(op, 15)) a->mstat = OPBIT(op, 14) ? (a->mstat | ADSP_MSTAT_TIMER) : (a->mstat & ~ADSP_MSTAT_TIMER);
			}
			if (OPBIT(op, 5)) a->mstat = OPBIT(op, 4) ? (a->mstat | ADSP_MSTAT_BANK) : (a->mstat & ~ADSP_MSTAT_BANK);
			if (OPBIT(op, 7)) a->mstat = OPBIT(op, 6) ? (a->mstat | ADSP_MSTAT_REVERSE) : (a->mstat & ~ADSP_MSTAT_REVERSE);
			if (OPBIT(op, 9)) a->mstat = OPBIT(op, 8) ? (a->mstat | ADSP_MSTAT_STICKYV) : (a->mstat & ~ADSP_MSTAT_STICKYV);
			if (OPBIT(op, 11)) a->mstat = OPBIT(op, 10) ? (a->mstat | ADSP_MSTAT_SATURATE) : (a->mstat & ~ADSP_MSTAT_SATURATE);
			update_mstat(a);
			break;
		case 0x0d:
			// internal data move
			switch (OPBITS(op, 8, 4))
			{
				case 0x00: write_reg0(a, OPBITS(op, 4, 4), read_reg0(a, OPBITS(op, 0, 4))); break;
				case 0x01: write_reg0(a, OPBITS(op, 4, 4), read_reg1(a, OPBITS(op, 0, 4))); break;
				case 0x02: write_reg0(a, OPBITS(op, 4, 4), read_reg2(a, OPBITS(op, 0, 4))); break;
				case 0x03: write_reg0(a, OPBITS(op, 4, 4), read_reg3(a, OPBITS(op, 0, 4))); break;
				case 0x04: write_reg1(a, OPBITS(op, 4, 4), read_reg0(a, OPBITS(op, 0, 4))); break;
				case 0x05: write_reg1(a, OPBITS(op, 4, 4), read_reg1(a, OPBITS(op, 0, 4))); break;
				case 0x06: write_reg1(a, OPBITS(op, 4, 4), read_reg2(a, OPBITS(op, 0, 4))); break;
				case 0x07: write_reg1(a, OPBITS(op, 4, 4), read_reg3(a, OPBITS(op, 0, 4))); break;
				case 0x08: write_reg2(a, OPBITS(op, 4, 4), read_reg0(a, OPBITS(op, 0, 4))); break;
				case 0x09: write_reg2(a, OPBITS(op, 4, 4), read_reg1(a, OPBITS(op, 0, 4))); break;
				case 0x0a: write_reg2(a, OPBITS(op, 4, 4), read_reg2(a, OPBITS(op, 0, 4))); break;
				case 0x0b: write_reg2(a, OPBITS(op, 4, 4), read_reg3(a, OPBITS(op, 0, 4))); break;
				case 0x0c: write_reg3(a, OPBITS(op, 4, 4), read_reg0(a, OPBITS(op, 0, 4))); break;
				case 0x0d: write_reg3(a, OPBITS(op, 4, 4), read_reg1(a, OPBITS(op, 0, 4))); break;
				case 0x0e: write_reg3(a, OPBITS(op, 4, 4), read_reg2(a, OPBITS(op, 0, 4))); break;
				case 0x0f: write_reg3(a, OPBITS(op, 4, 4), read_reg3(a, OPBITS(op, 0, 4))); break;
			}
			break;
		case 0x0e:
			// conditional shift
			if (CONDITION(OPBITS(op, 0, 4))) shift_op(a, op);
			break;
		case 0x0f:
			// shift immediate
			shift_op_imm(a, op);
			break;
		case 0x10:
			// shift with internal data register move
			temp = read_reg0(a, OPBITS(op, 0, 4));
			shift_op(a, op);
			write_reg0(a, OPBITS(op, 4, 4), (int32_t)temp);
			break;
		case 0x11:
			// shift with pgm memory read/write
			if (OPBIT(op, 15)) { pgm_write_dag2(a, op, read_reg0(a, OPBITS(op, 4, 4))); shift_op(a, op); }
			else { shift_op(a, op); write_reg0(a, OPBITS(op, 4, 4), (int32_t)pgm_read_dag2(a, op)); }
			break;
		case 0x12:
			// shift with data memory read/write DAG1
			if (OPBIT(op, 15)) { data_write_dag1(a, op, read_reg0(a, OPBITS(op, 4, 4))); shift_op(a, op); }
			else { shift_op(a, op); write_reg0(a, OPBITS(op, 4, 4), (int32_t)data_read_dag1(a, op)); }
			break;
		case 0x13:
			// shift with data memory read/write DAG2
			if (OPBIT(op, 15)) { data_write_dag2(a, op, read_reg0(a, OPBITS(op, 4, 4))); shift_op(a, op); }
			else { shift_op(a, op); write_reg0(a, OPBITS(op, 4, 4), (int32_t)data_read_dag2(a, op)); }
			break;
		case 0x14: case 0x15: case 0x16: case 0x17:
			// do until
			loop_stack_push(a, op & 0x3ffff);
			pc_stack_push(a);
			break;
		case 0x18: case 0x19: case 0x1a: case 0x1b:
			// conditional jump (immediate addr)
			if (CONDITION(OPBITS(op, 0, 4)))
				a->pc = OPBITS(op, 4, 14);
			break;
		case 0x1c: case 0x1d: case 0x1e: case 0x1f:
			// conditional call (immediate addr)
			if (CONDITION(OPBITS(op, 0, 4)))
			{
				pc_stack_push(a);
				a->pc = OPBITS(op, 4, 14);
			}
			break;
		case 0x20: case 0x21:
			// conditional MAC to MR
			if (CONDITION(OPBITS(op, 0, 4)))
			{
				if (ADSP_IS_2181 && (op & 0x0018f0) == 0x000010) mac_op_mr_xop(a, op);
				else mac_op_mr(a, op);
			}
			break;
		case 0x22: case 0x23:
			// conditional ALU to AR
			if (CONDITION(OPBITS(op, 0, 4)))
			{
				if (ADSP_IS_2181 && OPBIT(op, 4)) alu_op_ar_const(a, op);
				else alu_op_ar(a, op);
			}
			break;
		case 0x24: case 0x25:
			// conditional MAC to MF
			if (CONDITION(OPBITS(op, 0, 4)))
			{
				if (ADSP_IS_2181 && (op & 0x0018f0) == 0x000010) mac_op_mf_xop(a, op);
				else mac_op_mf(a, op);
			}
			break;
		case 0x26: case 0x27:
			// conditional ALU to AF
			if (CONDITION(OPBITS(op, 0, 4)))
			{
				if (ADSP_IS_2181 && OPBIT(op, 4)) alu_op_af_const(a, op);
				else alu_op_af(a, op);
			}
			break;
		case 0x28: case 0x29:
			// MAC to MR with internal data register move
			temp = read_reg0(a, OPBITS(op, 0, 4));
			mac_op_mr(a, op);
			write_reg0(a, OPBITS(op, 4, 4), (int32_t)temp);
			break;
		case 0x2a: case 0x2b:
			// ALU to AR with internal data register move
			if (ADSP_IS_2181 && OPBITS(op, 0, 8) == 0xaa)
				alu_op_none(a, op);
			else
			{
				temp = read_reg0(a, OPBITS(op, 0, 4));
				alu_op_ar(a, op);
				write_reg0(a, OPBITS(op, 4, 4), (int32_t)temp);
			}
			break;
		case 0x2c: case 0x2d:
			// MAC to MF with internal data register move
			temp = read_reg0(a, OPBITS(op, 0, 4));
			mac_op_mf(a, op);
			write_reg0(a, OPBITS(op, 4, 4), (int32_t)temp);
			break;
		case 0x2e: case 0x2f:
			// ALU to AF with internal data register move
			temp = read_reg0(a, OPBITS(op, 0, 4));
			alu_op_af(a, op);
			write_reg0(a, OPBITS(op, 4, 4), (int32_t)temp);
			break;
		case 0x30: case 0x31: case 0x32: case 0x33:
			write_reg0(a, OPBITS(op, 0, 4), sext14(op >> 4));
			break;
		case 0x34: case 0x35: case 0x36: case 0x37:
			write_reg1(a, OPBITS(op, 0, 4), sext14(op >> 4));
			break;
		case 0x38: case 0x39: case 0x3a: case 0x3b:
			write_reg2(a, OPBITS(op, 0, 4), sext14(op >> 4));
			break;
		case 0x3c: case 0x3d: case 0x3e: case 0x3f:
			write_reg3(a, OPBITS(op, 0, 4), sext14(op >> 4));
			break;
		case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
		case 0x48: case 0x49: case 0x4a: case 0x4b: case 0x4c: case 0x4d: case 0x4e: case 0x4f:
			// load data register immediate
			write_reg0(a, OPBITS(op, 0, 4), (int32_t)OPBITS(op, 4, 16));
			break;
		case 0x50: case 0x51:
			mac_op_mr(a, op); write_reg0(a, OPBITS(op, 4, 4), (int32_t)pgm_read_dag2(a, op)); break;
		case 0x52: case 0x53:
			alu_op_ar(a, op); write_reg0(a, OPBITS(op, 4, 4), (int32_t)pgm_read_dag2(a, op)); break;
		case 0x54: case 0x55:
			mac_op_mf(a, op); write_reg0(a, OPBITS(op, 4, 4), (int32_t)pgm_read_dag2(a, op)); break;
		case 0x56: case 0x57:
			alu_op_af(a, op); write_reg0(a, OPBITS(op, 4, 4), (int32_t)pgm_read_dag2(a, op)); break;
		case 0x58: case 0x59:
			pgm_write_dag2(a, op, read_reg0(a, OPBITS(op, 4, 4))); mac_op_mr(a, op); break;
		case 0x5a: case 0x5b:
			pgm_write_dag2(a, op, read_reg0(a, OPBITS(op, 4, 4))); alu_op_ar(a, op); break;
		case 0x5c: case 0x5d:
			pgm_write_dag2(a, op, read_reg0(a, OPBITS(op, 4, 4))); mac_op_mf(a, op); break;
		case 0x5e: case 0x5f:
			pgm_write_dag2(a, op, read_reg0(a, OPBITS(op, 4, 4))); alu_op_af(a, op); break;
		case 0x60: case 0x61:
			mac_op_mr(a, op); write_reg0(a, OPBITS(op, 4, 4), (int32_t)data_read_dag1(a, op)); break;
		case 0x62: case 0x63:
			alu_op_ar(a, op); write_reg0(a, OPBITS(op, 4, 4), (int32_t)data_read_dag1(a, op)); break;
		case 0x64: case 0x65:
			mac_op_mf(a, op); write_reg0(a, OPBITS(op, 4, 4), (int32_t)data_read_dag1(a, op)); break;
		case 0x66: case 0x67:
			alu_op_af(a, op); write_reg0(a, OPBITS(op, 4, 4), (int32_t)data_read_dag1(a, op)); break;
		case 0x68: case 0x69:
			data_write_dag1(a, op, read_reg0(a, OPBITS(op, 4, 4))); mac_op_mr(a, op); break;
		case 0x6a: case 0x6b:
			data_write_dag1(a, op, read_reg0(a, OPBITS(op, 4, 4))); alu_op_ar(a, op); break;
		case 0x6c: case 0x6d:
			data_write_dag1(a, op, read_reg0(a, OPBITS(op, 4, 4))); mac_op_mf(a, op); break;
		case 0x6e: case 0x6f:
			data_write_dag1(a, op, read_reg0(a, OPBITS(op, 4, 4))); alu_op_af(a, op); break;
		case 0x70: case 0x71:
			mac_op_mr(a, op); write_reg0(a, OPBITS(op, 4, 4), (int32_t)data_read_dag2(a, op)); break;
		case 0x72: case 0x73:
			alu_op_ar(a, op); write_reg0(a, OPBITS(op, 4, 4), (int32_t)data_read_dag2(a, op)); break;
		case 0x74: case 0x75:
			mac_op_mf(a, op); write_reg0(a, OPBITS(op, 4, 4), (int32_t)data_read_dag2(a, op)); break;
		case 0x76: case 0x77:
			alu_op_af(a, op); write_reg0(a, OPBITS(op, 4, 4), (int32_t)data_read_dag2(a, op)); break;
		case 0x78: case 0x79:
			data_write_dag2(a, op, read_reg0(a, OPBITS(op, 4, 4))); mac_op_mr(a, op); break;
		case 0x7a: case 0x7b:
			data_write_dag2(a, op, read_reg0(a, OPBITS(op, 4, 4))); alu_op_ar(a, op); break;
		case 0x7c: case 0x7d:
			data_write_dag2(a, op, read_reg0(a, OPBITS(op, 4, 4))); mac_op_mf(a, op); break;
		case 0x7e: case 0x7f:
			data_write_dag2(a, op, read_reg0(a, OPBITS(op, 4, 4))); alu_op_af(a, op); break;
		case 0x80: case 0x81: case 0x82: case 0x83:
			write_reg0(a, OPBITS(op, 0, 4), data_read(a, OPBITS(op, 4, 14))); break;
		case 0x84: case 0x85: case 0x86: case 0x87:
			write_reg1(a, OPBITS(op, 0, 4), data_read(a, OPBITS(op, 4, 14))); break;
		case 0x88: case 0x89: case 0x8a: case 0x8b:
			write_reg2(a, OPBITS(op, 0, 4), data_read(a, OPBITS(op, 4, 14))); break;
		case 0x8c: case 0x8d: case 0x8e: case 0x8f:
			write_reg3(a, OPBITS(op, 0, 4), data_read(a, OPBITS(op, 4, 14))); break;
		case 0x90: case 0x91: case 0x92: case 0x93:
			data_write(a, OPBITS(op, 4, 14), (uint16_t)read_reg0(a, OPBITS(op, 0, 4))); break;
		case 0x94: case 0x95: case 0x96: case 0x97:
			data_write(a, OPBITS(op, 4, 14), (uint16_t)read_reg1(a, OPBITS(op, 0, 4))); break;
		case 0x98: case 0x99: case 0x9a: case 0x9b:
			data_write(a, OPBITS(op, 4, 14), (uint16_t)read_reg2(a, OPBITS(op, 0, 4))); break;
		case 0x9c: case 0x9d: case 0x9e: case 0x9f:
			data_write(a, OPBITS(op, 4, 14), (uint16_t)read_reg3(a, OPBITS(op, 0, 4))); break;
		case 0xa0: case 0xa1: case 0xa2: case 0xa3: case 0xa4: case 0xa5: case 0xa6: case 0xa7:
		case 0xa8: case 0xa9: case 0xaa: case 0xab: case 0xac: case 0xad: case 0xae: case 0xaf:
			data_write_dag1(a, op, (int32_t)OPBITS(op, 4, 16)); break;
		case 0xb0: case 0xb1: case 0xb2: case 0xb3: case 0xb4: case 0xb5: case 0xb6: case 0xb7:
		case 0xb8: case 0xb9: case 0xba: case 0xbb: case 0xbc: case 0xbd: case 0xbe: case 0xbf:
			data_write_dag2(a, op, (int32_t)OPBITS(op, 4, 16)); break;
		case 0xc0: case 0xc1: mac_op_mr(a, op); a->core.ax0.u = (uint16_t)data_read_dag1(a, op); a->core.ay0.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xc2: case 0xc3: alu_op_ar(a, op); a->core.ax0.u = (uint16_t)data_read_dag1(a, op); a->core.ay0.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xc4: case 0xc5: mac_op_mr(a, op); a->core.ax1.u = (uint16_t)data_read_dag1(a, op); a->core.ay0.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xc6: case 0xc7: alu_op_ar(a, op); a->core.ax1.u = (uint16_t)data_read_dag1(a, op); a->core.ay0.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xc8: case 0xc9: mac_op_mr(a, op); a->core.mx0.u = (uint16_t)data_read_dag1(a, op); a->core.ay0.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xca: case 0xcb: alu_op_ar(a, op); a->core.mx0.u = (uint16_t)data_read_dag1(a, op); a->core.ay0.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xcc: case 0xcd: mac_op_mr(a, op); a->core.mx1.u = (uint16_t)data_read_dag1(a, op); a->core.ay0.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xce: case 0xcf: alu_op_ar(a, op); a->core.mx1.u = (uint16_t)data_read_dag1(a, op); a->core.ay0.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xd0: case 0xd1: mac_op_mr(a, op); a->core.ax0.u = (uint16_t)data_read_dag1(a, op); a->core.ay1.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xd2: case 0xd3: alu_op_ar(a, op); a->core.ax0.u = (uint16_t)data_read_dag1(a, op); a->core.ay1.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xd4: case 0xd5: mac_op_mr(a, op); a->core.ax1.u = (uint16_t)data_read_dag1(a, op); a->core.ay1.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xd6: case 0xd7: alu_op_ar(a, op); a->core.ax1.u = (uint16_t)data_read_dag1(a, op); a->core.ay1.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xd8: case 0xd9: mac_op_mr(a, op); a->core.mx0.u = (uint16_t)data_read_dag1(a, op); a->core.ay1.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xda: case 0xdb: alu_op_ar(a, op); a->core.mx0.u = (uint16_t)data_read_dag1(a, op); a->core.ay1.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xdc: case 0xdd: mac_op_mr(a, op); a->core.mx1.u = (uint16_t)data_read_dag1(a, op); a->core.ay1.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xde: case 0xdf: alu_op_ar(a, op); a->core.mx1.u = (uint16_t)data_read_dag1(a, op); a->core.ay1.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xe0: case 0xe1: mac_op_mr(a, op); a->core.ax0.u = (uint16_t)data_read_dag1(a, op); a->core.my0.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xe2: case 0xe3: alu_op_ar(a, op); a->core.ax0.u = (uint16_t)data_read_dag1(a, op); a->core.my0.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xe4: case 0xe5: mac_op_mr(a, op); a->core.ax1.u = (uint16_t)data_read_dag1(a, op); a->core.my0.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xe6: case 0xe7: alu_op_ar(a, op); a->core.ax1.u = (uint16_t)data_read_dag1(a, op); a->core.my0.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xe8: case 0xe9: mac_op_mr(a, op); a->core.mx0.u = (uint16_t)data_read_dag1(a, op); a->core.my0.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xea: case 0xeb: alu_op_ar(a, op); a->core.mx0.u = (uint16_t)data_read_dag1(a, op); a->core.my0.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xec: case 0xed: mac_op_mr(a, op); a->core.mx1.u = (uint16_t)data_read_dag1(a, op); a->core.my0.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xee: case 0xef: alu_op_ar(a, op); a->core.mx1.u = (uint16_t)data_read_dag1(a, op); a->core.my0.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xf0: case 0xf1: mac_op_mr(a, op); a->core.ax0.u = (uint16_t)data_read_dag1(a, op); a->core.my1.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xf2: case 0xf3: alu_op_ar(a, op); a->core.ax0.u = (uint16_t)data_read_dag1(a, op); a->core.my1.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xf4: case 0xf5: mac_op_mr(a, op); a->core.ax1.u = (uint16_t)data_read_dag1(a, op); a->core.my1.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xf6: case 0xf7: alu_op_ar(a, op); a->core.ax1.u = (uint16_t)data_read_dag1(a, op); a->core.my1.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xf8: case 0xf9: mac_op_mr(a, op); a->core.mx0.u = (uint16_t)data_read_dag1(a, op); a->core.my1.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xfa: case 0xfb: alu_op_ar(a, op); a->core.mx0.u = (uint16_t)data_read_dag1(a, op); a->core.my1.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xfc: case 0xfd: mac_op_mr(a, op); a->core.mx1.u = (uint16_t)data_read_dag1(a, op); a->core.my1.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
		case 0xfe: case 0xff: alu_op_ar(a, op); a->core.mx1.u = (uint16_t)data_read_dag1(a, op); a->core.my1.u = (uint16_t)pgm_read_dag2(a, op >> 4); break;
	}
}

// --- public interface -----------------------------------------------------------------------

void adsp2115_reset(adsp2115_t *a, const struct adsp_bus *bus)
{
	memset(a, 0, sizeof(*a));
	a->bus = bus;

	create_tables();
	setup_pointers(a);

	// recompute the DAG derived state (base / length mask) from the zeroed I/L registers
	for (int k = 0; k < 8; k++) { update_l(a, k); update_i(a, k); }

	a->pc = 0;              // the 2115 auto-boots and begins at 0
	a->ppc = 0;
	a->loop = 0xffff;
	a->loop_condition = 0;
	a->mstat = 0;
	a->mstat_prev = 0;
	update_mstat(a);        // sets astat_clear for the non-sticky default
	a->sstat = 0x55;        // every stack empty
	a->idle = 0;
}

uint32_t adsp2115_run(adsp2115_t *a, uint32_t cycles)
{
	uint32_t done = 0;

	// service any pending interrupt at the quantum boundary (adsp2100.cpp execute_run checks here);
	// a taken interrupt clears idle, so this also wakes the core from an IDLE wait
	check_irqs(a);

	while (done < cycles)
	{
		if (a->idle)
		{
			// The clocked device timers (the SPORT1 reg timer and the SPORT0 1 kHz timer) run
			// regardless of CPU idle -- in MAME they are scheduler device timers that fire whether
			// or not the CPU has executed an IDLE -- and a timer underflow's latched IRQ wakes the
			// core. So while idle we still step those timers, one cycle at a time, and re-check the
			// interrupt latch each cycle: a fire this cycle clears idle and the loop resumes
			// executing for the rest of the quantum. With NEITHER clocked timer armed and no pending
			// interrupt there is genuinely nothing that can wake an IDLE, so the run stops short --
			// the caller's "an IDLE halted the core with nothing to wake it" (dcs_run_to_watch,
			// replay_run). The F8-review carry: before this, adsp2115_run returned on idle BEFORE
			// stepping the clocked timers, so a live DSP that IDLEs awaiting a SPORT/sport0 tick
			// could deadlock -- its wake-up timer never advanced.
			if (a->reg_timer_period == 0 && a->sport0_timer_period == 0)
				break;
			clocked_timer_step(a->reg_timer_period, &a->reg_timer_count,
			                   a->reg_timer_fired, a->reg_timer_fired_ctx);
			clocked_timer_step(a->sport0_timer_period, &a->sport0_timer_count,
			                   a->sport0_timer_fired, a->sport0_timer_fired_ctx);
			done++;
			check_irqs(a);   // a fired timer's latched IRQ clears idle here
			continue;
		}

		a->ppc = a->pc;
		uint32_t op = opcode_read(a);

		// advance, handling an active DO UNTIL loop at its last instruction
		if (a->pc != a->loop)
			a->pc++;
		else if (CONDITION(a->loop_condition))
			a->pc = pc_stack_top(a);
		else { loop_stack_pop(a); pc_stack_pop_val(a); a->pc++; }

		execute_step(a, op);
		done++;

		// one timer cycle per executed instruction while the timer is enabled
		if (a->mstat & ADSP_MSTAT_TIMER)
			timer_step(a);

		// the SPORT reg timer and the SPORT0 timer are stepped every cycle they are armed (dcs.cpp's
		// m_reg_timer / m_sport0_timer are free-running device timers, independent of MSTAT_TIMER)
		clocked_timer_step(a->reg_timer_period, &a->reg_timer_count,
		                   a->reg_timer_fired, a->reg_timer_fired_ctx);
		clocked_timer_step(a->sport0_timer_period, &a->sport0_timer_count,
		                   a->sport0_timer_fired, a->sport0_timer_fired_ctx);
	}
	return done;
}

uint32_t adsp2115_reg(const adsp2115_t *a, int which)
{
	if (which >= ADSP_I0 && which <= ADSP_I7) return a->i[which - ADSP_I0];
	if (which >= ADSP_L0 && which <= ADSP_L7) return a->l[which - ADSP_L0];
	if (which >= ADSP_M0 && which <= ADSP_M7) return (uint32_t)a->m[which - ADSP_M0] & 0x3fff;

	switch (which)
	{
		case ADSP_AX0: return a->core.ax0.u;
		case ADSP_AX1: return a->core.ax1.u;
		case ADSP_AY0: return a->core.ay0.u;
		case ADSP_AY1: return a->core.ay1.u;
		case ADSP_AR:  return a->core.ar.u;
		case ADSP_AF:  return a->core.af.u;
		case ADSP_MX0: return a->core.mx0.u;
		case ADSP_MX1: return a->core.mx1.u;
		case ADSP_MY0: return a->core.my0.u;
		case ADSP_MY1: return a->core.my1.u;
		case ADSP_MR0: return a->core.mr.mrx.mr0.u;
		case ADSP_MR1: return a->core.mr.mrx.mr1.u;
		case ADSP_MR2: return a->core.mr.mrx.mr2.u;
		case ADSP_MF:  return a->core.mf.u;
		case ADSP_SI:  return a->core.si.u;
		case ADSP_SE:  return a->core.se.u;
		case ADSP_SB:  return a->core.sb.u;
		case ADSP_SR0: return a->core.sr.srx.sr0.u;
		case ADSP_SR1: return a->core.sr.srx.sr1.u;
		case ADSP_PX:  return a->px;
		case ADSP_CNTR:  return a->cntr;
		case ADSP_ASTAT: return a->astat;
		case ADSP_SSTAT: return a->sstat;
		case ADSP_MSTAT: return a->mstat;
		case ADSP_PC:    return a->pc;
		case ADSP_PCSP:    return (uint32_t)a->pc_sp;
		case ADSP_CNTRSP:  return (uint32_t)a->cntr_sp;
		case ADSP_STATSP:  return (uint32_t)a->stat_sp;
		case ADSP_LOOPSP:  return (uint32_t)a->loop_sp;
		default: return 0;
	}
}

void adsp2115_set_reg(adsp2115_t *a, int which, uint32_t value)
{
	if (which >= ADSP_I0 && which <= ADSP_I7) { int k = which - ADSP_I0; a->i[k] = value & 0x3fff; update_i(a, k); return; }
	if (which >= ADSP_L0 && which <= ADSP_L7) { int k = which - ADSP_L0; a->l[k] = value & 0x3fff; update_l(a, k); return; }
	if (which >= ADSP_M0 && which <= ADSP_M7) { a->m[which - ADSP_M0] = sext14(value); return; }

	switch (which)
	{
		case ADSP_AX0: a->core.ax0.s = (int16_t)value; break;
		case ADSP_AX1: a->core.ax1.s = (int16_t)value; break;
		case ADSP_AY0: a->core.ay0.s = (int16_t)value; break;
		case ADSP_AY1: a->core.ay1.s = (int16_t)value; break;
		case ADSP_AR:  a->core.ar.s = (int16_t)value; break;
		case ADSP_AF:  a->core.af.s = (int16_t)value; break;
		case ADSP_MX0: a->core.mx0.s = (int16_t)value; break;
		case ADSP_MX1: a->core.mx1.s = (int16_t)value; break;
		case ADSP_MY0: a->core.my0.s = (int16_t)value; break;
		case ADSP_MY1: a->core.my1.s = (int16_t)value; break;
		case ADSP_MR0: a->core.mr.mrx.mr0.u = (uint16_t)value; break;
		case ADSP_MR1: a->core.mr.mrx.mr1.u = (uint16_t)value; break;
		case ADSP_MR2: a->core.mr.mrx.mr2.u = (uint16_t)value; break;
		case ADSP_MF:  a->core.mf.s = (int16_t)value; break;
		case ADSP_SI:  a->core.si.s = (int16_t)value; break;
		case ADSP_SE:  a->core.se.s = (int8_t)value; break;
		case ADSP_SB:  a->core.sb.s = (int16_t)sext5(value); break;
		case ADSP_SR0: a->core.sr.srx.sr0.s = (int16_t)value; break;
		case ADSP_SR1: a->core.sr.srx.sr1.s = (int16_t)value; break;
		case ADSP_PX:  a->px = (uint8_t)value; break;
		case ADSP_CNTR:  a->cntr = value & 0x3fff; break;
		case ADSP_ASTAT: a->astat = value & 0xff; break;
		case ADSP_SSTAT: a->sstat = value & 0xff; break;
		case ADSP_MSTAT: a->mstat = value & ADSP2115_MSTAT_MASK; update_mstat(a); break;
		case ADSP_PC:    a->pc = value & 0x3fff; a->ppc = a->pc; break;
		case ADSP_PCSP:    a->pc_sp = (int32_t)value; break;
		case ADSP_CNTRSP:  a->cntr_sp = (int32_t)value; break;
		case ADSP_STATSP:  a->stat_sp = (int32_t)value; break;
		case ADSP_LOOPSP:  a->loop_sp = (int32_t)value; break;
		default: break;
	}
}

void adsp2115_write_pm(adsp2115_t *a, uint16_t addr, uint32_t data24) { program_write(a, addr, data24); }
void adsp2115_write_dm(adsp2115_t *a, uint16_t addr, uint16_t data16) { data_write(a, addr, data16); }
uint32_t adsp2115_read_pm(adsp2115_t *a, uint16_t addr) { return program_read(a, addr); }
uint16_t adsp2115_read_dm(adsp2115_t *a, uint16_t addr) { return data_read(a, addr); }

void adsp2115_set_irq(adsp2115_t *a, int line, int state)
{
	if (line < 0 || line >= (int)(sizeof a->irq_state / sizeof a->irq_state[0]))
		return;
	// a 0->1 transition sets the edge latch (adsp2100.cpp execute_set_input)
	if (state && !a->irq_state[line])
		a->irq_latch[line] = 1;
	a->irq_state[line] = (uint8_t)(state ? 1 : 0);
}

void adsp2115_set_sport_tx(adsp2115_t *a, void (*tx)(void *ctx, int port, uint32_t data), void *ctx)
{
	a->sport_tx = tx;
	a->sport_tx_ctx = ctx;
}

void adsp2115_set_timer_fired(adsp2115_t *a, void (*fn)(void *ctx), void *ctx)
{
	a->timer_fired = fn;
	a->timer_fired_ctx = ctx;
}

void adsp2115_set_reg_timer_fired(adsp2115_t *a, void (*fn)(void *ctx), void *ctx)
{
	a->reg_timer_fired = fn;
	a->reg_timer_fired_ctx = ctx;
}

void adsp2115_arm_reg_timer(adsp2115_t *a, uint32_t period_cycles)
{
	a->reg_timer_period = period_cycles;
	a->reg_timer_count  = period_cycles;   // the first fire lands `period` cycles from now
}

void adsp2115_set_sport0_timer_fired(adsp2115_t *a, void (*fn)(void *ctx), void *ctx)
{
	a->sport0_timer_fired = fn;
	a->sport0_timer_fired_ctx = ctx;
}

void adsp2115_arm_sport0_timer(adsp2115_t *a, uint32_t period_cycles)
{
	a->sport0_timer_period = period_cycles;
	a->sport0_timer_count  = period_cycles;
}

void adsp2115_set_control_w(adsp2115_t *a, void (*fn)(void *ctx, uint16_t addr, uint16_t data), void *ctx)
{
	a->control_w = fn;
	a->control_w_ctx = ctx;
}

uint32_t adsp2115_ibase(const adsp2115_t *a, int ireg)
{
	if (ireg < 0 || ireg >= 8)
		return 0;
	return a->base[ireg];
}

void adsp2115_pulse_irq(adsp2115_t *a, int line)
{
	if (line < 0 || line >= (int)(sizeof a->irq_latch / sizeof a->irq_latch[0]))
		return;
	// a one-shot internal interrupt: set the edge latch so check_irqs services it at the next
	// quantum boundary (MAME's pulse_input_line asserts then clears -- the latch holds the edge)
	a->irq_latch[line] = 1;
}

void adsp2115_load_boot_data(adsp2115_t *a, const uint8_t page[0x1000])
{
	// unpack 1024 packed 24-bit instructions into internal PM 0x000-0x3ff. MAME's load_boot_data
	// byte order: each instruction is three bytes, most-significant first, at a 4-byte stride
	// (opcode = page[i*4] << 16 | page[i*4+1] << 8 | page[i*4+2]); the fourth byte is unused. MAME
	// derives the page length from page[3]; the DCS always boots a full 0x400-word page into the
	// 1 KB internal PM, so the whole page is unpacked here.
	for (uint32_t i = 0; i < ADSP_INTERNAL_PM_WORDS; i++)
		a->pm[i] = ((uint32_t)page[i * 4 + 0] << 16)
		         | ((uint32_t)page[i * 4 + 1] << 8)
		         |  (uint32_t)page[i * 4 + 2];

	a->pc = 0;        // the 2115 MMAP=0 auto-boot entry
	a->ppc = 0;
}
