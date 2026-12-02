/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 */

#ifndef _SYS_KPARK_H_
#define	_SYS_KPARK_H_

#ifdef _KERNEL
/*
 * Park-and-resume cycles (the wasm port's machine snapshots) cut every
 * interruptible sleep of a user thread with ERESTART, and the call runs
 * again from its svc once the thread has parked and resumed. The calls
 * that turn ERESTART into EINTR, so that a relative timeout does not
 * start over, restart after a cycle all the same, with the deadline they
 * had:
 *
 *	asbt = <the absolute uptime deadline of the timeout>;
 *	KPARK_DEADLINE(td, &asbt);
 *	...sleep until asbt...
 *	if (error == ERESTART && !KPARK_RESTART(td))
 *		error = EINTR;
 *
 * KPARK_DEADLINE() keeps the call's deadline, and gives the first one
 * back to the call's restarted run. KPARK_RESTART() is true when a cycle
 * cut the sleep. KPARK_RESTARTED() is true in the restarted run, for a
 * call that must not repeat what it did before it slept. A signal
 * handler that runs before the restart ends the call with EINTR instead,
 * as it would have without the cycle. The callers of such a call pass
 * ERESTART up as they would any error; one that cannot (sigwait() puts
 * its error in the return value) turns it into EINTR. On other
 * architectures the hooks do nothing.
 */

/*
 * Kernel threads park at a park point, one in each loop, where the thread
 * holds no lock and nothing on its stack is linked anywhere. A cycle wakes
 * a sleeping kernel thread without cause, or ends the wait of an interrupt
 * thread; its loop finds no work and comes round to the point, where it
 * would otherwise sleep:
 *
 *	if (KPARK_PENDING()) {
 *		<drop the loop's lock>;
 *		KPARK_POINT(fn, arg);
 *		<take it again>;
 *		continue;
 *	}
 *	...sleep...
 *
 * A parked thread does not return from KPARK_POINT(): after the cycle it
 * starts afresh in fn(arg), which enters the loop again, so a loop local
 * that carries state from one round to the next is lost. When no cycle
 * runs, KPARK_POINT() returns at once. A thread that idles as an
 * interrupt thread does (TD_SET_IWAIT) parks instead with
 * KPARK_POINT_LOCKED(), under the thread lock it would set IWAIT under,
 * so that no wakeup is lost between its test for work and its park;
 * whoever ends its idle wait may also wake it from its park, and it then
 * starts afresh, finds its work and parks again. On other architectures
 * KPARK_PENDING() is false and the points are empty.
 */
#ifdef __wasm__
#include <machine/kpark.h>
#else
#define	KPARK_DEADLINE(td, sbtp)	do { (void)(td); (void)(sbtp); } while (0)
#define	KPARK_RESTART(td)		((void)(td), false)
#define	KPARK_RESTARTED(td)		((void)(td), false)
#define	KPARK_PENDING()			false
#define	KPARK_POINT(fn, arg)		do { (void)(fn); (void)(arg); } while (0)
#define	KPARK_POINT_LOCKED(fn, arg)	KPARK_POINT(fn, arg)
#endif
#endif /* _KERNEL */

#endif /* !_SYS_KPARK_H_ */
