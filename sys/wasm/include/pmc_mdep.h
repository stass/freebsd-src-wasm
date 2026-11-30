/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 */

#ifndef _MACHINE_PMC_MDEP_H_
#define	_MACHINE_PMC_MDEP_H_

/* No hardware performance counters on wasm. */

union pmc_md_op_pmcallocate {
	uint64_t		__pad[4];
};

#define	PMCLOG_READADDR		PMCLOG_READ64
#define	PMCLOG_EMITADDR		PMCLOG_EMIT64

#ifdef	_KERNEL
union pmc_md_pmc {
	uint64_t		__pad;
};

#define	PMC_IN_KERNEL_STACK(va)	kstack_contains(curthread, (va), sizeof(va))
#define	PMC_IN_KERNEL(va)	INKERNEL((va))
#define	PMC_IN_USERSPACE(va)	((va) <= VM_MAXUSER_ADDRESS)
#define	PMC_TRAPFRAME_TO_PC(TF)	((TF)->tf_elr)
#define	PMC_TRAPFRAME_TO_FP(TF)	((TF)->tf_x[29])
#endif /* _KERNEL */

#endif /* !_MACHINE_PMC_MDEP_H_ */
