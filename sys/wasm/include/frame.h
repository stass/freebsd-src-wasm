/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * The trap frame of a user thread is kwemu's register file (struct
 * kw_regs in unkernel's kw_emu.h), so kw_run() reads and writes it in
 * place; the assertions below pin its layout. The field names follow
 * arm64's trapframe where they mean the same thing, to keep arm64's
 * register code close to its source. Unlike arm64, the FP/SIMD registers
 * live here (tf_v), not in the pcb, and tf_spsr holds NZCV only: kwemu
 * requires the other bits to be zero.
 */

#ifndef	_MACHINE_FRAME_H_
#define	_MACHINE_FRAME_H_

#ifndef LOCORE

#include <sys/signal.h>
#include <sys/ucontext.h>

struct trapframe {
	uint64_t tf_x[31];	/* x0-x30; x30 is the link register */
	uint64_t tf_sp;		/* SP_EL0 */
	uint64_t tf_elr;	/* PC */
	uint32_t tf_spsr;	/* PSTATE.NZCV in bits 31..28 */
	uint32_t tf_fpcr;
	uint32_t tf_fpsr;
	uint32_t tf_pad;
	uint64_t tf_tpidr;	/* TPIDR_EL0 */
	__uint128_t tf_v[32];	/* q0-q31 */
	/* Kernel-only state after the kwemu register file. */
	uint64_t tf_esr;	/* kwemu event kind of the last trap */
	uint64_t tf_far;	/* fault address of the last trap */
	uint64_t tf_flags;
#define	TF_USER		0x1	/* a trap from user mode (kw_run) */
} __aligned(16);

#define	tf_lr	tf_x[30]

/* The kwemu register file comes first, as struct kw_regs lays it out. */
_Static_assert(__offsetof(struct trapframe, tf_sp) == 248, "kw_regs.sp");
_Static_assert(__offsetof(struct trapframe, tf_elr) == 256, "kw_regs.pc");
_Static_assert(__offsetof(struct trapframe, tf_spsr) == 264, "kw_regs.nzcv");
_Static_assert(__offsetof(struct trapframe, tf_fpcr) == 268, "kw_regs.fpcr");
_Static_assert(__offsetof(struct trapframe, tf_fpsr) == 272, "kw_regs.fpsr");
_Static_assert(__offsetof(struct trapframe, tf_tpidr) == 280,
    "kw_regs.tpidr_el0");
_Static_assert(__offsetof(struct trapframe, tf_v) == 288, "kw_regs.v");
_Static_assert(__offsetof(struct trapframe, tf_esr) == 800, "sizeof(kw_regs)");

/*
 * Signal frame, pushed onto the user stack.
 */
struct sigframe {
	siginfo_t	sf_si;		/* actual saved siginfo */
	ucontext_t	sf_uc;		/* actual saved ucontext */
};

/*
 * There is no fixed frame layout, other than to be 16-byte aligned.
 */
struct frame {
	int dummy;
};

#endif /* !LOCORE */

#endif /* !_MACHINE_FRAME_H_ */
