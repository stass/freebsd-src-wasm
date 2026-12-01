/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * Kernel context of a thread. A thread's kernel stack is a JSPI-suspended
 * wasm stack held by the host, and its user registers are in its trap
 * frame, so the pcb holds no register state.
 */

#ifndef	_MACHINE_PCB_H_
#define	_MACHINE_PCB_H_

#ifndef LOCORE

struct trapframe;

struct pcb {
	uint64_t	pcb_flags;
#define	PCB_STARTED	0x1	/* the host has a wasm stack for it */
	/*
	 * What a new or parked thread runs (park.c): fork_exit(pcb_func,
	 * pcb_arg, td_frame) for a user thread; pcb_kfunc(pcb_arg) for a
	 * kernel thread, which has no pcb_func. The kernel thread's function
	 * takes one argument, so it is not called through fork_exit()'s
	 * two-argument callout type.
	 */
	void		(*pcb_func)(void *, struct trapframe *);
	void		(*pcb_kfunc)(void *);
	void		*pcb_arg;
	vm_offset_t	pcb_onfault;	/* unused: uaccess walks page tables */
};

#ifdef _KERNEL
void	makectx(struct trapframe *tf, struct pcb *pcb);
int	savectx(struct pcb *pcb) __returns_twice;
#endif

#endif /* !LOCORE */

#endif /* !_MACHINE_PCB_H_ */
