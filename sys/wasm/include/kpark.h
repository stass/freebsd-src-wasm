/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 */

#ifndef	_MACHINE_KPARK_H_
#define	_MACHINE_KPARK_H_

/* The calls a park cycle restarts (park.c); <sys/kpark.h> has the rules. */
struct thread;
bool	kpark_restart(struct thread *td);

#define	KPARK_DEADLINE(td, sbtp) do {					\
	if ((td)->td_md.md_parkrestarted)				\
		*(sbtp) = (td)->td_md.md_parkdeadline;			\
	else								\
		(td)->td_md.md_parkdeadline = *(sbtp);			\
} while (0)
#define	KPARK_RESTART(td)	kpark_restart(td)
#define	KPARK_RESTARTED(td)	((td)->td_md.md_parkrestarted != 0)

/* The park points of kernel threads (park.c). */
struct cv;
struct lock_object;
extern u_int wasm_park_kthreads;
void	kpark_sleep(const void *chan, struct lock_object *lock,
	    void (*fn)(void *), void *arg);
void	kpark_cv_wait(struct cv *cvp, struct lock_object *lock,
	    void (*fn)(void *), void *arg);
void	kpark_iwait(void (*fn)(void *), void *arg);

#define	KPARK_PENDING()							\
	__predict_false(*(volatile u_int *)&wasm_park_kthreads != 0)
/* A sleep's point runs each time: it marks the sleep kwparkd may end. */
#define	KPARK_MSLEEP(chan, lock, fn, arg)				\
	kpark_sleep((chan), &(lock)->lock_object, (fn), (arg))
#define	KPARK_TSLEEP(chan, fn, arg)					\
	kpark_sleep((chan), NULL, (fn), (arg))
#define	KPARK_CV_WAIT(cvp, lock, fn, arg)				\
	kpark_cv_wait((cvp), &(lock)->lock_object, (fn), (arg))
#define	KPARK_IWAIT(fn, arg) do {					\
	if (KPARK_PENDING())						\
		kpark_iwait((fn), (arg));				\
} while (0)

#endif /* !_MACHINE_KPARK_H_ */
