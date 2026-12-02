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
	/*
	 * The channel of the last park point this kernel thread passed: the
	 * sleep a park cycle may end (park.c). (k) kwparkd reads it while
	 * the thread sleeps.
	 */
	const void *md_parkchan;
	/*
	 * A call that a park cycle restarts (park.c, <sys/kpark.h>).
	 * (*) kwparkd sets it under the thread lock while the thread sleeps;
	 * the thread clears it at syscall entry.
	 */
	int	md_parkcut;		/* (*) kwparkd cut a sleep of this call */
	int	md_parkrestart;		/* (k) the call returns ERESTART for it */
	int	md_parkrestarted;	/* (k) this call is such a restart */
	register_t md_parksvc;		/* (k) the svc to restart, or 0 */
	sbintime_t md_parkdeadline;	/* (k) its deadline (KPARK_DEADLINE()) */
};

struct mdproc {
	uint64_t md_reserved[3];
};

#endif /* !LOCORE */

/* struct kinfo_proc's size, as on arm64 (the user ABI). */
#define	KINFO_PROC_SIZE	1088

#endif /* !_MACHINE_PROC_H_ */
