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
#ifdef __wasm__
#include <machine/kpark.h>
#else
#define	KPARK_DEADLINE(td, sbtp)	do { (void)(td); (void)(sbtp); } while (0)
#define	KPARK_RESTART(td)		((void)(td), false)
#define	KPARK_RESTARTED(td)		((void)(td), false)
#endif
#endif /* _KERNEL */

#endif /* !_SYS_KPARK_H_ */
