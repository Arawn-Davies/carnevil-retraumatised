// license:BSD-3-Clause
// copyright-holders:Aaron Giles
// adapted for carnevil-recomp from src/devices/cpu/adsp2100/adsp2100.h
//
// The Analog Devices ADSP-2115 fixed-point DSP core, as the Midway DCS audio board uses it,
// adapted from MAME's ADSP-21xx device (adsp2100.h / adsp2100.cpp / 2100ops.hxx) to plain C
// over a host bus vtable. This is the 2115 configuration ONLY: MMAP=0 auto-boot, 1 KB of
// booted internal program RAM (0x000-0x3ff, 24-bit words), 2 KB of internal data space at
// 0x3800-0x3fff (the 512-word data RAM and the memory-mapped control registers, backed by one
// internal array here), and a Harvard pair of external spaces reached through the bus vtable.
// The datapath, the four DAGs, the memory and the decode arrived in M5 Task 2; the interrupt
// latch/dispatch, the internal timer, the SPORT1 autobuffer transmit and the boot-data load are
// M5 Task 3, adapted from the same MAME core plus the DCS board's control-register behaviour
// (src/mame/shared/dcs.cpp). The 2101/2104/2105/2181 variants, BDMA/IDMA and the
// debugger/disassembler/save-state machinery are dropped.
//
// The host is assumed little-endian (the MR/SR register unions alias a 16-bit view over a
// wider integer, exactly as MAME's do); every target of this port is x86-64 or arm64.

#ifndef CARNEVIL_HW_ADSP2115_H
#define CARNEVIL_HW_ADSP2115_H

#include <stdint.h>

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "adsp2115 core assumes a little-endian host"
#endif

#ifdef __cplusplus
extern "C" {
#endif

// --- ASTAT (ALU/MAC status) flag bits (adsp2100.h "flag definitions") -----------------------
enum {
	ADSP_SSFLAG = 0x80,   // shifter sign (set by the EXP family)
	ADSP_MVFLAG = 0x40,   // MAC overflow
	ADSP_QFLAG  = 0x20,   // quotient (DIVS/DIVQ)
	ADSP_SFLAG  = 0x10,   // ALU sign (ABS)
	ADSP_CFLAG  = 0x08,   // ALU carry
	ADSP_VFLAG  = 0x04,   // ALU overflow
	ADSP_NFLAG  = 0x02,   // ALU negative
	ADSP_ZFLAG  = 0x01    // ALU zero
};

// --- MSTAT (ALU/MAC mode) flag bits (2100ops.hxx) -------------------------------------------
enum {
	ADSP_MSTAT_BANK     = 0x01,  // register-bank select (swaps the primary/alternate set)
	ADSP_MSTAT_REVERSE  = 0x02,  // bit-reverse addressing (DAG1)
	ADSP_MSTAT_STICKYV  = 0x04,  // sticky ALU overflow
	ADSP_MSTAT_SATURATE = 0x08,  // AR saturation mode
	ADSP_MSTAT_INTEGER  = 0x10,  // MAC result placement: 0 = fractional, 1 = integer
	ADSP_MSTAT_TIMER    = 0x20,  // timer enable (drives the internal timer in Task 3)
	ADSP_MSTAT_GOMODE   = 0x40   // go mode (inert here)
};

// --- interrupt lines (the ADSP-2115 / 2101-family vectors; adsp2100.h "ADSP-2115 IRQs") ------
// Line index == m_irq_state/m_irq_latch slot; the dispatch order and vectors live in check_irqs.
// IRQ0/IRQ1 double as the SPORT1 receive/transmit interrupts; IRQ2 is the host input line.
enum {
	ADSP2115_IRQ0      = 0,   // IRQ0  / SPORT1 receive
	ADSP2115_IRQ1      = 1,   // IRQ1  / SPORT1 transmit (the autobuffer wrap raises this)
	ADSP2115_IRQ2      = 2,   // IRQ2  (the host latch raises this for an input word)
	ADSP2115_SPORT0_RX = 3,   // SPORT0 receive
	ADSP2115_SPORT0_TX = 4,   // SPORT0 transmit
	ADSP2115_TIMER     = 5    // internal timer
};

// --- memory-mapped control registers in the internal DM region (DCS board map, DM 0x3fe0-0x3fff)
// The DCS board maps these; here they live in the core's internal DM array and the timer / SPORT1
// autobuffer read them directly (adapted from MAME's src/mame/shared/dcs.cpp control-reg map).
enum {
	ADSP2115_DM_S1_AUTOBUF    = 0x3fef,  // SPORT1 autobuffer control (enable bit1; ireg/mreg bits)
	ADSP2115_DM_S1_CONTROL    = 0x3ff2,  // SPORT1 control (bit 0x4000 = internal vs external Tx clock)
	ADSP2115_DM_TIMER_SCALE   = 0x3ffb,  // TSCALE: timer prescale (low 8 bits)
	ADSP2115_DM_TIMER_COUNT   = 0x3ffc,  // TCOUNT: timer down-counter
	ADSP2115_DM_TIMER_PERIOD  = 0x3ffd,  // TPERIOD: reload value on underflow
	ADSP2115_DM_SYSCONTROL    = 0x3fff   // SYSCONTROL (SPORT1 enable is bit 11)
};

// --- register selectors for adsp2115_reg / adsp2115_set_reg ---------------------------------
// A dense enumeration: ADSP_AX0..ADSP_SR1 then the I/L/M files, PX, and the status/stack
// registers. ADSP_REG_COUNT bounds a dump of the whole register file.
enum {
	ADSP_AX0 = 0, ADSP_AX1, ADSP_AY0, ADSP_AY1, ADSP_AR, ADSP_AF,
	ADSP_MX0, ADSP_MX1, ADSP_MY0, ADSP_MY1, ADSP_MR0, ADSP_MR1, ADSP_MR2, ADSP_MF,
	ADSP_SI, ADSP_SE, ADSP_SB, ADSP_SR0, ADSP_SR1,
	ADSP_I0, ADSP_I1, ADSP_I2, ADSP_I3, ADSP_I4, ADSP_I5, ADSP_I6, ADSP_I7,
	ADSP_L0, ADSP_L1, ADSP_L2, ADSP_L3, ADSP_L4, ADSP_L5, ADSP_L6, ADSP_L7,
	ADSP_M0, ADSP_M1, ADSP_M2, ADSP_M3, ADSP_M4, ADSP_M5, ADSP_M6, ADSP_M7,
	ADSP_PX, ADSP_CNTR, ADSP_ASTAT, ADSP_SSTAT, ADSP_MSTAT,
	ADSP_PC, ADSP_PCSP, ADSP_CNTRSP, ADSP_STATSP, ADSP_LOOPSP,
	ADSP_REG_COUNT
};

// --- register-file value types (adsp2100.h "core registers which are replicated") -----------
// A 16-bit register with signed and unsigned views; the op bodies take its address and read it
// through a (u)int16_t* (MAME's m_alu_xregs/... pointer tables), so the union aliasing matters.
typedef union {
	uint16_t u;
	int16_t  s;
} adsp_reg16;

// The 40-bit MAC result register: the low three 16-bit words (mr0, mr1, mr2) alias a 64-bit
// accumulator. Little-endian layout, as MAME's LSB_FIRST branch.
typedef union {
	struct { adsp_reg16 mr0, mr1, mr2, mrzero; } mrx;
	uint64_t mr;
} adsp_mac;

// The 32-bit shifter result register: sr0 (low), sr1 (high) alias a 32-bit value.
typedef union {
	struct { adsp_reg16 sr0, sr1; } srx;
	uint32_t sr;
} adsp_shift;

// The replicated ("core") register set; MSTAT_BANK swaps it with the alternate set.
typedef struct {
	adsp_reg16 ax0, ax1, ay0, ay1, ar, af;   // ALU
	adsp_reg16 mx0, mx1, my0, my1;           // MAC inputs
	adsp_mac   mr;                           // MAC result (40-bit)
	adsp_reg16 mf;                           // MAC feedback
	adsp_reg16 si, se, sb;                   // shifter input / exponent / block exponent
	adsp_shift sr;                           // shifter result (32-bit)
	adsp_reg16 zero;                         // the always-zero dummy y/x register
} adsp_core;

// --- the Harvard bus the board (or the test driver) supplies --------------------------------
// PM is 24-bit, DM is 16-bit. The core serves internal PM (0x000-0x3ff) and the internal data
// region (0x3800-0x3fff) itself; the bus sees only the external/SDRC-mapped addresses.
struct adsp_bus {
	uint32_t (*pm_read)(void *ctx, uint16_t addr);
	void     (*pm_write)(void *ctx, uint16_t addr, uint32_t data24);
	uint16_t (*dm_read)(void *ctx, uint16_t addr);
	void     (*dm_write)(void *ctx, uint16_t addr, uint16_t data16);
	void     *ctx;
};

#define ADSP_INTERNAL_PM_WORDS 0x400   // booted internal PM: 0x000-0x3ff, 24-bit
#define ADSP_INTERNAL_DM_BASE  0x3800  // internal data space base
#define ADSP_INTERNAL_DM_WORDS 0x800   // 0x3800-0x3fff: data RAM + mapped control regs

// CAVEAT: adsp2115_reset builds register-pointer tables (read0_ptr/alu_xregs/... below) that
// point back into this same struct, so an adsp2115_t must NEVER be memcpy'd or copied by value
// after reset -- a copy leaves those tables dangling into the original. Allocate it once in a
// fixed location (the board embeds it and never moves it) and pass it only by pointer.
typedef struct adsp2115 {
	// the primary and alternate replicated register sets
	adsp_core core;
	adsp_core alt;

	// data address generators: index, modify, length; plus the derived circular-buffer base
	// and length mask (adsp2100.h "memory addressing registers")
	uint32_t i[8];
	int32_t  m[8];
	uint32_t l[8];
	uint32_t lmask[8];
	uint32_t base[8];
	uint8_t  px;        // PM data bus exchange byte

	// sequencer
	uint32_t pc, ppc;
	uint32_t loop;             // PC of the loop's last instruction (0xffff when none)
	uint32_t loop_condition;   // the loop's termination condition code
	uint32_t cntr;

	// status
	uint32_t astat, sstat, mstat, mstat_prev, astat_clear;
	uint32_t idle;             // set by the IDLE instruction; ends the run early

	// stacks (adsp2100.h "stacks")
	uint32_t loop_stack[4];
	uint32_t cntr_stack[4];
	uint32_t pc_stack[16];
	uint16_t stat_stack[4][3];
	int32_t  pc_sp, cntr_sp, stat_sp, loop_sp;

	// program-flow I/O flags
	uint32_t flagout, flagin, fl0, fl1, fl2;
	uint32_t imask, icntl;

	// interrupt latches: m_irq_state is the current (level) line state, m_irq_latch the edge latch
	// set on a 0->1 transition and cleared when the interrupt is taken (adsp2100.cpp)
	uint8_t  irq_state[8];
	uint8_t  irq_latch[8];

	// internal timer prescale down-counter (the TSCALE divider); the TCOUNT/TPERIOD values live in
	// the memory-mapped control registers in internal DM
	uint32_t timer_prescale;

	// SPORT "reg" timer: the cycle-stepped down-counter that drives the clocked SPORT1 autobuffer
	// auto-transmit (dcs.cpp's reg_timer). Armed by adsp2115_arm_reg_timer with a period in cycles;
	// once armed it is stepped once per executed instruction (independent of the internal timer /
	// MSTAT_TIMER), and on each underflow it reloads and invokes reg_timer_fired (the board's dcs_irq).
	uint32_t reg_timer_period;   // 0 = disarmed; otherwise the fire period in DSP cycles
	uint32_t reg_timer_count;    // the cycles remaining until the next fire

	// SPORT0 timer: a second clocked down-counter, identical to the reg timer, driving the DCS2
	// board's 1 kHz SPORT0 interrupt (dcs.cpp's m_sport0_timer). Armed by adsp2115_arm_sport0_timer
	// when the board sees the SYSCONTROL SPORT0-enable bit; stepped once per executed instruction;
	// on each underflow it reloads and invokes sport0_timer_fired (the board's sport0_irq).
	uint32_t sport0_timer_period;
	uint32_t sport0_timer_count;

	// board callbacks: timer_fired runs once each internal-timer underflow; sport_tx runs on each
	// SPORT1 TX register write (MAME's sound_tx_callback -- the board arms its clocked autobuffer
	// stream from it); reg_timer_fired runs on each armed reg-timer underflow (the board's dcs_irq);
	// sport0_timer_fired runs on each armed SPORT0-timer underflow (the board's sport0_irq);
	// control_w runs on each write to a memory-mapped control register (DM 0x3fe0-0x3fff), so the
	// board can run its adsp_control_w side effects (arming the SPORT0 timer, disabling the DAC)
	void   (*timer_fired)(void *ctx);
	void    *timer_fired_ctx;
	void   (*sport_tx)(void *ctx, int port, uint32_t data);
	void    *sport_tx_ctx;
	void   (*reg_timer_fired)(void *ctx);
	void    *reg_timer_fired_ctx;
	void   (*sport0_timer_fired)(void *ctx);
	void    *sport0_timer_fired_ctx;
	void   (*control_w)(void *ctx, uint16_t addr, uint16_t data);
	void    *control_w_ctx;

	// register-group and operand pointer tables (adsp2100.cpp constructor)
	int16_t  *read0_ptr[16];
	uint32_t *read1_ptr[16];
	uint32_t *read2_ptr[16];
	void     *alu_xregs[8];
	void     *alu_yregs[4];
	void     *mac_xregs[8];
	void     *mac_yregs[4];
	void     *shift_xregs[8];

	// internal memory the core owns; everything else goes through the bus
	uint32_t pm[ADSP_INTERNAL_PM_WORDS];   // 24-bit words
	uint16_t dm[ADSP_INTERNAL_DM_WORDS];   // 16-bit words

	const struct adsp_bus *bus;
} adsp2115_t;

// --- public interface -----------------------------------------------------------------------

// Reset the core onto `bus`: clears the register file, rebuilds the DAG derived state and the
// operand pointer tables, and puts the PC at 0 (the 2115's auto-boot entry).
void adsp2115_reset(adsp2115_t *a, const struct adsp_bus *bus);

// Execute up to `cycles` instructions (one cycle each). Returns the number executed; short of
// `cycles` only when an IDLE instruction halts the core. A pure function of state and memory.
uint32_t adsp2115_run(adsp2115_t *a, uint32_t cycles);

// Read one register by an ADSP_* selector (for tests and the SPORT autobuffer's I-register
// peek). 16-bit registers come back zero-extended; M registers come back as the stored value.
uint32_t adsp2115_reg(const adsp2115_t *a, int which);

// Set one register by an ADSP_* selector (test setup only). I/L route through the DAG update so
// the circular-buffer base and mask follow; M and SB sign-extend; MSTAT re-derives its state.
void adsp2115_set_reg(adsp2115_t *a, int which, uint32_t value);

// Memory load/peek, routing internal (0x000-0x3ff PM, 0x3800-0x3fff DM) vs the bus exactly as
// the core does. The loader (Task 5) and the test driver use these to place code and data.
void     adsp2115_write_pm(adsp2115_t *a, uint16_t addr, uint32_t data24);
void     adsp2115_write_dm(adsp2115_t *a, uint16_t addr, uint16_t data16);
uint32_t adsp2115_read_pm(adsp2115_t *a, uint16_t addr);
uint16_t adsp2115_read_dm(adsp2115_t *a, uint16_t addr);

// Assert (state != 0) or clear an external interrupt line. A 0->1 transition sets the edge latch;
// the level state is held in irq_state. ICNTL selects per line whether the check is edge or level.
void adsp2115_set_irq(adsp2115_t *a, int line, int state);

// Register the SPORT transmit callback: the core invokes it on each SPORT1 TX register write (MAME's
// sound_tx_callback, from which the board arms its clocked autobuffer stream). `data` is the TX1
// write value; `port` is 1 for TX1 (SPORT1) or 0 for TX0 (SPORT0).
void adsp2115_set_sport_tx(adsp2115_t *a, void (*tx)(void *ctx, int port, uint32_t data), void *ctx);

// Register the internal-timer callback: invoked once each time the timer underflows (TCOUNT reload).
void adsp2115_set_timer_fired(adsp2115_t *a, void (*fn)(void *ctx), void *ctx);

// Register the SPORT "reg"-timer callback: the core invokes it once each time the armed reg timer
// underflows (the board's dcs_irq, which streams a half-buffer of autobuffer samples and, on wrap,
// pulses IRQ1). Cleared, like the other callbacks, by adsp2115_reset's zeroing -- re-register after.
void adsp2115_set_reg_timer_fired(adsp2115_t *a, void (*fn)(void *ctx), void *ctx);

// Arm (period != 0) or disarm (period == 0) the SPORT reg timer. The first fire lands `period`
// cycles of adsp2115_run after arming, and it then fires every `period` cycles until re-armed.
void adsp2115_arm_reg_timer(adsp2115_t *a, uint32_t period_cycles);

// Register the SPORT0-timer callback (the board's sport0_irq) and arm/disarm that timer, exactly as
// for the reg timer. The DCS2 board uses this as a 1 kHz tick that pulses the SPORT0 receive interrupt.
void adsp2115_set_sport0_timer_fired(adsp2115_t *a, void (*fn)(void *ctx), void *ctx);
void adsp2115_arm_sport0_timer(adsp2115_t *a, uint32_t period_cycles);

// Register the control-register-write callback: the core invokes it after any write to the memory-
// mapped control registers (internal DM 0x3fe0-0x3fff), with the DM address and the value written,
// so the board can run its adsp_control_w side effects. Cleared by adsp2115_reset; re-register after.
void adsp2115_set_control_w(adsp2115_t *a, void (*fn)(void *ctx, uint16_t addr, uint16_t data), void *ctx);

// The circular-buffer base of index register `ireg` (0-7): I[ireg] masked by the DAG length mask,
// exactly MAME's get_ibase. The board's dcs_irq uses it to detect an autobuffer wrap.
uint32_t adsp2115_ibase(const adsp2115_t *a, int ireg);

// Pulse (edge-latch) an interrupt line so check_irqs services it at the next quantum boundary --
// MAME's pulse_input_line, used by the board's dcs_irq for the SPORT1 (IRQ1) buffer-wrap interrupt.
void adsp2115_pulse_irq(adsp2115_t *a, int line);

// Unpack a 0x1000-byte boot page (1024 packed 24-bit instructions, MAME's byte order) into internal
// PM 0x000-0x3ff and set the PC to 0 (the 2115 MMAP=0 auto-boot entry).
void adsp2115_load_boot_data(adsp2115_t *a, const uint8_t page[0x1000]);

#ifdef __cplusplus
}
#endif

#endif  // CARNEVIL_HW_ADSP2115_H
