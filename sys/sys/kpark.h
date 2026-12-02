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
 * Kernel threads park at a park point, one in each loop: right before the
 * sleep (or interrupt thread's wait) the loop idles in, where the thread
 * holds no lock but the sleep's and nothing on its stack is linked
 * anywhere:
 *
 *	while (<no work>) {
 *		KPARK_MSLEEP(chan, &mtx, fn, arg);
 *		msleep(chan, &mtx, pri, wmesg, timo);
 *	}
 *
 * While a cycle asks for it, the thread parks there instead of sleeping:
 * it sleeps on chan as a parked thread, having dropped the lock, and does
 * not return. When woken, by the wakeup() that would have ended its sleep
 * or at the end of the cycle, it starts afresh in fn(arg), which enters
 * the loop again; it serves whatever work woke it and parks again. A loop
 * local that carries state from one round to the next is lost, and setup
 * before the loop runs again unless fn skips it. Otherwise the point
 * returns with the lock still held. Either way it marks chan as the sleep
 * a cycle may end: a cycle ends that sleep without cause, and the loop
 * comes round to its point. It ends no sleep of the thread on another
 * channel, but any sleep on chan, so another sleep of the loop on chan
 * needs a point of its own. A wakeup from a waker that does not hold the
 * lock can come between the loop's test for work and its park: the
 * sleep's timeout would have caught it, but the park sees it only at the
 * end of the cycle.
 * KPARK_TSLEEP() is the point before a sleep without a lock,
 * KPARK_CV_WAIT() before a wait on a condition variable. Under a sleepable
 * lock (sx, rwlock) a wakeup that comes while the point drops the lock is
 * seen only when the sleep that follows times out, so such a point comes
 * before a timed sleep. A thread that idles as an interrupt thread does
 * (TD_SET_IWAIT) parks instead with KPARK_IWAIT(), under the thread lock
 * it would set IWAIT under, so that no wakeup is lost between its test for
 * work and its park; whoever ends its idle wait also wakes it from its
 * park. On other architectures the points are empty.
 */
#ifdef __wasm__
#include <machine/kpark.h>
#else
#define	KPARK_DEADLINE(td, sbtp)	do { (void)(td); (void)(sbtp); } while (0)
#define	KPARK_RESTART(td)		((void)(td), false)
#define	KPARK_RESTARTED(td)		((void)(td), false)
#define	KPARK_MSLEEP(chan, lock, fn, arg) do {				\
	(void)(chan); (void)(lock); (void)(fn); (void)(arg);		\
} while (0)
#define	KPARK_TSLEEP(chan, fn, arg)	KPARK_MSLEEP(chan, NULL, fn, arg)
#define	KPARK_CV_WAIT(cvp, lock, fn, arg) KPARK_MSLEEP(cvp, lock, fn, arg)
#define	KPARK_IWAIT(fn, arg)		KPARK_MSLEEP(NULL, NULL, fn, arg)
#endif
#endif /* _KERNEL */

#endif /* !_SYS_KPARK_H_ */
