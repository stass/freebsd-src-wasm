/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 */

#ifndef _MACHINE_CPU_H_
#define	_MACHINE_CPU_H_

#ifndef LOCORE
#include <machine/atomic.h>
#include <machine/cpufunc.h>
#include <machine/frame.h>
#endif

#define	TRAPF_PC(tfp)		((tfp)->tf_elr)
#define	TRAPF_USERMODE(tfp)	(((tfp)->tf_flags & TF_USER) != 0)

#define	cpu_getstack(td)	((td)->td_frame->tf_sp)
#define	cpu_setstack(td, sp)	((td)->td_frame->tf_sp = (sp))
/*
 * A spin wait is a poll point: with polled interrupts, whatever the loop
 * waits for may need a timer or a host interrupt to happen.
 */
#define	cpu_spinwait()		wasm_spinwait()
#define	cpu_lock_delay()	DELAY(1)

#ifdef _KERNEL
#ifndef LOCORE

void	cpu_halt(void) __dead2;
void	cpu_reset(void) __dead2;
void	fork_trampoline(void);
void	wasm_spinwait(void);
int	cpu_est_clockrate(int cpu_id, uint64_t *rate);

/* Nanoseconds of the host's monotonic clock. */
uint64_t wasm_monotonic_ns(void);

static __inline uint64_t
get_cyclecount(void)
{
	return (wasm_monotonic_ns());
}

#endif /* !LOCORE */
#endif /* _KERNEL */

#endif /* !_MACHINE_CPU_H_ */
