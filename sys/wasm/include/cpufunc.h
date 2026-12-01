/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * Interrupts on wasm are polled: the host sets bits in wasm_host_irqs and
 * the kernel looks at them at poll points. "Disabling interrupts" clears a
 * per-CPU flag that the poll points check.
 */

#ifndef _MACHINE_CPUFUNC_H_
#define	_MACHINE_CPUFUNC_H_

static __inline void
breakpoint(void)
{
	__builtin_debugtrap();
}

#ifdef _KERNEL

extern int wasm_intr_enabled;

static __inline register_t
intr_disable(void)
{
	register_t s = wasm_intr_enabled;

	wasm_intr_enabled = 0;
	__atomic_signal_fence(__ATOMIC_SEQ_CST);
	return (s);
}

static __inline void
intr_restore(register_t s)
{
	__atomic_signal_fence(__ATOMIC_SEQ_CST);
	wasm_intr_enabled = (int)s;
}

static __inline void
intr_enable(void)
{
	__atomic_signal_fence(__ATOMIC_SEQ_CST);
	wasm_intr_enabled = 1;
}

/*
 * Nothing interrupts a running kernel thread: the clock and the host's
 * interrupts are taken at poll points. A kernel loop that never sleeps
 * would never reach one, so time (ticks) would stand still and nothing
 * else would run. CPU_POLL_HINT() marks frequent MI points where an
 * interrupt may arrive (a sleep mutex release, the end of the outermost
 * critical section), and every WASM_POLL_HINT_PERIOD-th of those with
 * interrupts enabled polls. Only those count: a loop whose every 64th
 * hint fell where interrupts are off (a spin lock's release) would
 * otherwise never poll.
 */
#define	WASM_POLL_HINT_PERIOD	64
extern u_int wasm_poll_hint_count;
void	wasm_poll_irqs(void);

static __inline void
wasm_poll_hint(void)
{
	if (wasm_intr_enabled && __predict_false((++wasm_poll_hint_count &
	    (WASM_POLL_HINT_PERIOD - 1)) == 0))
		wasm_poll_irqs();
}
#define	CPU_POLL_HINT()	wasm_poll_hint()

#endif	/* _KERNEL */
#endif	/* _MACHINE_CPUFUNC_H_ */
