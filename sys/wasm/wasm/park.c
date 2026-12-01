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
 * A cycle fails when a user thread does not park in time: a stopped or
 * traced process (its threads are suspended inside ast()), an
 * uninterruptible sleep, a vfork child that does not exec (it parks only
 * once it has released its parent, which waits uninterruptibly in
 * ast_vfork()). The failure names the first such thread as
 * "comm[pid]:wmesg".
 *
 * sysctl machdep.park.request asks for a cycle; the other nodes of
 * machdep.park report how the last one went and count the threads
 * parked and resumed.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/kthread.h>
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

#include <machine/armreg.h>
#include <machine/frame.h>
#include <machine/kpark.h>
#include <machine/md_var.h>
#include <machine/pcb.h>

#ifdef SMP
#error "park.c assumes one CPU: no user thread may run while kwparkd does"
#endif

/* How long a cycle waits for the user threads to park. */
#define	PARK_TIMEOUT	(2 * SBT_1S)

/* Set while a cycle parks user threads; wasm_user_mode() tests it. */
u_int wasm_park_users;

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
static char park_blocker[MAXCOMLEN + 32] = "-"; /* (m) what failed it */

/* Totals over all cycles. */
static u_int park_parked;		/* (a) threads parked */
static u_int park_resumed;		/* (a) threads resumed */

/* The continuation of a parked user thread: wasm_user_mode() follows. */
static void
park_resume_user(void *arg __unused, struct trapframe *frame __unused)
{
	atomic_add_int(&park_resumed, 1);
}

/*
 * Park td, the current user thread, at the head of the wasm_user_mode()
 * loop while a cycle asks for it. A vfork child parks only once it has
 * released its parent (P_PPWAIT is cleared by the child itself).
 */
void
wasm_park_user(struct thread *td)
{
	struct pcb *pcb;

	if ((td->td_proc->p_flag & P_PPWAIT) != 0)
		return;
	KASSERT(td->td_critnest == 0 && td->td_locks == 0 &&
	    td->td_md.md_spinlock_count == 0,
	    ("wasm_park_user: %p holds a lock or a critical section", td));
	pcb = td->td_pcb;
	thread_lock(td);
	/* kwparkd clears the flag before it unparks anyone. */
	if (atomic_load_acq_int(&wasm_park_users) == 0) {
		thread_unlock(td);
		return;
	}
	pcb->pcb_func = park_resume_user;
	pcb->pcb_kfunc = NULL;
	pcb->pcb_arg = NULL;
	pcb->pcb_flags &= ~PCB_STARTED;
	td->td_md.md_parked = 1;
	atomic_add_int(&park_parked, 1);
	TD_SET_IWAIT(td);
	mi_switch(SW_VOL | SWT_IWAIT);
	panic("wasm_park_user: a parked thread returned");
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
	snprintf(buf, len, "%s[%d]:%s", td->td_proc->p_comm,
	    td->td_proc->p_pid, what);
}

/*
 * Count the user threads not parked, and cut their interruptible sleeps
 * short. The first is named in blocker.
 */
static int
park_kick_users(char *blocker, size_t len)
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
				park_name(td, blocker, len);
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

/* Unpark every parked user thread; return how many there were. */
static u_int
park_unpark_users(void)
{
	struct proc *p;
	struct thread *td;
	u_int n;

	n = 0;
	sx_slock(&allproc_lock);
	FOREACH_PROC_IN_SYSTEM(p) {
		PROC_LOCK(p);
		if ((p->p_flag & P_KPROC) != 0) {
			PROC_UNLOCK(p);
			continue;
		}
		FOREACH_THREAD_IN_PROC(p, td) {
			thread_lock(td);
			if (td->td_md.md_parked) {
				td->td_md.md_parked = 0;
				TD_CLR_IWAIT(td);
				sched_wakeup(td, SRQ_BORING);
				n++;
			} else
				thread_unlock(td);
		}
		PROC_UNLOCK(p);
	}
	sx_sunlock(&allproc_lock);
	return (n);
}

/* One park-and-resume cycle, to end request req. */
static void
park_cycle(u_int req)
{
	char blocker[sizeof(park_blocker)];
	sbintime_t start;
	u_int users;
	int error;

	start = sbinuptime();
	atomic_store_rel_int(&wasm_park_users, 1);
	for (;;) {
		if (park_kick_users(blocker, sizeof(blocker)) == 0) {
			error = 0;
			break;
		}
		if (sbinuptime() - start >= PARK_TIMEOUT) {
			error = EBUSY;
			break;
		}
		pause("kwpark", 1);
	}
	atomic_store_rel_int(&wasm_park_users, 0);
	users = park_unpark_users();
	if (error != 0)
		printf("kwparkd: a cycle failed: %s did not park\n", blocker);

	mtx_lock(&park_mtx);
	park_result = error;
	park_users = users;
	park_usecs = (sbinuptime() - start) / SBT_1US;
	strlcpy(park_blocker, error != 0 ? blocker : "-",
	    sizeof(park_blocker));
	atomic_store_rel_int(&park_done, req);
	mtx_unlock(&park_mtx);
}

static void
kwparkd(void)
{
	u_int req;

	thread_lock(curthread);
	sched_prio(curthread, PRI_MIN_KERN);
	thread_unlock(curthread);
	for (;;) {
		mtx_lock(&park_mtx);
		while (park_done == park_req)
			mtx_sleep(&park_req, &park_mtx, 0, "parkreq", 0);
		/* Requests made before the cycle starts are ended by it. */
		req = park_req;
		mtx_unlock(&park_mtx);
		park_cycle(req);
	}
}

static struct proc *kwparkd_proc;
static struct kproc_desc kwparkd_kp = {
	"kwparkd",
	kwparkd,
	&kwparkd_proc
};
SYSINIT(kwparkd, SI_SUB_KTHREAD_IDLE, SI_ORDER_ANY, kproc_start, &kwparkd_kp);

static SYSCTL_NODE(_machdep, OID_AUTO, park, CTLFLAG_RD | CTLFLAG_MPSAFE, 0,
    "Park-and-resume cycles of user threads");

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
	mtx_lock(&park_mtx);
	park_req++;
	wakeup(&park_req);
	mtx_unlock(&park_mtx);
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
SYSCTL_UINT(_machdep_park, OID_AUTO, usecs, CTLFLAG_RD, &park_usecs, 0,
    "Time of the last cycle, in microseconds");
SYSCTL_UINT(_machdep_park, OID_AUTO, parked, CTLFLAG_RD, &park_parked, 0,
    "Threads parked, all cycles");
SYSCTL_UINT(_machdep_park, OID_AUTO, resumed, CTLFLAG_RD, &park_resumed, 0,
    "Parked threads resumed, all cycles");
