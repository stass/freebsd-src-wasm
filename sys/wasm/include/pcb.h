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
	vm_offset_t	pcb_onfault;	/* unused: uaccess walks page tables */
};

#ifdef _KERNEL
void	makectx(struct trapframe *tf, struct pcb *pcb);
int	savectx(struct pcb *pcb) __returns_twice;
#endif

#endif /* !LOCORE */

#endif /* !_MACHINE_PCB_H_ */
