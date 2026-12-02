/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * Parking threads, after the design of park.c in unkernel's Linux port.
 * The engine's stacks cannot be saved, so for a machine snapshot every
 * thread's whole continuation must be in memory: every thread must be
 * parked.
 *
 * A parked thread is a thread that has not started. To park, a thread
 * stores its continuation in its pcb as fork does for a new thread,
 * clears PCB_STARTED and waits as an interrupt thread does (TD_SET_IWAIT,
 * mi_switch()), never to return. Unparking makes it runnable, and that is
 * all: cpu_switch() finds it not started and has the host start it on a
 * new stack, where ret_from_fork, wasm_thread_start() and fork_exit() run
 * the continuation. fork_exit() does what the end of mi_switch() would
 * have done; a thread that switched out under its thread lock arrives
 * with the spin count of 1 and the critical section a new thread has.
 *
 * User threads park at the head of the loop in wasm_user_mode(), where
 * they hold nothing and their state is the trap frame, td_ast and the
 * proc; the continuation is an empty callout and then wasm_user_mode().
 * kwparkd runs the cycles. It sets wasm_park_users, which the loop tests,
 * and once a tick, until every user thread has parked or PARK_TIMEOUT
 * has passed, aborts the interruptible sleeps of the others with ERESTART
 * as thread_single() does: the call returns ERESTART, the thread parks at
 * the loop head, and after the cycle the call runs again from its svc.
 * One CPU is assumed: no user thread runs while kwparkd does, and each
 * reaches the loop head within a slice of running. Then kwparkd unparks
 * them all.
 *
 * With machdep.park.kernel set, the cycle goes on to the kernel threads
 * once every user thread has parked. They park at their loops' park
 * points (<sys/kpark.h>) while wasm_park_kthreads is set: a thread that
 * idles in a sleep parks on that sleep's channel, so that whatever would
 * have ended the sleep ends the park, and an interrupt thread or softclock
 * parks where it would wait for its interrupt. kwparkd brings each to its
 * point by ending that idle sleep or wait without cause, the sleep with
 * sleepq_remove() (sleepq_abort() is for interruptible sleeps only); the
 * loop finds no work and comes round. It ends no other sleep: a thread
 * sleeping anywhere else is left to come round by itself. Then kwparkd
 * parks itself, and the idle thread runs: in cpu_idle() it waits until no
 * thread but itself has PCB_STARTED, kwblk has no request in flight and
 * no device interrupt is pending, the consistent point. There it takes
 * the snapshot, if the cycle is one (snapshot.c), and wakes kwparkd alone,
 * which does what a snapshot or a restore needs and unparks the rest.
 * Anything may wake a parked kernel thread meanwhile; it starts afresh,
 * serves its work and parks again.
 *
 * A cycle fails when a user thread does not park in time: a stopped or
 * traced process (its threads are suspended inside ast()), an
 * uninterruptible sleep, a vfork child that does not exec (it parks only
 * once it has released its parent, which waits uninterruptibly in
 * ast_vfork()). The failure names the first such thread as
 * "comm[pid]:wmesg"; so does a kernel thread that does not come to its
 * park point in time.
 *
 * sysctl machdep.park.request asks for a cycle, and the host's
 * WASM_IRQ_SNAPSHOT for a snapshot cycle (snapshot.c); the other nodes of
 * machdep.park report how the last one went and count the threads parked
 * and resumed.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/condvar.h>
#include <sys/kernel.h>
#include <sys/kthread.h>
#include <sys/mount.h>
#include <sys/limits.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/priv.h>
#include <sys/proc.h>
#include <sys/sched.h>
#include <sys/signalvar.h>
#include <sys/sleepqueue.h>
#include <sys/sx.h>
#include <sys/syscall.h>
#include <sys/sysctl.h>
#include <sys/vnode.h>

#include <machine/armreg.h>
#include <machine/frame.h>
#include <machine/kpark.h>
#include <machine/md_var.h>
#include <machine/pcb.h>
#include <machine/wasm.h>

#ifdef SMP
#error "park.c assumes one CPU: no user thread may run while kwparkd does"
#endif

/*
 * How long a cycle waits for the user threads to park, for the kernel
 * threads, and at the point.
 */
#define	PARK_TIMEOUT	(2 * SBT_1S)
/* Pending host interrupts that stop the point: all but the snapshot's. */
#define	PARK_DEVICE_IRQS						\
	~((1u << WASM_IRQ_SNAPSHOT) | (1u << WASM_IRQ_DROP_CACHES))

/* Set while a cycle parks user threads; wasm_user_mode() tests it. */
u_int wasm_park_users;
/* Set while a cycle parks kernel threads; KPARK_PENDING() tests it. */
u_int wasm_park_kthreads;
/* Set while kwparkd waits parked for the idle thread's check. */
u_int wasm_park_point;
/*
 * machdep.park.kernel: cycles park the kernel threads too and reach the
 * point, as a snapshot needs; 0 parks the user threads alone, to tell a
 * user blocker from a kernel one.
 */
static int park_kernel = 1;

/*
 * The cycles: requested and ended (the request handler and kwparkd
 * sleep on park_req), and how the last one went. kwparkd stores the
 * results before park_done, which readers poll without the lock.
 */
static struct mtx park_mtx;
MTX_SYSINIT(wasm_park, &park_mtx, "kwpark", MTX_DEF);
static u_int park_req;			/* (m) cycles requested */
static u_int park_done;			/* (m) cycles ended; read unlocked */
static int park_result;			/* (m) errno of the last cycle */
static u_int park_users;		/* (m) threads it parked */
static u_int park_usecs;		/* (m) its time */
static u_int park_kthreads;		/* (m) kernel threads it parked */
static u_int park_points;		/* (m) cycles that reached the point */
static bool park_snap_req;		/* (m) the next cycle is a snapshot */
static bool park_sync_req;		/* (m) it syncs first */
static char park_blocker[MAXCOMLEN + 32] = "-"; /* (m) what failed it */

/*
 * The cycle in progress. kwparkd's own park loses its stack, so what it
 * carries over the point is here; only kwparkd and, while kwparkd is
 * parked, the idle thread touch it.
 */
static struct {
	u_int		req;		/* the request it ends */
	sbintime_t	start;
	int		kernel;		/* park_kernel when it started */
	bool		snapshot;	/* the host asked for a snapshot */
	bool		sync;		/* and for a sync first */
	bool		snapped;	/* the host took it at the point */
	bool		restored;	/* this is a restore of it */
	sbintime_t	point_start;	/* when kwparkd parked itself */
	int		error;
	char		blocker[sizeof(park_blocker)];
	char		others[1024];	/* kernel threads not parked */
} park_cyc;
static struct thread *kwparkd_td;

/* Totals over all cycles. */
static u_int park_parked;		/* (a) threads parked */
static u_int park_resumed;		/* (a) threads resumed */

/* kwblk: a request is in flight or waits; NULL without kwblk. */
bool (*wasm_block_busy)(void);
/* kwvirtio: a queue has a buffer in flight; NULL without kwvirtio. */
bool (*wasm_virtio_busy)(void);

/* The continuation of a parked user thread: wasm_user_mode() follows. */
static void
park_resume_user(void *arg __unused, struct trapframe *frame __unused)
{
	atomic_add_int(&park_resumed, 1);
}

/*
 * Make td, the current thread, locked, a parked thread: once it switches
 * out it waits to start afresh in its continuation, func through
 * fork_exit() for a user thread, kfunc(arg) for a kernel thread.
 */
static void
park_prepare(struct thread *td, void (*func)(void *, struct trapframe *),
    void (*kfunc)(void *), void *arg)
{
	struct pcb *pcb;

	THREAD_LOCK_ASSERT(td, MA_OWNED);
	pcb = td->td_pcb;
	pcb->pcb_func = func;
	pcb->pcb_kfunc = kfunc;
	pcb->pcb_arg = arg;
	pcb->pcb_flags &= ~PCB_STARTED;
	td->td_md.md_parked = 1;
}

/* Park td, the current thread, locked, to wait until unparked. */
static void __dead2
park_thread(struct thread *td, void (*func)(void *, struct trapframe *),
    void (*kfunc)(void *), void *arg)
{
	park_prepare(td, func, kfunc, arg);
	TD_SET_IWAIT(td);
	mi_switch(SW_VOL | SWT_IWAIT);
	panic("park_thread: a parked thread returned");
}

/*
 * Park td, the current user thread, at the head of the wasm_user_mode()
 * loop while a cycle asks for it. A vfork child parks only once it has
 * released its parent (P_PPWAIT is cleared by the child itself).
 */
void
wasm_park_user(struct thread *td)
{
	if ((td->td_proc->p_flag & P_PPWAIT) != 0)
		return;
	KASSERT(td->td_critnest == 0 && td->td_locks == 0 &&
	    td->td_md.md_spinlock_count == 0,
	    ("wasm_park_user: %p holds a lock or a critical section", td));
	thread_lock(td);
	/* kwparkd clears the flag before it unparks anyone. */
	if (atomic_load_acq_int(&wasm_park_users) == 0) {
		thread_unlock(td);
		return;
	}
	atomic_add_int(&park_parked, 1);
	park_thread(td, park_resume_user, NULL, NULL);
}

/*
 * Check that td, the current kernel thread, may park: it holds nothing
 * but the spin lock it parks under. A thread restarts with its C stack
 * below td_frame (ret_from_fork). thread0's is proc0_tf, outside its
 * stack; its boot stack, whose frames are dead once it parks, takes the
 * restarts. Nothing forks from thread0 once it has reached a park point.
 */
static void
park_kthread_check(struct thread *td)
{
	KASSERT((td->td_proc->p_flag & P_KPROC) != 0,
	    ("park_kthread_check: user thread %p", td));
	KASSERT(td->td_locks == 0 && td->td_rw_rlocks == 0 &&
	    td->td_md.md_spinlock_count == 1 && td->td_critnest == 1 &&
	    td->td_pinned == 0 && td->td_no_sleeping == 0,
	    ("park_kthread_check: %p holds a lock, a pin or a section", td));
	if (td == &thread0)
		td->td_frame = (struct trapframe *)td_kstack_top(td) - 1;
	KASSERT((char *)td->td_frame >= td->td_kstack &&
	    (char *)(td->td_frame + 1) <= td_kstack_top(td),
	    ("park_kthread_check: %p would restart outside its stack", td));
}

/*
 * The park point of a kernel thread that idles in a sleep on chan, under
 * lock or none (KPARK_MSLEEP(), <sys/kpark.h>): while a cycle asks for
 * it, sleep on chan as a parked thread, to start afresh in fn(arg) when
 * woken or unparked; otherwise return, with lock still held. Either way
 * mark chan as the sleep kwparkd may end. cvp is chan's condition
 * variable, if any; its waiter count makes cv_signal() and cv_broadcast()
 * look at its queue (kern_condvar.c bounds it at INT_MAX).
 */
static void
park_sleep(const void *chan, struct cv *cvp, struct lock_object *lock,
    void (*fn)(void *), void *arg)
{
	struct lock_class *class;
	struct thread *td;
	uintptr_t how;

	td = curthread;
	td->td_md.md_parkchan = chan;
	if (!KPARK_PENDING())
		return;
	KASSERT(lock != &Giant.lock_object,
	    ("park_sleep: %p parks under Giant", td));
	class = lock != NULL ? LOCK_CLASS(lock) : NULL;
	sleepq_lock(chan);
	/* kwparkd clears the flag before it unparks anyone. */
	if (atomic_load_acq_int(&wasm_park_kthreads) == 0) {
		sleepq_release(chan);
		return;
	}
	if (cvp != NULL && cvp->cv_waiters < INT_MAX)
		cvp->cv_waiters++;
	sleepq_add(chan, lock, "kpark", cvp != NULL ? SLEEPQ_CONDVAR :
	    SLEEPQ_SLEEP, 0);
	if (class != NULL && (class->lc_flags & LC_SLEEPABLE) != 0) {
		/*
		 * As in _sleep(): unlocking a sleepable lock may take a sleep
		 * queue chain. A wakeup of chan, or the end of the cycle, may
		 * come meanwhile; then take the lock again and return, and the
		 * caller's sleep sees the wakeup only when it times out.
		 */
		sleepq_release(chan);
		how = class->lc_unlock(lock);
		sleepq_lock(chan);
		if (!TD_ON_SLEEPQ(td) ||
		    atomic_load_acq_int(&wasm_park_kthreads) == 0) {
			sleepq_release(chan);
			sleepq_remove(td, chan);
			class->lc_lock(lock, how);
			return;
		}
	} else if (class != NULL)
		class->lc_unlock(lock);
	park_kthread_check(td);
	/*
	 * The chain lock keeps every waker of chan, and kwparkd, off the
	 * CPU until sleepq_wait() has switched out.
	 */
	thread_lock(td);
	park_prepare(td, NULL, fn, arg);
	thread_unlock(td);
	sleepq_wait(chan, 0);
	panic("park_sleep: a parked thread returned");
}

void
kpark_sleep(const void *chan, struct lock_object *lock, void (*fn)(void *),
    void *arg)
{
	park_sleep(chan, NULL, lock, fn, arg);
}

void
kpark_cv_wait(struct cv *cvp, struct lock_object *lock, void (*fn)(void *),
    void *arg)
{
	park_sleep(cvp, cvp, lock, fn, arg);
}

/*
 * The park point of a kernel thread that idles as an interrupt thread does
 * (KPARK_IWAIT(), <sys/kpark.h>): park, under the thread lock it would set
 * IWAIT under, while a cycle asks for it, to start afresh in fn(arg).
 */
void
kpark_iwait(void (*fn)(void *), void *arg)
{
	struct thread *td;

	td = curthread;
	THREAD_LOCK_ASSERT(td, MA_OWNED);
	/* kwparkd clears the flag before it unparks anyone. */
	if (atomic_load_acq_int(&wasm_park_kthreads) == 0)
		return;
	park_kthread_check(td);
	park_thread(td, NULL, fn, arg);
}

/*
 * Restarting a call (<sys/kpark.h>). Most calls whose sleep a cycle cuts
 * return ERESTART and run again from their svc unnoticed. The few that
 * turn ERESTART into EINTR, so that a relative timeout does not start
 * over, keep their deadline with KPARK_DEADLINE() and ask kpark_restart()
 * whether a cycle cut the sleep; if so they return ERESTART after all.
 * When the call returns, wasm_park_erestart() records the address of its
 * svc. When that svc runs again, wasm_park_syscall() marks the call as
 * the restarted one, and KPARK_DEADLINE() gives the deadline back. A
 * signal handler that runs in between ends the call with EINTR, as it
 * would have without the cycle (wasm_park_sendsig()).
 */
bool
kpark_restart(struct thread *td)
{
	MPASS(td == curthread);
	if (!td->td_md.md_parkcut)
		return (false);
	td->td_md.md_parkrestart = 1;
	return (true);
}

/* A syscall enters; tf_elr is past its svc. */
void
wasm_park_syscall(struct thread *td, struct trapframe *tf)
{
	struct mdthread *md;

	md = &td->td_md;
	md->md_parkrestarted = md->md_parksvc != 0 &&
	    md->md_parksvc == tf->tf_elr - 4;
	md->md_parksvc = 0;
	md->md_parkcut = 0;
	md->md_parkrestart = 0;
}

/*
 * The call returns ERESTART; tf_elr is back at its svc. If kpark_restart()
 * asked for it, record the restart and put back the first argument
 * register, which kern_sigsuspend() has overwritten with its result.
 */
void
wasm_park_erestart(struct thread *td, struct trapframe *tf)
{
	struct syscall_args *sa;

	if (!td->td_md.md_parkrestart)
		return;
	td->td_md.md_parkrestart = 0;
	td->td_md.md_parksvc = tf->tf_elr;
	sa = &td->td_sa;
	if (sa->original_code == SYS_syscall ||
	    sa->original_code == SYS___syscall)
		tf->tf_x[0] = sa->code;
	else
		tf->tf_x[0] = sa->args[0];
}

/*
 * A signal handler is about to run. A recorded restart is undone: the
 * call returns EINTR, as it would have without the cycle.
 */
void
wasm_park_sendsig(struct thread *td, struct trapframe *tf, ksiginfo_t *ksi)
{
	/* A trap at the svc (its page unmapped meanwhile) is no call's end. */
	if (td->td_md.md_parksvc != 0 &&
	    tf->tf_elr == td->td_md.md_parksvc &&
	    (ksi->ksi_flags & KSI_TRAP) == 0) {
		tf->tf_elr += 4;
		tf->tf_x[0] = EINTR;
		tf->tf_spsr |= PSR_C;
	}
	td->td_md.md_parksvc = 0;
}

/* Name td in buf as "comm[pid]:what it waits for". */
static void
park_name(struct thread *td, char *buf, size_t len)
{
	const char *what;

	THREAD_LOCK_ASSERT(td, MA_OWNED);
	if (TD_IS_SUSPENDED(td))
		what = "stopped";
	else if (TD_ON_SLEEPQ(td) && td->td_wmesg != NULL)
		what = td->td_wmesg;
	else if (TD_ON_LOCK(td))
		what = td->td_lockname;
	else if (TD_IS_RUNNING(td) || TD_ON_RUNQ(td))
		what = "running";
	else
		what = "-";
	/* A kernel process has many threads; their names tell them apart. */
	snprintf(buf, len, "%s[%d]:%s",
	    (td->td_proc->p_flag & P_KPROC) != 0 ? td->td_name :
	    td->td_proc->p_comm, td->td_proc->p_pid, what);
}

/*
 * Count the user threads not parked, and cut their interruptible sleeps
 * short. The first is named in park_cyc.blocker.
 */
static int
park_kick_users(void)
{
	struct proc *p;
	struct thread *td;
	int left;

	left = 0;
	sx_slock(&allproc_lock);
	FOREACH_PROC_IN_SYSTEM(p) {
		PROC_LOCK(p);
		if (p->p_state != PRS_NORMAL || (p->p_flag & P_KPROC) != 0) {
			PROC_UNLOCK(p);
			continue;
		}
		FOREACH_THREAD_IN_PROC(p, td) {
			thread_lock(td);
			if (td->td_md.md_parked) {
				KASSERT(TD_AWAITING_INTR(td) &&
				    (td->td_pcb->pcb_flags & PCB_STARTED) == 0,
				    ("park: thread %p parked but started", td));
				thread_unlock(td);
				continue;
			}
			if (left++ == 0)
				park_name(td, park_cyc.blocker,
				    sizeof(park_cyc.blocker));
			/*
			 * Threads that cannot park are left asleep: a vfork
			 * child before it releases its parent (it would only
			 * sleep again), an exiting process and a stopped one.
			 */
			if (TD_CAN_ABORT(td) && (p->p_flag &
			    (P_PPWAIT | P_WEXIT | P_STOPPED_SIG)) == 0) {
				td->td_md.md_parkcut = 1;
				sleepq_abort(td, ERESTART);
			} else
				thread_unlock(td);
		}
		PROC_UNLOCK(p);
	}
	sx_sunlock(&allproc_lock);
	return (left);
}

/*
 * Count the kernel threads not parked, and end the idle sleep or wait of
 * each without cause, so that its loop comes round to its park point. The
 * first is named in park_cyc.blocker, the next ones in park_cyc.others. A
 * new thread, a parked one and a dead one have no PCB_STARTED.
 */
static int
park_kick_kthreads(void)
{
	char name[sizeof(park_blocker)];
	struct proc *p;
	struct thread *td;
	const void *wchan;
	int left;

	left = 0;
	park_cyc.others[0] = '\0';
	sx_slock(&allproc_lock);
	FOREACH_PROC_IN_SYSTEM(p) {
		PROC_LOCK(p);
		if (p->p_state != PRS_NORMAL || (p->p_flag & P_KPROC) == 0) {
			PROC_UNLOCK(p);
			continue;
		}
		FOREACH_THREAD_IN_PROC(p, td) {
			if (td == curthread || TD_IS_IDLETHREAD(td))
				continue;
			thread_lock(td);
			if ((td->td_pcb->pcb_flags & PCB_STARTED) == 0) {
				thread_unlock(td);
				continue;
			}
			if (left++ == 0)
				park_name(td, park_cyc.blocker,
				    sizeof(park_cyc.blocker));
			else {
				park_name(td, name, sizeof(name));
				strlcat(park_cyc.others, name,
				    sizeof(park_cyc.others));
				strlcat(park_cyc.others, "\n",
				    sizeof(park_cyc.others));
			}
			if (TD_ON_SLEEPQ(td) &&
			    td->td_wchan == td->td_md.md_parkchan) {
				wchan = td->td_wchan;
				thread_unlock(td);
				sleepq_remove(td, wchan);
			} else if (TD_AWAITING_INTR(td)) {
				TD_CLR_IWAIT(td);
				sched_wakeup(td, SRQ_BORING);
			} else
				thread_unlock(td);
		}
		PROC_UNLOCK(p);
	}
	sx_sunlock(&allproc_lock);
	return (left);
}

/*
 * Unpark every parked thread and count them. A parked kernel thread that
 * something has woken meanwhile is runnable or running already.
 */
static void
park_unpark(u_int *users, u_int *kthreads)
{
	struct proc *p;
	struct thread *td;
	const void *wchan;

	*users = *kthreads = 0;
	sx_slock(&allproc_lock);
	FOREACH_PROC_IN_SYSTEM(p) {
		PROC_LOCK(p);
		FOREACH_THREAD_IN_PROC(p, td) {
			thread_lock(td);
			if (!td->td_md.md_parked) {
				thread_unlock(td);
				continue;
			}
			td->td_md.md_parked = 0;
			if ((td->td_pcb->pcb_flags & PCB_STARTED) != 0) {
				thread_unlock(td);
				continue;
			}
			if (TD_AWAITING_INTR(td)) {
				TD_CLR_IWAIT(td);
				sched_wakeup(td, SRQ_BORING);
			} else if (TD_ON_SLEEPQ(td)) {
				wchan = td->td_wchan;
				thread_unlock(td);
				sleepq_remove(td, wchan);
			} else {
				thread_unlock(td);
				continue;
			}
			if ((p->p_flag & P_KPROC) != 0)
				(*kthreads)++;
			else
				(*users)++;
		}
		PROC_UNLOCK(p);
	}
	sx_sunlock(&allproc_lock);
}

/*
 * Kick with kick until every thread it counts has parked, or time is up;
 * the kick names the first thread left in park_cyc.blocker.
 */
static int
park_wait(int (*kick)(void))
{
	sbintime_t start;

	start = sbinuptime();
	for (;;) {
		if (kick() == 0)
			return (0);
		if (sbinuptime() - start >= PARK_TIMEOUT)
			return (EBUSY);
		pause("kwpark", 1);
	}
}

/* Resume everything and report how the cycle went. */
static void
park_cycle_end(void)
{
	char *name, *others;
	u_int users, kthreads;
	int error;

	error = park_cyc.error;
	atomic_store_rel_int(&wasm_park_kthreads, 0);
	atomic_store_rel_int(&wasm_park_users, 0);
	park_unpark(&users, &kthreads);
	if (error != 0) {
		printf("kwparkd: a cycle failed: %s did not park\n",
		    park_cyc.blocker);
		others = park_cyc.others;
		while ((name = strsep(&others, "\n")) != NULL)
			if (*name != '\0')
				printf("kwparkd: nor did %s\n", name);
	}

	mtx_lock(&park_mtx);
	park_result = error;
	park_users = users;
	park_kthreads = kthreads;
	if (error == 0 && park_cyc.kernel)
		park_points++;
	park_usecs = (sbinuptime() - park_cyc.start) / SBT_1US;
	strlcpy(park_blocker, error != 0 ? park_cyc.blocker : "-",
	    sizeof(park_blocker));
	atomic_store_rel_int(&park_done, park_cyc.req);
	mtx_unlock(&park_mtx);
	/* The host waits for an answer until it has one. */
	if (error != 0 && park_cyc.snapshot)
		wasm_snapshot_refuse(park_cyc.blocker);
}

static void	kwparkd_loop(void *arg);

/*
 * kwparkd's continuation once the idle thread has left the point: after
 * a snapshot, and after a restore of one, what it needs before anyone
 * else runs (snapshot.c).
 */
static void
park_resume_kwparkd(void *arg __unused)
{
	if (park_cyc.snapped || park_cyc.restored)
		wasm_snapshot_after(park_cyc.restored);
	park_cycle_end();
	kwparkd_loop(NULL);
}

/*
 * Leave the point: wake kwparkd alone. The idle thread comes here from
 * its check, and a restored machine from kw_resume (wasm_resume()), whose
 * memory is the idle thread's inside the check.
 */
void
wasm_park_point_leave(bool restored)
{
	struct thread *td;

	if (restored)
		park_cyc.restored = true;
	atomic_store_rel_int(&wasm_park_point, 0);
	td = kwparkd_td;
	thread_lock(td);
	KASSERT(td->td_md.md_parked && TD_AWAITING_INTR(td),
	    ("wasm_park_point_leave: kwparkd not parked"));
	td->td_md.md_parked = 0;
	TD_CLR_IWAIT(td);
	sched_wakeup(td, SRQ_BORING);
}

/*
 * The idle thread, kwparkd being parked (wasm_park_point set), in a spin
 * section of its own (cpu_idle()): the point is consistent when no thread
 * but this one has PCB_STARTED, kwblk and kwvirtio have no request in
 * flight and no device interrupt is pending. Until then, or PARK_TIMEOUT, return true:
 * the idle loop runs what comes (a completion, a thread it wakes; each
 * parks again) and looks again within WASM_PARK_POINT_POLL_NS. At the point,
 * take the snapshot if the cycle is one; then, or at the timeout, wake
 * kwparkd and return false.
 *
 * It walks the lists of processes and threads without their locks: with
 * one CPU, interrupts taken only at poll points and none in this spin
 * section, and the idle thread running only when no other thread can,
 * nothing can be in the middle of changing a list.
 */
bool
wasm_park_idle(void)
{
	struct proc *p;
	struct thread *td;
	uint32_t irqs;
	bool busy;

	busy = false;
	FOREACH_PROC_IN_SYSTEM(p) {
		FOREACH_THREAD_IN_PROC(p, td) {
			if (td == curthread ||
			    (td->td_pcb->pcb_flags & PCB_STARTED) == 0)
				continue;
			thread_lock(td);
			park_name(td, park_cyc.blocker,
			    sizeof(park_cyc.blocker));
			thread_unlock(td);
			busy = true;
			goto found;
		}
	}
found:
	irqs = wasm_host_irqs & PARK_DEVICE_IRQS;
	if (!busy && wasm_block_busy != NULL && wasm_block_busy()) {
		strlcpy(park_cyc.blocker, "kwblk:in flight",
		    sizeof(park_cyc.blocker));
		busy = true;
	} else if (!busy && wasm_virtio_busy != NULL &&
	    wasm_virtio_busy()) {
		strlcpy(park_cyc.blocker, "kwvirtio:in flight",
		    sizeof(park_cyc.blocker));
		busy = true;
	} else if (!busy && irqs != 0) {
		snprintf(park_cyc.blocker, sizeof(park_cyc.blocker),
		    "irq %d:pending", ffs(irqs) - 1);
		busy = true;
	}
	if (busy) {
		if (sbinuptime() - park_cyc.point_start < PARK_TIMEOUT)
			return (true);
		park_cyc.error = EBUSY;
	} else if (park_cyc.snapshot) {
		/* The host answers the snapshot itself. */
		park_cyc.snapshot = false;
		park_cyc.error = wasm_snapshot_take();
		if (park_cyc.error != 0)
			strlcpy(park_cyc.blocker, "host:busy",
			    sizeof(park_cyc.blocker));
		else
			park_cyc.snapped = true;
	}
	wasm_park_point_leave(false);
	return (false);
}

/*
 * Write every writable mount's dirty data to its disk and wait for it, as
 * kern_sync() does without waiting. No user thread runs to dirty files
 * meanwhile, so a data disk given up at the snapshot is clean.
 */
static void
park_sync(void)
{
	struct mount *mp, *nmp;
	int save;

	mtx_lock(&mountlist_mtx);
	for (mp = TAILQ_FIRST(&mountlist); mp != NULL; mp = nmp) {
		if (vfs_busy(mp, MBF_NOWAIT | MBF_MNTLSTLOCK) != 0) {
			nmp = TAILQ_NEXT(mp, mnt_list);
			continue;
		}
		if ((mp->mnt_flag & MNT_RDONLY) == 0 &&
		    vn_start_write(NULL, &mp, V_NOWAIT) == 0) {
			save = curthread_pflags_set(TDP_SYNCIO);
			vfs_periodic(mp, MNT_WAIT);
			VFS_SYNC(mp, MNT_WAIT);
			curthread_pflags_restore(save);
			vn_finished_write(mp);
		}
		mtx_lock(&mountlist_mtx);
		nmp = TAILQ_NEXT(mp, mnt_list);
		vfs_unbusy(mp);
	}
	mtx_unlock(&mountlist_mtx);
}

/*
 * One park-and-resume cycle, to end request req; with snapshot, the host
 * waits for its answer, and with sync, it asked for a sync first. A cycle
 * that reaches the consistent point does not return: kwparkd parks, and
 * the idle thread's check restarts it in park_resume_kwparkd(), which
 * ends the cycle.
 */
static void
park_cycle(u_int req, bool snapshot, bool sync)
{
	struct thread *td;

	park_cyc.req = req;
	park_cyc.start = sbinuptime();
	park_cyc.kernel = park_kernel || snapshot;
	park_cyc.snapshot = snapshot;
	park_cyc.snapped = park_cyc.restored = false;
	park_cyc.others[0] = '\0';
	atomic_store_rel_int(&wasm_park_users, 1);
	park_cyc.error = park_wait(park_kick_users);
	if (park_cyc.error == 0 && sync)
		park_sync();
	if (park_cyc.error == 0 && park_cyc.kernel) {
		atomic_store_rel_int(&wasm_park_kthreads, 1);
		park_cyc.error = park_wait(park_kick_kthreads);
		if (park_cyc.error == 0) {
			td = curthread;
			thread_lock(td);
			park_cyc.point_start = sbinuptime();
			atomic_store_rel_int(&wasm_park_point, 1);
			park_thread(td, NULL, park_resume_kwparkd, NULL);
		}
	}
	park_cycle_end();
}

static void
kwparkd_loop(void *arg __unused)
{
	u_int req;
	bool snapshot, sync;

	for (;;) {
		mtx_lock(&park_mtx);
		while (park_done == park_req)
			mtx_sleep(&park_req, &park_mtx, 0, "parkreq", 0);
		/* Requests made before the cycle starts are ended by it. */
		req = park_req;
		snapshot = park_snap_req;
		sync = park_sync_req;
		park_snap_req = park_sync_req = false;
		mtx_unlock(&park_mtx);
		park_cycle(req, snapshot, sync);
	}
}

/*
 * Ask kwparkd for a cycle: a snapshot cycle for the host (snapshot.c),
 * which syncs first with sync, or a plain one.
 */
void
wasm_park_request(bool snapshot, bool sync)
{
	mtx_lock(&park_mtx);
	park_req++;
	park_snap_req |= snapshot;
	park_sync_req |= sync;
	wakeup(&park_req);
	mtx_unlock(&park_mtx);
}

static void
kwparkd(void)
{
	kwparkd_td = curthread;
	thread_lock(curthread);
	sched_prio(curthread, PRI_MIN_KERN);
	thread_unlock(curthread);
	kwparkd_loop(NULL);
}

static struct proc *kwparkd_proc;
static struct kproc_desc kwparkd_kp = {
	"kwparkd",
	kwparkd,
	&kwparkd_proc
};
SYSINIT(kwparkd, SI_SUB_KTHREAD_IDLE, SI_ORDER_ANY, kproc_start, &kwparkd_kp);

static SYSCTL_NODE(_machdep, OID_AUTO, park, CTLFLAG_RD | CTLFLAG_MPSAFE, 0,
    "Park-and-resume cycles");

/* Reads the number of cycles requested; a write requests one more. */
static int
sysctl_park_request(SYSCTL_HANDLER_ARGS)
{
	u_int v;
	int error;

	v = atomic_load_int(&park_req);
	error = sysctl_handle_int(oidp, &v, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	wasm_park_request(false, false);
	return (0);
}
SYSCTL_PROC(_machdep_park, OID_AUTO, request,
    CTLTYPE_UINT | CTLFLAG_RW | CTLFLAG_MPSAFE, NULL, 0,
    sysctl_park_request, "IU",
    "Cycles requested; write any value to request one");

/* It names another user's process: for those who may read the kernel's. */
static int
sysctl_park_blocker(SYSCTL_HANDLER_ARGS)
{
	char buf[sizeof(park_blocker)];
	int error;

	error = priv_check(req->td, PRIV_KMEM_READ);
	if (error != 0)
		return (error);
	mtx_lock(&park_mtx);
	strlcpy(buf, park_blocker, sizeof(buf));
	mtx_unlock(&park_mtx);
	return (sysctl_handle_string(oidp, buf, sizeof(buf), req));
}
SYSCTL_PROC(_machdep_park, OID_AUTO, blocker,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, 0,
    sysctl_park_blocker, "A",
    "The thread that failed the last cycle, as comm[pid]:wmesg");

SYSCTL_UINT(_machdep_park, OID_AUTO, done, CTLFLAG_RD, &park_done, 0,
    "Cycles ended");
SYSCTL_INT(_machdep_park, OID_AUTO, result, CTLFLAG_RD, &park_result, 0,
    "Result of the last cycle: 0, or EBUSY if a thread did not park");
SYSCTL_UINT(_machdep_park, OID_AUTO, users, CTLFLAG_RD, &park_users, 0,
    "User threads the last cycle parked");
SYSCTL_INT(_machdep_park, OID_AUTO, kernel, CTLFLAG_RW, &park_kernel, 0,
    "Cycles park the kernel threads too and reach the consistent point");
SYSCTL_UINT(_machdep_park, OID_AUTO, kthreads, CTLFLAG_RD, &park_kthreads, 0,
    "Kernel threads the last cycle parked");
SYSCTL_UINT(_machdep_park, OID_AUTO, points, CTLFLAG_RD, &park_points, 0,
    "Cycles that reached the consistent point");
SYSCTL_UINT(_machdep_park, OID_AUTO, usecs, CTLFLAG_RD, &park_usecs, 0,
    "Time of the last cycle, in microseconds");
SYSCTL_UINT(_machdep_park, OID_AUTO, parked, CTLFLAG_RD, &park_parked, 0,
    "Threads parked, all cycles");
SYSCTL_UINT(_machdep_park, OID_AUTO, resumed, CTLFLAG_RD, &park_resumed, 0,
    "Parked threads resumed, all cycles");
