/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * Per-CPU data. One CPU for now: wasm_pcpu points at CPU 0's pcpu. With
 * SMP each CPU is a wasm instance of its own, and this becomes a wasm
 * global, as unkernel's "current".
 */

#ifndef	_MACHINE_PCPU_H_
#define	_MACHINE_PCPU_H_

#define	PCPU_MD_FIELDS							\
	struct pmap *pc_curpmap;					\
	void	*pc_kwcpu;	/* this CPU's struct kw_cpu */		\
	uint64_t pc_clock;						\
	char	__pad[232]

#ifdef _KERNEL

struct pcpu;
extern struct pcpu *wasm_pcpu;

static inline struct pcpu *
get_pcpu(void)
{
	return (wasm_pcpu);
}

static inline struct thread *
get_curthread(void)
{
	return (*(struct thread **)(void *)wasm_pcpu);
}

#define	curthread get_curthread()

#define	PCPU_GET(member)	(get_pcpu()->pc_ ## member)
#define	PCPU_ADD(member, value)	(get_pcpu()->pc_ ## member += (value))
#define	PCPU_PTR(member)	(&get_pcpu()->pc_ ## member)
#define	PCPU_SET(member,value)	(get_pcpu()->pc_ ## member = (value))

#endif	/* _KERNEL */

#endif	/* !_MACHINE_PCPU_H_ */
