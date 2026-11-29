// license:BSD-3-Clause
// copyright-holders:Aaron Giles
// adapted for carnevil-recomp from src/devices/cpu/adsp2100/2100ops.hxx
//
// The ADSP-2115 ALU/MAC/shifter op bodies, the ASTAT/MSTAT/SSTAT flag macros, the stack and
// register-access helpers and the DAG modulus logic -- adapted from MAME's 2100ops.hxx to
// plain C functions over adsp2115_t. Included once by adsp2115.c after the memory accessors
// and the lookup tables it calls are defined, exactly as MAME includes the .hxx.
//
// Deviations from the upstream, all value-preserving:
//   * `this->method()` becomes `function(a)`, `m_field` becomes `a->field`.
//   * The ADSP-218x-only forms (constant-operand ALU, squaring MAC, the no-result ALU) are
//     kept verbatim but reached only through `ADSP_IS_2181` (0 here), so the 2115 never runs
//     them; this keeps the big decode switch and the constants[] table intact as the brief asks
//     while staying faithful to the 2115, which does not decode those instructions.
//   * Every left shift whose operand may be negative or may overflow is taken through uint32_t
//     (SHL32 / explicit casts). The result is identical on two's-complement hardware but has no
//     signed-overflow / shift-of-negative UB, so -fsanitize=undefined stays clean. Arithmetic
//     right shifts of signed values are implementation-defined (not UB) and kept as-is.
//
// This file is not independently compilable; it is textual include content, like the .hxx.

// chip-variant gates: the 2115 is a 2101-family part, so the 2101+ features are present and the
// 218x extensions are absent.
#define ADSP_IS_2101PLUS 1
#define ADSP_IS_2181     0

// masks the 2115 applies when a program writes MSTAT / IMASK (adsp2100.cpp, m_*_mask)
#define ADSP2115_MSTAT_MASK 0x7f
#define ADSP2115_IMASK_MASK 0x3f

// bitfield extraction (MAME's BIT(x,start,len) and BIT(x,n))
#define OPBITS(x, start, len) (((uint32_t)(x) >> (start)) & ((1u << (len)) - 1u))
#define OPBIT(x, n)           (((uint32_t)(x) >> (n)) & 1u)

// a left shift by 0..31 of a possibly-negative 32-bit value, with no UB
#define SHL32(v, s) ((int32_t)((uint32_t)(v) << (s)))

/*===========================================================================
    ASTAT -- ALU/MAC status register
===========================================================================*/

// extracts flags
#define GET_SS          (a->astat & ADSP_SSFLAG)
#define GET_MV          (a->astat & ADSP_MVFLAG)
#define GET_Q           (a->astat & ADSP_QFLAG)
#define GET_S           (a->astat & ADSP_SFLAG)
#define GET_C           (a->astat & ADSP_CFLAG)
#define GET_V           (a->astat & ADSP_VFLAG)
#define GET_N           (a->astat & ADSP_NFLAG)
#define GET_Z           (a->astat & ADSP_ZFLAG)

// clears flags
#define CLR_SS          (a->astat &= ~ADSP_SSFLAG)
#define CLR_MV          (a->astat &= ~ADSP_MVFLAG)
#define CLR_Q           (a->astat &= ~ADSP_QFLAG)
#define CLR_S           (a->astat &= ~ADSP_SFLAG)
#define CLR_C           (a->astat &= ~ADSP_CFLAG)
#define CLR_V           (a->astat &= ~ADSP_VFLAG)
#define CLR_N           (a->astat &= ~ADSP_NFLAG)
#define CLR_Z           (a->astat &= ~ADSP_ZFLAG)

// sets flags
#define SET_SS          (a->astat |= ADSP_SSFLAG)
#define SET_MV          (a->astat |= ADSP_MVFLAG)
#define SET_Q           (a->astat |= ADSP_QFLAG)
#define SET_S           (a->astat |= ADSP_SFLAG)
#define SET_C           (a->astat |= ADSP_CFLAG)
#define SET_V           (a->astat |= ADSP_VFLAG)
#define SET_Z           (a->astat |= ADSP_ZFLAG)
#define SET_N           (a->astat |= ADSP_NFLAG)

// flag clearing; must be done before setting
#define CLR_FLAGS       (a->astat &= a->astat_clear)

// compute flags
#define CALC_Z(r)       (a->astat |= (((r) & 0xffff) == 0))
#define CALC_N(r)       (a->astat |= ((r) >> 14) & 0x02)
#define CALC_V(s,d,r)   (a->astat |= (((s) ^ (d) ^ (r) ^ ((r) >> 1)) >> 13) & 0x04)
#define CALC_C(r)       (a->astat |= ((r) >> 13) & 0x08)
#define CALC_C_SUB(r)   (a->astat |= (~(r) >> 13) & 0x08)
#define CALC_NZ(r)      CLR_FLAGS; CALC_N(r); CALC_Z(r)
#define CALC_NZV(s,d,r) CLR_FLAGS; CALC_N(r); CALC_Z(r); CALC_V(s,d,r)
#define CALC_NZVC(s,d,r) CLR_FLAGS; CALC_N(r); CALC_Z(r); CALC_V(s,d,r); CALC_C(r)
#define CALC_NZVC_SUB(s,d,r) CLR_FLAGS; CALC_N(r); CALC_Z(r); CALC_V(s,d,r); CALC_C_SUB(r)

// ADSP-218x constants (used only by the constant-operand ALU forms, 218x-only)
static const int32_t constants[] =
{
	0x0001, 0xfffe, 0x0002, 0xfffd, 0x0004, 0xfffb, 0x0008, 0xfff7,
	0x0010, 0xffef, 0x0020, 0xffdf, 0x0040, 0xffbf, 0x0080, 0xff7f,
	0x0100, 0xfeff, 0x0200, 0xfdff, 0x0400, 0xfbff, 0x0800, 0xf7ff,
	0x1000, 0xefff, 0x2000, 0xdfff, 0x4000, 0xbfff, 0x8000, 0x7fff
};

/*===========================================================================
    MSTAT -- must be called to change MSTAT
===========================================================================*/

static void update_mstat(adsp2115_t *a)
{
	if ((a->mstat ^ a->mstat_prev) & ADSP_MSTAT_BANK)
	{
		adsp_core temp = a->core;
		a->core = a->alt;
		a->alt = temp;
	}
	// on a 0->1 MSTAT_TIMER transition, (re)load the prescale divider from TSCALE so the timer
	// starts a fresh interval from the current TCOUNT (adsp2100.cpp update_mstat -> timer enable;
	// the cycle-based interval model is adapted from dcs.cpp's reset_timer)
	if (((a->mstat ^ a->mstat_prev) & ADSP_MSTAT_TIMER) && (a->mstat & ADSP_MSTAT_TIMER))
		a->timer_prescale = a->dm[ADSP2115_DM_TIMER_SCALE - ADSP_INTERNAL_DM_BASE] & 0xff;
	if (a->mstat & ADSP_MSTAT_STICKYV)
		a->astat_clear = ~(uint32_t)(ADSP_CFLAG | ADSP_NFLAG | ADSP_ZFLAG);
	else
		a->astat_clear = ~(uint32_t)(ADSP_CFLAG | ADSP_VFLAG | ADSP_NFLAG | ADSP_ZFLAG);
	a->mstat_prev = a->mstat;
}

/*===========================================================================
    SSTAT -- stack status register flag bits
===========================================================================*/

enum {
	SS_PC_EMPTY     = 0x01, SS_PC_OVER    = 0x02,
	SS_COUNT_EMPTY  = 0x04, SS_COUNT_OVER = 0x08,
	SS_STATUS_EMPTY = 0x10, SS_STATUS_OVER = 0x20,
	SS_LOOP_EMPTY   = 0x40, SS_LOOP_OVER  = 0x80
};

/*===========================================================================
    PC stack handlers
===========================================================================*/

static uint32_t pc_stack_top(adsp2115_t *a)
{
	return (a->pc_sp > 0) ? a->pc_stack[a->pc_sp - 1] : a->pc_stack[0];
}

static void pc_stack_push(adsp2115_t *a)
{
	if (a->pc_sp < 16) { a->pc_stack[a->pc_sp] = a->pc; a->pc_sp++; a->sstat &= ~SS_PC_EMPTY; }
	else a->sstat |= SS_PC_OVER;
}

static void pc_stack_push_val(adsp2115_t *a, uint32_t val)
{
	if (a->pc_sp < 16) { a->pc_stack[a->pc_sp] = val; a->pc_sp++; a->sstat &= ~SS_PC_EMPTY; }
	else a->sstat |= SS_PC_OVER;
}

static void pc_stack_pop(adsp2115_t *a)
{
	if (a->pc_sp > 0) { a->pc_sp--; if (a->pc_sp == 0) a->sstat |= SS_PC_EMPTY; }
	a->pc = a->pc_stack[a->pc_sp];
}

static uint32_t pc_stack_pop_val(adsp2115_t *a)
{
	if (a->pc_sp > 0) { a->pc_sp--; if (a->pc_sp == 0) a->sstat |= SS_PC_EMPTY; }
	return a->pc_stack[a->pc_sp];
}

/*===========================================================================
    CNTR stack handlers
===========================================================================*/

static void cntr_stack_push(adsp2115_t *a)
{
	if (a->cntr_sp < 4) { a->cntr_stack[a->cntr_sp] = a->cntr; a->cntr_sp++; a->sstat &= ~SS_COUNT_EMPTY; }
	else a->sstat |= SS_COUNT_OVER;
}

static void cntr_stack_pop(adsp2115_t *a)
{
	if (a->cntr_sp > 0) { a->cntr_sp--; if (a->cntr_sp == 0) a->sstat |= SS_COUNT_EMPTY; }
	a->cntr = a->cntr_stack[a->cntr_sp];
}

/*===========================================================================
    LOOP stack handlers
===========================================================================*/

static void loop_stack_push(adsp2115_t *a, uint32_t value)
{
	if (a->loop_sp < 4)
	{
		a->loop_stack[a->loop_sp] = value;
		a->loop_sp++;
		a->loop = value >> 4;
		a->loop_condition = value & 15;
		a->sstat &= ~SS_LOOP_EMPTY;
	}
	else a->sstat |= SS_LOOP_OVER;
}

static void loop_stack_pop(adsp2115_t *a)
{
	if (a->loop_sp > 0)
	{
		a->loop_sp--;
		if (a->loop_sp == 0)
		{
			a->loop = 0xffff;
			a->loop_condition = 0;
			a->sstat |= SS_LOOP_EMPTY;
		}
		else
		{
			a->loop = a->loop_stack[a->loop_sp - 1] >> 4;
			a->loop_condition = a->loop_stack[a->loop_sp - 1] & 15;
		}
	}
}

/*===========================================================================
    STAT stack handlers
===========================================================================*/

static void stat_stack_push(adsp2115_t *a)
{
	if (a->stat_sp < 4)
	{
		a->stat_stack[a->stat_sp][0] = (uint16_t)a->mstat;
		a->stat_stack[a->stat_sp][1] = (uint16_t)a->imask;
		a->stat_stack[a->stat_sp][2] = (uint16_t)a->astat;
		a->stat_sp++;
		a->sstat &= ~SS_STATUS_EMPTY;
	}
	else a->sstat |= SS_STATUS_OVER;
}

static void stat_stack_pop(adsp2115_t *a)
{
	if (a->stat_sp > 0) { a->stat_sp--; if (a->stat_sp == 0) a->sstat |= SS_STATUS_EMPTY; }
	a->mstat = a->stat_stack[a->stat_sp][0];
	update_mstat(a);
	a->imask = a->stat_stack[a->stat_sp][1];
	a->astat = a->stat_stack[a->stat_sp][2];
	check_irqs(a);
}

/*===========================================================================
    condition code checking
===========================================================================*/

static int slow_condition(adsp2115_t *a)
{
	if ((int32_t)--a->cntr > 0)
		return 1;
	else { cntr_stack_pop(a); return 0; }
}

#define CONDITION(c) (((c) != 14) ? (int)s_condition_table[((c) << 8) | a->astat] : slow_condition(a))

/*===========================================================================
    register writing
===========================================================================*/

static void update_i(adsp2115_t *a, int which)
{
	a->base[which] = a->i[which] & a->lmask[which];
}

static void update_l(adsp2115_t *a, int which)
{
	a->lmask[which] = s_mask_table[a->l[which] & 0x3fff];
	a->base[which] = a->i[which] & a->lmask[which];
}

static void write_reg0(adsp2115_t *a, int regnum, int32_t val)
{
	switch (regnum)
	{
		case 0x00: a->core.ax0.s = (int16_t)val; break;
		case 0x01: a->core.ax1.s = (int16_t)val; break;
		case 0x02: a->core.mx0.s = (int16_t)val; break;
		case 0x03: a->core.mx1.s = (int16_t)val; break;
		case 0x04: a->core.ay0.s = (int16_t)val; break;
		case 0x05: a->core.ay1.s = (int16_t)val; break;
		case 0x06: a->core.my0.s = (int16_t)val; break;
		case 0x07: a->core.my1.s = (int16_t)val; break;
		case 0x08: a->core.si.s = (int16_t)val; break;
		case 0x09: a->core.se.s = (int8_t)val; break;
		case 0x0a: a->core.ar.s = (int16_t)val; break;
		case 0x0b: a->core.mr.mrx.mr0.s = (int16_t)val; break;
		case 0x0c: a->core.mr.mrx.mr1.s = (int16_t)val; a->core.mr.mrx.mr2.s = (int16_t)((int16_t)val >> 15); break;
		case 0x0d: a->core.mr.mrx.mr2.s = (int8_t)val; break;
		case 0x0e: a->core.sr.srx.sr0.s = (int16_t)val; break;
		case 0x0f: a->core.sr.srx.sr1.s = (int16_t)val; break;
	}
}

static void write_reg1(adsp2115_t *a, int regnum, int32_t val)
{
	int index = regnum & 3;
	switch (regnum >> 2)
	{
		case 0: a->i[index] = (uint32_t)val & 0x3fff; update_i(a, index); break;
		case 1: a->m[index] = sext14(val); break;
		case 2: a->l[index] = (uint32_t)val & 0x3fff; update_l(a, index); break;
		case 3: break;  // 218x overlay registers: dropped for the 2115
	}
}

static void write_reg2(adsp2115_t *a, int regnum, int32_t val)
{
	int index = 4 + (regnum & 3);
	switch (regnum >> 2)
	{
		case 0: a->i[index] = (uint32_t)val & 0x3fff; update_i(a, index); break;
		case 1: a->m[index] = sext14(val); break;
		case 2: a->l[index] = (uint32_t)val & 0x3fff; update_l(a, index); break;
		case 3: break;  // invalid
	}
}

static void write_reg3(adsp2115_t *a, int regnum, int32_t val)
{
	switch (regnum)
	{
		case 0x00: a->astat = (uint32_t)val & 0x00ff; break;
		case 0x01: a->mstat = (uint32_t)val & ADSP2115_MSTAT_MASK; update_mstat(a); break;
		case 0x03: a->imask = (uint32_t)val & ADSP2115_IMASK_MASK; check_irqs(a); break;
		case 0x04: a->icntl = (uint32_t)val & 0x001f; check_irqs(a); break;
		case 0x05: cntr_stack_push(a); a->cntr = (uint32_t)val & 0x3fff; break;
		case 0x06: a->core.sb.s = (int16_t)sext5(val); break;
		case 0x07: a->px = (uint8_t)val; break;
		// TX0 / TX1 register writes: hand the transmit to the board's sound_tx_callback (MAME's
		// sport_tx devcb). The board arms the clocked SPORT1 autobuffer from the TX1 (port 1) write.
		case 0x09: if (a->sport_tx) a->sport_tx(a->sport_tx_ctx, 0, (uint32_t)val); break;
		case 0x0b: if (a->sport_tx) a->sport_tx(a->sport_tx_ctx, 1, (uint32_t)val); break;
		case 0x0c:
			// IFC -- interrupt force/clear (adsp2100.cpp write_reg3 case 0x0c, 2101-family branch)
			if (OPBIT(val, 1)) a->irq_latch[ADSP2115_IRQ0] = 0;
			if (OPBIT(val, 2)) a->irq_latch[ADSP2115_IRQ1] = 0;
			if (OPBIT(val, 3)) a->irq_latch[ADSP2115_SPORT0_RX] = 0;
			if (OPBIT(val, 4)) a->irq_latch[ADSP2115_SPORT0_TX] = 0;
			if (OPBIT(val, 5)) a->irq_latch[ADSP2115_IRQ2] = 0;
			if (OPBIT(val, 7)) a->irq_latch[ADSP2115_IRQ0] = 1;
			if (OPBIT(val, 8)) a->irq_latch[ADSP2115_IRQ1] = 1;
			if (OPBIT(val, 9)) a->irq_latch[ADSP2115_SPORT0_RX] = 1;
			if (OPBIT(val, 10)) a->irq_latch[ADSP2115_SPORT0_TX] = 1;
			if (OPBIT(val, 11)) a->irq_latch[ADSP2115_IRQ2] = 1;
			check_irqs(a);
			break;
		case 0x0d: a->cntr = (uint32_t)val & 0x3fff; break;
		case 0x0f: pc_stack_push_val(a, (uint32_t)val & 0x3fff); break;
		default: break;  // invalid register
	}
}

/*===========================================================================
    register reading
===========================================================================*/

static int32_t read_reg0(adsp2115_t *a, int regnum) { return *a->read0_ptr[regnum]; }
static int32_t read_reg1(adsp2115_t *a, int regnum) { return (int32_t)*a->read1_ptr[regnum]; }
static int32_t read_reg2(adsp2115_t *a, int regnum) { return (int32_t)*a->read2_ptr[regnum]; }

static int32_t read_reg3(adsp2115_t *a, int regnum)
{
	switch (regnum)
	{
		case 0x00: return (int32_t)a->astat;
		case 0x01: return (int32_t)a->mstat;
		case 0x02: return (int32_t)a->sstat;
		case 0x03: return (int32_t)a->imask;
		case 0x04: return (int32_t)a->icntl;
		case 0x05: return (int32_t)a->cntr;
		case 0x06: return a->core.sb.s;
		case 0x07: return (int32_t)a->px;
		// 0x08 / 0x0a (SPORT RX) are Task 3
		case 0x0f: return (int32_t)pc_stack_pop_val(a);
		default:   return 0;
	}
}

/*===========================================================================
    Modulus addressing logic
===========================================================================*/

static void modify_address(adsp2115_t *a, uint32_t ireg, uint32_t mreg)
{
	uint32_t base = a->base[ireg];
	uint32_t i = a->i[ireg];
	uint32_t l = a->l[ireg];

	i = (i + (uint32_t)a->m[mreg]) & 0x3fff;
	if (i < base) i += l;
	else if (i >= base + l) i -= l;
	a->i[ireg] = i;
}

/*===========================================================================
    Data / program memory accessors with DAG post-modify
===========================================================================*/

static void data_write_dag1(adsp2115_t *a, uint32_t op, int32_t val)
{
	uint32_t ireg = OPBITS(op, 2, 2);
	uint32_t mreg = OPBITS(op, 0, 2);
	uint32_t base = a->base[ireg];
	uint32_t i = a->i[ireg];
	uint32_t l = a->l[ireg];

	if (a->mstat & ADSP_MSTAT_REVERSE)
		data_write(a, s_reverse_table[i & 0x3fff], (uint16_t)val);
	else
		data_write(a, i, (uint16_t)val);

	i = (i + (uint32_t)a->m[mreg]) & 0x3fff;
	if (i < base) i += l;
	else if (i >= base + l) i -= l;
	a->i[ireg] = i;
}

static uint32_t data_read_dag1(adsp2115_t *a, uint32_t op)
{
	uint32_t ireg = OPBITS(op, 2, 2);
	uint32_t mreg = OPBITS(op, 0, 2);
	uint32_t base = a->base[ireg];
	uint32_t i = a->i[ireg];
	uint32_t l = a->l[ireg];
	uint32_t res;

	if (a->mstat & ADSP_MSTAT_REVERSE)
		res = data_read(a, s_reverse_table[i & 0x3fff]);
	else
		res = data_read(a, i);

	i = (i + (uint32_t)a->m[mreg]) & 0x3fff;
	if (i < base) i += l;
	else if (i >= base + l) i -= l;
	a->i[ireg] = i;
	return res;
}

static void data_write_dag2(adsp2115_t *a, uint32_t op, int32_t val)
{
	uint32_t ireg = 4 + OPBITS(op, 2, 2);
	uint32_t mreg = 4 + OPBITS(op, 0, 2);
	uint32_t base = a->base[ireg];
	uint32_t i = a->i[ireg];
	uint32_t l = a->l[ireg];

	data_write(a, i, (uint16_t)val);

	i = (i + (uint32_t)a->m[mreg]) & 0x3fff;
	if (i < base) i += l;
	else if (i >= base + l) i -= l;
	a->i[ireg] = i;
}

static uint32_t data_read_dag2(adsp2115_t *a, uint32_t op)
{
	uint32_t ireg = 4 + OPBITS(op, 2, 2);
	uint32_t mreg = 4 + OPBITS(op, 0, 2);
	uint32_t base = a->base[ireg];
	uint32_t i = a->i[ireg];
	uint32_t l = a->l[ireg];
	uint32_t res = data_read(a, i);

	i = (i + (uint32_t)a->m[mreg]) & 0x3fff;
	if (i < base) i += l;
	else if (i >= base + l) i -= l;
	a->i[ireg] = i;
	return res;
}

static void pgm_write_dag2(adsp2115_t *a, uint32_t op, int32_t val)
{
	uint32_t ireg = 4 + OPBITS(op, 2, 2);
	uint32_t mreg = 4 + OPBITS(op, 0, 2);
	uint32_t base = a->base[ireg];
	uint32_t i = a->i[ireg];
	uint32_t l = a->l[ireg];

	program_write(a, i, ((uint32_t)val << 8) | a->px);

	i = (i + (uint32_t)a->m[mreg]) & 0x3fff;
	if (i < base) i += l;
	else if (i >= base + l) i -= l;
	a->i[ireg] = i;
}

static uint32_t pgm_read_dag2(adsp2115_t *a, uint32_t op)
{
	uint32_t ireg = 4 + OPBITS(op, 2, 2);
	uint32_t mreg = 4 + OPBITS(op, 0, 2);
	uint32_t base = a->base[ireg];
	uint32_t i = a->i[ireg];
	uint32_t l = a->l[ireg];
	uint32_t res = program_read(a, i);

	a->px = (uint8_t)res;
	res >>= 8;

	i = (i + (uint32_t)a->m[mreg]) & 0x3fff;
	if (i < base) i += l;
	else if (i >= base + l) i -= l;
	a->i[ireg] = i;
	return res;
}

/*===========================================================================
    operand register reads (the MAME pointer-table dereferences)
===========================================================================*/

#define ALU_GETXREG_UNSIGNED(x) (*(uint16_t *)a->alu_xregs[x])
#define ALU_GETYREG_UNSIGNED(y) (*(uint16_t *)a->alu_yregs[y])

#define MAC_GETXREG_UNSIGNED(x) (*(uint16_t *)a->mac_xregs[x])
#define MAC_GETXREG_SIGNED(x)   (*( int16_t *)a->mac_xregs[x])
#define MAC_GETYREG_UNSIGNED(y) (*(uint16_t *)a->mac_yregs[y])
#define MAC_GETYREG_SIGNED(y)   (*( int16_t *)a->mac_yregs[y])

#define SHIFT_GETXREG_UNSIGNED(x) (*(uint16_t *)a->shift_xregs[x])
#define SHIFT_GETXREG_SIGNED(x)   (*( int16_t *)a->shift_xregs[x])

// the 16x16 multiply with the fractional/integer left shift, taken through uint32_t so the
// (signed) overflow and the shift-of-negative are both defined; identical bits to MAME's int32.
static inline int32_t mac_product(int32_t x, int32_t y, int sh)
{
	return (int32_t)(((uint32_t)x * (uint32_t)y) << sh);
}

/*===========================================================================
    ALU operations (result in AR)
===========================================================================*/

static void alu_op_ar(adsp2115_t *a, uint32_t op)
{
	int32_t xop = OPBITS(op, 8, 3);
	int32_t yop = OPBITS(op, 11, 2);
	int32_t res;

	switch (OPBITS(op, 13, 4))
	{
		case 0x00: res = ALU_GETYREG_UNSIGNED(yop); CALC_NZ(res); break;
		case 0x01: yop = ALU_GETYREG_UNSIGNED(yop); res = yop + 1; CALC_NZ(res);
			if (yop == 0x7fff) SET_V; else if (yop == 0xffff) SET_C; break;
		case 0x02: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			yop += GET_C >> 3; res = xop + yop; CALC_NZVC(xop, yop, res); break;
		case 0x03: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			res = xop + yop; CALC_NZVC(xop, yop, res); break;
		case 0x04: res = ALU_GETYREG_UNSIGNED(yop) ^ 0xffff; CALC_NZ(res); break;
		case 0x05: yop = ALU_GETYREG_UNSIGNED(yop); res = -yop; CALC_NZ(res);
			if (yop == 0x8000) SET_V;
			if (yop == 0x0000) SET_C;
			break;
		case 0x06: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			res = xop - yop + (GET_C >> 3) - 1; CALC_NZVC_SUB(xop, yop, res); break;
		case 0x07: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			res = xop - yop; CALC_NZVC_SUB(xop, yop, res); break;
		case 0x08: yop = ALU_GETYREG_UNSIGNED(yop); res = yop - 1; CALC_NZ(res);
			if (yop == 0x8000) SET_V; else if (yop == 0x0000) SET_C; break;
		case 0x09: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			res = yop - xop; CALC_NZVC_SUB(yop, xop, res); break;
		case 0x0a: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			res = yop - xop + (GET_C >> 3) - 1; CALC_NZVC_SUB(yop, xop, res); break;
		case 0x0b: res = ALU_GETXREG_UNSIGNED(xop) ^ 0xffff; CALC_NZ(res); break;
		case 0x0c: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			res = xop & yop; CALC_NZ(res); break;
		case 0x0d: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			res = xop | yop; CALC_NZ(res); break;
		case 0x0e: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			res = xop ^ yop; CALC_NZ(res); break;
		case 0x0f: xop = ALU_GETXREG_UNSIGNED(xop); res = (xop & 0x8000) ? -xop : xop;
			CLR_FLAGS; CLR_S; if (xop == 0) SET_Z; if (xop == 0x8000) { SET_N; SET_V; }
			if (xop & 0x8000) SET_S;
			break;
		default: res = 0; break;
	}

	if ((a->mstat & ADSP_MSTAT_SATURATE) && GET_V) res = GET_C ? -32768 : 32767;
	a->core.ar.u = (uint16_t)res;
}

/*===========================================================================
    ALU operations (result in AR, constant yop) -- 218x-only
===========================================================================*/

static void alu_op_ar_const(adsp2115_t *a, uint32_t op)
{
	int32_t xop = OPBITS(op, 8, 3);
	int32_t yop = constants[OPBITS(op, 5, 3) | (OPBITS(op, 11, 2) << 3)];
	int32_t res;

	switch (OPBITS(op, 13, 4))
	{
		case 0x00: res = yop; CALC_NZ(res); break;
		case 0x01: res = yop + 1; CALC_NZ(res);
			if (yop == 0x7fff) SET_V; else if (yop == 0xffff) SET_C; break;
		case 0x02: xop = ALU_GETXREG_UNSIGNED(xop); yop += GET_C >> 3; res = xop + yop; CALC_NZVC(xop, yop, res); break;
		case 0x03: xop = ALU_GETXREG_UNSIGNED(xop); res = xop + yop; CALC_NZVC(xop, yop, res); break;
		case 0x04: res = yop ^ 0xffff; CALC_NZ(res); break;
		case 0x05: res = -yop; CALC_NZ(res); if (yop == 0x8000) SET_V; if (yop == 0x0000) SET_C; break;
		case 0x06: xop = ALU_GETXREG_UNSIGNED(xop); res = xop - yop + (GET_C >> 3) - 1; CALC_NZVC_SUB(xop, yop, res); break;
		case 0x07: xop = ALU_GETXREG_UNSIGNED(xop); res = xop - yop; CALC_NZVC_SUB(xop, yop, res); break;
		case 0x08: res = yop - 1; CALC_NZ(res); if (yop == 0x8000) SET_V; else if (yop == 0x0000) SET_C; break;
		case 0x09: xop = ALU_GETXREG_UNSIGNED(xop); res = yop - xop; CALC_NZVC_SUB(yop, xop, res); break;
		case 0x0a: xop = ALU_GETXREG_UNSIGNED(xop); res = yop - xop + (GET_C >> 3) - 1; CALC_NZVC_SUB(yop, xop, res); break;
		case 0x0b: res = ALU_GETXREG_UNSIGNED(xop) ^ 0xffff; CALC_NZ(res); break;
		case 0x0c: xop = ALU_GETXREG_UNSIGNED(xop); res = xop & yop; CALC_NZ(res); break;
		case 0x0d: xop = ALU_GETXREG_UNSIGNED(xop); res = xop | yop; CALC_NZ(res); break;
		case 0x0e: xop = ALU_GETXREG_UNSIGNED(xop); res = xop ^ yop; CALC_NZ(res); break;
		case 0x0f: xop = ALU_GETXREG_UNSIGNED(xop); res = (xop & 0x8000) ? -xop : xop;
			CLR_FLAGS; CLR_S; if (xop == 0) SET_Z; if (xop == 0x8000) { SET_N; SET_V; }
			if (xop & 0x8000) SET_S;
			break;
		default: res = 0; break;
	}

	if ((a->mstat & ADSP_MSTAT_SATURATE) && GET_V) res = GET_C ? -32768 : 32767;
	a->core.ar.u = (uint16_t)res;
}

/*===========================================================================
    ALU operations (result in AF)
===========================================================================*/

static void alu_op_af(adsp2115_t *a, uint32_t op)
{
	int32_t xop = OPBITS(op, 8, 3);
	int32_t yop = OPBITS(op, 11, 2);
	int32_t res;

	switch (OPBITS(op, 13, 4))
	{
		case 0x00: res = ALU_GETYREG_UNSIGNED(yop); CALC_NZ(res); break;
		case 0x01: yop = ALU_GETYREG_UNSIGNED(yop); res = yop + 1; CALC_NZ(res);
			if (yop == 0x7fff) SET_V; else if (yop == 0xffff) SET_C; break;
		case 0x02: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			yop += GET_C >> 3; res = xop + yop; CALC_NZVC(xop, yop, res); break;
		case 0x03: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			res = xop + yop; CALC_NZVC(xop, yop, res); break;
		case 0x04: res = ALU_GETYREG_UNSIGNED(yop) ^ 0xffff; CALC_NZ(res); break;
		case 0x05: yop = ALU_GETYREG_UNSIGNED(yop); res = -yop; CALC_NZ(res);
			if (yop == 0x8000) SET_V;
			if (yop == 0x0000) SET_C;
			break;
		case 0x06: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			res = xop - yop + (GET_C >> 3) - 1; CALC_NZVC_SUB(xop, yop, res); break;
		case 0x07: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			res = xop - yop; CALC_NZVC_SUB(xop, yop, res); break;
		case 0x08: yop = ALU_GETYREG_UNSIGNED(yop); res = yop - 1; CALC_NZ(res);
			if (yop == 0x8000) SET_V; else if (yop == 0x0000) SET_C; break;
		case 0x09: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			res = yop - xop; CALC_NZVC_SUB(yop, xop, res); break;
		case 0x0a: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			res = yop - xop + (GET_C >> 3) - 1; CALC_NZVC_SUB(yop, xop, res); break;
		case 0x0b: res = ALU_GETXREG_UNSIGNED(xop) ^ 0xffff; CALC_NZ(res); break;
		case 0x0c: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			res = xop & yop; CALC_NZ(res); break;
		case 0x0d: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			res = xop | yop; CALC_NZ(res); break;
		case 0x0e: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			res = xop ^ yop; CALC_NZ(res); break;
		case 0x0f: xop = ALU_GETXREG_UNSIGNED(xop); res = (xop & 0x8000) ? -xop : xop;
			CLR_FLAGS; CLR_S; if (xop == 0) SET_Z; if (xop == 0x8000) { SET_N; SET_V; }
			if (xop & 0x8000) SET_S;
			break;
		default: res = 0; break;
	}

	a->core.af.u = (uint16_t)res;
}

/*===========================================================================
    ALU operations (result in AF, constant yop) -- 218x-only
===========================================================================*/

static void alu_op_af_const(adsp2115_t *a, uint32_t op)
{
	int32_t xop = OPBITS(op, 8, 3);
	int32_t yop = constants[OPBITS(op, 5, 3) | (OPBITS(op, 11, 2) << 3)];
	int32_t res;

	switch (OPBITS(op, 13, 4))
	{
		case 0x00: res = yop; CALC_NZ(res); break;
		case 0x01: res = yop + 1; CALC_NZ(res);
			if (yop == 0x7fff) SET_V; else if (yop == 0xffff) SET_C; break;
		case 0x02: xop = ALU_GETXREG_UNSIGNED(xop); yop += GET_C >> 3; res = xop + yop; CALC_NZVC(xop, yop, res); break;
		case 0x03: xop = ALU_GETXREG_UNSIGNED(xop); res = xop + yop; CALC_NZVC(xop, yop, res); break;
		case 0x04: res = yop ^ 0xffff; CALC_NZ(res); break;
		case 0x05: res = -yop; CALC_NZ(res); if (yop == 0x8000) SET_V; if (yop == 0x0000) SET_C; break;
		case 0x06: xop = ALU_GETXREG_UNSIGNED(xop); res = xop - yop + (GET_C >> 3) - 1; CALC_NZVC_SUB(xop, yop, res); break;
		case 0x07: xop = ALU_GETXREG_UNSIGNED(xop); res = xop - yop; CALC_NZVC_SUB(xop, yop, res); break;
		case 0x08: res = yop - 1; CALC_NZ(res); if (yop == 0x8000) SET_V; else if (yop == 0x0000) SET_C; break;
		case 0x09: xop = ALU_GETXREG_UNSIGNED(xop); res = yop - xop; CALC_NZVC_SUB(yop, xop, res); break;
		case 0x0a: xop = ALU_GETXREG_UNSIGNED(xop); res = yop - xop + (GET_C >> 3) - 1; CALC_NZVC_SUB(yop, xop, res); break;
		case 0x0b: res = ALU_GETXREG_UNSIGNED(xop) ^ 0xffff; CALC_NZ(res); break;
		case 0x0c: xop = ALU_GETXREG_UNSIGNED(xop); res = xop & yop; CALC_NZ(res); break;
		case 0x0d: xop = ALU_GETXREG_UNSIGNED(xop); res = xop | yop; CALC_NZ(res); break;
		case 0x0e: xop = ALU_GETXREG_UNSIGNED(xop); res = xop ^ yop; CALC_NZ(res); break;
		case 0x0f: xop = ALU_GETXREG_UNSIGNED(xop); res = (xop & 0x8000) ? -xop : xop;
			CLR_FLAGS; CLR_S; if (xop == 0) SET_Z; if (xop == 0x8000) { SET_N; SET_V; }
			if (xop & 0x8000) SET_S;
			break;
		default: res = 0; break;
	}

	a->core.af.u = (uint16_t)res;
}

/*===========================================================================
    ALU operations (no result) -- 218x-only
===========================================================================*/

static void alu_op_none(adsp2115_t *a, uint32_t op)
{
	int32_t xop = OPBITS(op, 8, 3);
	int32_t yop = OPBITS(op, 11, 2);
	int32_t res;

	switch (OPBITS(op, 13, 4))
	{
		case 0x00: res = ALU_GETYREG_UNSIGNED(yop); CALC_NZ(res); break;
		case 0x01: yop = ALU_GETYREG_UNSIGNED(yop); res = yop + 1; CALC_NZ(res);
			if (yop == 0x7fff) SET_V; else if (yop == 0xffff) SET_C; break;
		case 0x02: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			yop += GET_C >> 3; res = xop + yop; CALC_NZVC(xop, yop, res); break;
		case 0x03: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			res = xop + yop; CALC_NZVC(xop, yop, res); break;
		case 0x04: res = ALU_GETYREG_UNSIGNED(yop) ^ 0xffff; CALC_NZ(res); break;
		case 0x05: yop = ALU_GETYREG_UNSIGNED(yop); res = -yop; CALC_NZ(res);
			if (yop == 0x8000) SET_V;
			if (yop == 0x0000) SET_C;
			break;
		case 0x06: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			res = xop - yop + (GET_C >> 3) - 1; CALC_NZVC_SUB(xop, yop, res); break;
		case 0x07: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			res = xop - yop; CALC_NZVC_SUB(xop, yop, res); break;
		case 0x08: yop = ALU_GETYREG_UNSIGNED(yop); res = yop - 1; CALC_NZ(res);
			if (yop == 0x8000) SET_V; else if (yop == 0x0000) SET_C; break;
		case 0x09: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			res = yop - xop; CALC_NZVC_SUB(yop, xop, res); break;
		case 0x0a: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			res = yop - xop + (GET_C >> 3) - 1; CALC_NZVC_SUB(yop, xop, res); break;
		case 0x0b: res = ALU_GETXREG_UNSIGNED(xop) ^ 0xffff; CALC_NZ(res); break;
		case 0x0c: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			res = xop & yop; CALC_NZ(res); break;
		case 0x0d: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			res = xop | yop; CALC_NZ(res); break;
		case 0x0e: xop = ALU_GETXREG_UNSIGNED(xop); yop = ALU_GETYREG_UNSIGNED(yop);
			res = xop ^ yop; CALC_NZ(res); break;
		case 0x0f: xop = ALU_GETXREG_UNSIGNED(xop); res = (xop & 0x8000) ? -xop : xop;
			CLR_FLAGS; CLR_S; if (xop == 0) SET_Z; if (xop == 0x8000) { SET_N; SET_V; }
			if (xop & 0x8000) SET_S;
			break;
		default: res = 0; break;
	}
	(void)res;
}

/*===========================================================================
    MAC operations -- the four forms. temp holds the 32-bit product-shifted; res the 40-bit
    accumulate. MV is set when the top 9 bits of res are neither all-0 nor all-1.
===========================================================================*/

static void mac_finish_mr(adsp2115_t *a, int64_t res)
{
	int32_t top = (int32_t)((res >> 31) & 0x1ff);
	CLR_MV;
	if (top != 0x000 && top != 0x1ff) SET_MV;
	a->core.mr.mr = (uint64_t)res;
}

static int64_t mac_round(int64_t res, int32_t temp)
{
	temp &= 0xffff;
	res += 0x8000;
	if (temp == 0x8000) res &= ~(int64_t)0x10000;
	return res;
}

static void mac_op_mr(adsp2115_t *a, uint32_t op)
{
	int shift = (a->mstat & ADSP_MSTAT_INTEGER) ? 0 : 1;
	int32_t xop = OPBITS(op, 8, 3);
	int32_t yop = OPBITS(op, 11, 2);
	int32_t temp;
	int64_t res;

	switch (OPBITS(op, 13, 4))
	{
		case 0x00: return;
		case 0x01: xop = MAC_GETXREG_SIGNED(xop); yop = MAC_GETYREG_SIGNED(yop);
			temp = mac_product(xop, yop, shift); res = mac_round((int64_t)temp, temp); break;
		case 0x02: xop = MAC_GETXREG_SIGNED(xop); yop = MAC_GETYREG_SIGNED(yop);
			temp = mac_product(xop, yop, shift); res = mac_round((int64_t)a->core.mr.mr + temp, temp); break;
		case 0x03: xop = MAC_GETXREG_SIGNED(xop); yop = MAC_GETYREG_SIGNED(yop);
			temp = mac_product(xop, yop, shift); res = mac_round((int64_t)a->core.mr.mr - temp, temp); break;
		case 0x04: xop = MAC_GETXREG_SIGNED(xop); yop = MAC_GETYREG_SIGNED(yop);
			temp = mac_product(xop, yop, shift); res = (int64_t)temp; break;
		case 0x05: xop = MAC_GETXREG_SIGNED(xop); yop = MAC_GETYREG_UNSIGNED(yop);
			temp = mac_product(xop, yop, shift); res = (int64_t)temp; break;
		case 0x06: xop = MAC_GETXREG_UNSIGNED(xop); yop = MAC_GETYREG_SIGNED(yop);
			temp = mac_product(xop, yop, shift); res = (int64_t)temp; break;
		case 0x07: xop = MAC_GETXREG_UNSIGNED(xop); yop = MAC_GETYREG_UNSIGNED(yop);
			temp = mac_product(xop, yop, shift); res = (int64_t)temp; break;
		case 0x08: xop = MAC_GETXREG_SIGNED(xop); yop = MAC_GETYREG_SIGNED(yop);
			temp = mac_product(xop, yop, shift); res = (int64_t)a->core.mr.mr + temp; break;
		case 0x09: xop = MAC_GETXREG_SIGNED(xop); yop = MAC_GETYREG_UNSIGNED(yop);
			temp = mac_product(xop, yop, shift); res = (int64_t)a->core.mr.mr + temp; break;
		case 0x0a: xop = MAC_GETXREG_UNSIGNED(xop); yop = MAC_GETYREG_SIGNED(yop);
			temp = mac_product(xop, yop, shift); res = (int64_t)a->core.mr.mr + temp; break;
		case 0x0b: xop = MAC_GETXREG_UNSIGNED(xop); yop = MAC_GETYREG_UNSIGNED(yop);
			temp = mac_product(xop, yop, shift); res = (int64_t)a->core.mr.mr + temp; break;
		case 0x0c: xop = MAC_GETXREG_SIGNED(xop); yop = MAC_GETYREG_SIGNED(yop);
			temp = mac_product(xop, yop, shift); res = (int64_t)a->core.mr.mr - temp; break;
		case 0x0d: xop = MAC_GETXREG_SIGNED(xop); yop = MAC_GETYREG_UNSIGNED(yop);
			temp = mac_product(xop, yop, shift); res = (int64_t)a->core.mr.mr - temp; break;
		case 0x0e: xop = MAC_GETXREG_UNSIGNED(xop); yop = MAC_GETYREG_SIGNED(yop);
			temp = mac_product(xop, yop, shift); res = (int64_t)a->core.mr.mr - temp; break;
		case 0x0f: xop = MAC_GETXREG_UNSIGNED(xop); yop = MAC_GETYREG_UNSIGNED(yop);
			temp = mac_product(xop, yop, shift); res = (int64_t)a->core.mr.mr - temp; break;
		default: res = 0; break;
	}
	mac_finish_mr(a, res);
}

static void mac_op_mr_xop(adsp2115_t *a, uint32_t op)  // 218x-only (squaring)
{
	int shift = (a->mstat & ADSP_MSTAT_INTEGER) ? 0 : 1;
	int32_t xop = OPBITS(op, 8, 3);
	int32_t temp;
	int64_t res;

	switch (OPBITS(op, 13, 4))
	{
		case 0x00: return;
		case 0x01: xop = MAC_GETXREG_SIGNED(xop); temp = mac_product(xop, xop, shift); res = mac_round((int64_t)temp, temp); break;
		case 0x02: xop = MAC_GETXREG_SIGNED(xop); temp = mac_product(xop, xop, shift); res = mac_round((int64_t)a->core.mr.mr + temp, temp); break;
		case 0x03: xop = MAC_GETXREG_SIGNED(xop); temp = mac_product(xop, xop, shift); res = mac_round((int64_t)a->core.mr.mr - temp, temp); break;
		case 0x04: case 0x05: xop = MAC_GETXREG_SIGNED(xop); temp = mac_product(xop, xop, shift); res = (int64_t)temp; break;
		case 0x06: case 0x07: xop = MAC_GETXREG_UNSIGNED(xop); temp = mac_product(xop, xop, shift); res = (int64_t)temp; break;
		case 0x08: case 0x09: xop = MAC_GETXREG_SIGNED(xop); temp = mac_product(xop, xop, shift); res = (int64_t)a->core.mr.mr + temp; break;
		case 0x0a: case 0x0b: xop = MAC_GETXREG_UNSIGNED(xop); temp = mac_product(xop, xop, shift); res = (int64_t)a->core.mr.mr + temp; break;
		case 0x0c: case 0x0d: xop = MAC_GETXREG_SIGNED(xop); temp = mac_product(xop, xop, shift); res = (int64_t)a->core.mr.mr - temp; break;
		case 0x0e: case 0x0f: xop = MAC_GETXREG_UNSIGNED(xop); temp = mac_product(xop, xop, shift); res = (int64_t)a->core.mr.mr - temp; break;
		default: res = 0; break;
	}
	mac_finish_mr(a, res);
}

static void mac_op_mf(adsp2115_t *a, uint32_t op)
{
	int shift = (a->mstat & ADSP_MSTAT_INTEGER) ? 0 : 1;
	int32_t xop = OPBITS(op, 8, 3);
	int32_t yop = OPBITS(op, 11, 2);
	int32_t temp;
	int64_t res;

	switch (OPBITS(op, 13, 4))
	{
		case 0x00: return;
		case 0x01: xop = MAC_GETXREG_SIGNED(xop); yop = MAC_GETYREG_SIGNED(yop);
			temp = mac_product(xop, yop, shift); res = mac_round((int64_t)temp, temp); break;
		case 0x02: xop = MAC_GETXREG_SIGNED(xop); yop = MAC_GETYREG_SIGNED(yop);
			temp = mac_product(xop, yop, shift); res = mac_round((int64_t)a->core.mr.mr + temp, temp); break;
		case 0x03: xop = MAC_GETXREG_SIGNED(xop); yop = MAC_GETYREG_SIGNED(yop);
			temp = mac_product(xop, yop, shift); res = mac_round((int64_t)a->core.mr.mr - temp, temp); break;
		case 0x04: xop = MAC_GETXREG_SIGNED(xop); yop = MAC_GETYREG_SIGNED(yop);
			temp = mac_product(xop, yop, shift); res = (int64_t)temp; break;
		case 0x05: xop = MAC_GETXREG_SIGNED(xop); yop = MAC_GETYREG_UNSIGNED(yop);
			temp = mac_product(xop, yop, shift); res = (int64_t)temp; break;
		case 0x06: xop = MAC_GETXREG_UNSIGNED(xop); yop = MAC_GETYREG_SIGNED(yop);
			temp = mac_product(xop, yop, shift); res = (int64_t)temp; break;
		case 0x07: xop = MAC_GETXREG_UNSIGNED(xop); yop = MAC_GETYREG_UNSIGNED(yop);
			temp = mac_product(xop, yop, shift); res = (int64_t)temp; break;
		case 0x08: xop = MAC_GETXREG_SIGNED(xop); yop = MAC_GETYREG_SIGNED(yop);
			temp = mac_product(xop, yop, shift); res = (int64_t)a->core.mr.mr + temp; break;
		case 0x09: xop = MAC_GETXREG_SIGNED(xop); yop = MAC_GETYREG_UNSIGNED(yop);
			temp = mac_product(xop, yop, shift); res = (int64_t)a->core.mr.mr + temp; break;
		case 0x0a: xop = MAC_GETXREG_UNSIGNED(xop); yop = MAC_GETYREG_SIGNED(yop);
			temp = mac_product(xop, yop, shift); res = (int64_t)a->core.mr.mr + temp; break;
		case 0x0b: xop = MAC_GETXREG_UNSIGNED(xop); yop = MAC_GETYREG_UNSIGNED(yop);
			temp = mac_product(xop, yop, shift); res = (int64_t)a->core.mr.mr + temp; break;
		case 0x0c: xop = MAC_GETXREG_SIGNED(xop); yop = MAC_GETYREG_SIGNED(yop);
			temp = mac_product(xop, yop, shift); res = (int64_t)a->core.mr.mr - temp; break;
		case 0x0d: xop = MAC_GETXREG_SIGNED(xop); yop = MAC_GETYREG_UNSIGNED(yop);
			temp = mac_product(xop, yop, shift); res = (int64_t)a->core.mr.mr - temp; break;
		case 0x0e: xop = MAC_GETXREG_UNSIGNED(xop); yop = MAC_GETYREG_SIGNED(yop);
			temp = mac_product(xop, yop, shift); res = (int64_t)a->core.mr.mr - temp; break;
		case 0x0f: xop = MAC_GETXREG_UNSIGNED(xop); yop = MAC_GETYREG_UNSIGNED(yop);
			temp = mac_product(xop, yop, shift); res = (int64_t)a->core.mr.mr - temp; break;
		default: res = 0; break;
	}
	a->core.mf.u = (uint16_t)((uint32_t)res >> 16);
}

static void mac_op_mf_xop(adsp2115_t *a, uint32_t op)  // 218x-only (squaring)
{
	int shift = (a->mstat & ADSP_MSTAT_INTEGER) ? 0 : 1;
	int32_t xop = OPBITS(op, 8, 3);
	int32_t temp;
	int64_t res;

	switch (OPBITS(op, 13, 4))
	{
		case 0x00: return;
		case 0x01: xop = MAC_GETXREG_SIGNED(xop); temp = mac_product(xop, xop, shift); res = mac_round((int64_t)temp, temp); break;
		case 0x02: xop = MAC_GETXREG_SIGNED(xop); temp = mac_product(xop, xop, shift); res = mac_round((int64_t)a->core.mr.mr + temp, temp); break;
		case 0x03: xop = MAC_GETXREG_SIGNED(xop); temp = mac_product(xop, xop, shift); res = mac_round((int64_t)a->core.mr.mr - temp, temp); break;
		case 0x04: case 0x05: xop = MAC_GETXREG_SIGNED(xop); temp = mac_product(xop, xop, shift); res = (int64_t)temp; break;
		case 0x06: case 0x07: xop = MAC_GETXREG_UNSIGNED(xop); temp = mac_product(xop, xop, shift); res = (int64_t)temp; break;
		case 0x08: case 0x09: xop = MAC_GETXREG_SIGNED(xop); temp = mac_product(xop, xop, shift); res = (int64_t)a->core.mr.mr + temp; break;
		case 0x0a: case 0x0b: xop = MAC_GETXREG_UNSIGNED(xop); temp = mac_product(xop, xop, shift); res = (int64_t)a->core.mr.mr + temp; break;
		case 0x0c: case 0x0d: xop = MAC_GETXREG_SIGNED(xop); temp = mac_product(xop, xop, shift); res = (int64_t)a->core.mr.mr - temp; break;
		case 0x0e: case 0x0f: xop = MAC_GETXREG_UNSIGNED(xop); temp = mac_product(xop, xop, shift); res = (int64_t)a->core.mr.mr - temp; break;
		default: res = 0; break;
	}
	a->core.mf.u = (uint16_t)((uint32_t)res >> 16);
}

/*===========================================================================
    SHIFT operations (result in SR/SE/SB)
===========================================================================*/

// allow_exp is 1 for the register-operand shift (which implements the EXP/EXPADJ family) and 0
// for the immediate-operand shift, whose MAME body stops at NORM -- matching 2100ops.hxx.
static void shift_common(adsp2115_t *a, uint32_t op, int8_t sc, int allow_exp)
{
	int32_t xop = OPBITS(op, 8, 3);
	uint32_t res;

	switch (OPBITS(op, 11, 4))
	{
		case 0x00:  // LSHIFT (HI)
			xop = (int32_t)((uint32_t)SHIFT_GETXREG_UNSIGNED(xop) << 16);
			if (sc > 0) res = (sc < 32) ? (uint32_t)SHL32(xop, sc) : 0;
			else res = (sc > -32) ? ((uint32_t)xop >> -sc) : 0;
			a->core.sr.sr = res; break;
		case 0x01:  // LSHIFT (HI, OR)
			xop = (int32_t)((uint32_t)SHIFT_GETXREG_UNSIGNED(xop) << 16);
			if (sc > 0) res = (sc < 32) ? (uint32_t)SHL32(xop, sc) : 0;
			else res = (sc > -32) ? ((uint32_t)xop >> -sc) : 0;
			a->core.sr.sr |= res; break;
		case 0x02:  // LSHIFT (LO)
			xop = SHIFT_GETXREG_UNSIGNED(xop);
			if (sc > 0) res = (sc < 32) ? (uint32_t)SHL32(xop, sc) : 0;
			else res = (sc > -32) ? ((uint32_t)xop >> -sc) : 0;
			a->core.sr.sr = res; break;
		case 0x03:  // LSHIFT (LO, OR)
			xop = SHIFT_GETXREG_UNSIGNED(xop);
			if (sc > 0) res = (sc < 32) ? (uint32_t)SHL32(xop, sc) : 0;
			else res = (sc > -32) ? ((uint32_t)xop >> -sc) : 0;
			a->core.sr.sr |= res; break;
		case 0x04:  // ASHIFT (HI)
			xop = (int32_t)((uint32_t)SHIFT_GETXREG_SIGNED(xop) << 16);
			if (sc > 0) res = (sc < 32) ? (uint32_t)SHL32(xop, sc) : 0;
			else res = (uint32_t)((sc > -32) ? (xop >> -sc) : (xop >> 31));
			a->core.sr.sr = res; break;
		case 0x05:  // ASHIFT (HI, OR)
			xop = (int32_t)((uint32_t)SHIFT_GETXREG_SIGNED(xop) << 16);
			if (sc > 0) res = (sc < 32) ? (uint32_t)SHL32(xop, sc) : 0;
			else res = (uint32_t)((sc > -32) ? (xop >> -sc) : (xop >> 31));
			a->core.sr.sr |= res; break;
		case 0x06:  // ASHIFT (LO)
			xop = SHIFT_GETXREG_SIGNED(xop);
			if (sc > 0) res = (sc < 32) ? (uint32_t)SHL32(xop, sc) : 0;
			else res = (uint32_t)((sc > -32) ? (xop >> -sc) : (xop >> 31));
			a->core.sr.sr = res; break;
		case 0x07:  // ASHIFT (LO, OR)
			xop = SHIFT_GETXREG_SIGNED(xop);
			if (sc > 0) res = (sc < 32) ? (uint32_t)SHL32(xop, sc) : 0;
			else res = (uint32_t)((sc > -32) ? (xop >> -sc) : (xop >> 31));
			a->core.sr.sr |= res; break;
		case 0x08:  // NORM (HI)
			xop = (int32_t)((uint32_t)SHIFT_GETXREG_SIGNED(xop) << 16);
			if (sc > 0) {
				uint32_t t = ((uint32_t)xop >> 1) | ((uint32_t)(a->astat & ADSP_CFLAG) << 28);
				res = (uint32_t)((int32_t)t >> (sc - 1));
			} else res = (sc > -32) ? (uint32_t)SHL32(xop, -sc) : 0;
			a->core.sr.sr = res; break;
		case 0x09:  // NORM (HI, OR)
			xop = (int32_t)((uint32_t)SHIFT_GETXREG_SIGNED(xop) << 16);
			if (sc > 0) {
				uint32_t t = ((uint32_t)xop >> 1) | ((uint32_t)(a->astat & ADSP_CFLAG) << 28);
				res = (uint32_t)((int32_t)t >> (sc - 1));
			} else res = (sc > -32) ? (uint32_t)SHL32(xop, -sc) : 0;
			a->core.sr.sr |= res; break;
		case 0x0a:  // NORM (LO)
			xop = SHIFT_GETXREG_UNSIGNED(xop);
			if (sc > 0) res = (sc < 32) ? ((uint32_t)xop >> sc) : 0;
			else res = (sc > -32) ? (uint32_t)SHL32(xop, -sc) : 0;
			a->core.sr.sr = res; break;
		case 0x0b:  // NORM (LO, OR)
			xop = SHIFT_GETXREG_UNSIGNED(xop);
			if (sc > 0) res = (sc < 32) ? ((uint32_t)xop >> sc) : 0;
			else res = (sc > -32) ? (uint32_t)SHL32(xop, -sc) : 0;
			a->core.sr.sr |= res; break;
		case 0x0c:  // EXP (HI)
			if (!allow_exp) break;
			xop = SHIFT_GETXREG_SIGNED(xop);
			if (xop < 0) { SET_SS; res = (uint32_t)(adsp_clo32((uint32_t)xop) - 16 - 1); }
			else { CLR_SS; res = (uint32_t)(adsp_clz32((uint32_t)xop) - 16 - 1); }
			a->core.se.s = (int16_t)(-(int32_t)res); break;
		case 0x0d:  // EXP (HIX)
			if (!allow_exp) break;
			xop = SHIFT_GETXREG_SIGNED(xop);
			if (GET_V) {
				a->core.se.s = 1;
				if (xop < 0) CLR_SS; else SET_SS;
			} else {
				if (xop < 0) { SET_SS; res = (uint32_t)(adsp_clo32((uint32_t)xop) - 16 - 1); }
				else { CLR_SS; res = (uint32_t)(adsp_clz32((uint32_t)xop) - 16 - 1); }
				a->core.se.s = (int16_t)(-(int32_t)res);
			}
			break;
		case 0x0e:  // EXP (LO)
			if (!allow_exp) break;
			if (a->core.se.s == -15) {
				xop = SHIFT_GETXREG_SIGNED(xop);
				res = (uint32_t)(adsp_clz32((uint32_t)((GET_SS ? ~xop : xop) & 0xffff)) - 1);
				a->core.se.s = (int16_t)(-(int32_t)res);
			}
			break;
		case 0x0f:  // EXPADJ
			if (!allow_exp) break;
			xop = SHIFT_GETXREG_SIGNED(xop);
			res = (uint32_t)(adsp_clz32((uint32_t)((xop < 0) ? ~xop : xop)) - 16 - 1);
			if ((int32_t)res < -a->core.sb.s)
				a->core.sb.s = (int16_t)(-(int32_t)res);
			break;
	}
}

static void shift_op(adsp2115_t *a, uint32_t op)      { shift_common(a, op, (int8_t)a->core.se.s, 1); }
static void shift_op_imm(adsp2115_t *a, uint32_t op)  { shift_common(a, op, (int8_t)op, 0); }
