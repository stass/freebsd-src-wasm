/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 */

#ifndef	_MACHINE_PROC_H_
#define	_MACHINE_PROC_H_

#ifndef LOCORE

struct mdthread {
	int	md_spinlock_count;	/* (k) */
	register_t md_saved_intr;	/* (k) interrupt flag before spinlock */
	int	md_parked;		/* (t) parked by park.c */
};

struct mdproc {
	uint64_t md_reserved[3];
};

#endif /* !LOCORE */

/* struct kinfo_proc's size, as on arm64 (the user ABI). */
#define	KINFO_PROC_SIZE	1088

#endif /* !_MACHINE_PROC_H_ */
