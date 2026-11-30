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

#endif	/* _KERNEL */
#endif	/* _MACHINE_CPUFUNC_H_ */
