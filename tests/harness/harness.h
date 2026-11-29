/* harness.h: what a C file linked into the test harness (tests/harness/harness.c) uses. */
#ifndef HARNESS_H
#define HARNESS_H

#include "recomp.h"

/* Registers fn as the recompiled function at addr, for recomp_lookup; typically called from
 * a constructor in the linked file. Registering an address again replaces its function. */
void harness_register(uint32_t addr, recomp_fn fn);

/* Registers fn under name for "recomp" mode, where a case's "fn" line selects it. name must
 * outlive the process (a string literal). Registering a name again replaces its function. */
void harness_register_named(const char *name, recomp_fn fn);

/* Registers pc as a host-switch point of kind (RT_SWITCH_*), for rt_switch_kind; typically
 * called from a constructor in the linked file. Registering a pc again replaces its kind. */
void harness_register_switch(uint32_t pc, int kind);

/* Registers the basic block at addr with cost cycles, for rt_block_cost (the interpreter's
 * block charging; Task 4). A linked file registers every block of the functions it runs in the
 * interpreter, so the interpreter charges them exactly as the generated code's RT_COST does.
 * An address not registered costs 0 (the interpreter then charges one instruction at a time, as
 * for code outside any recompiled function). Registering an address again replaces its cost. */
void harness_register_block(uint32_t addr, uint32_t cost);

#endif
