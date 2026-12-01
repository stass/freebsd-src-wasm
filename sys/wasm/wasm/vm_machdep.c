/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * Thread and process creation. Adapted from arm64's vm_machdep.c: the user
 * registers, including the FP/SIMD ones and TPIDR_EL0, are all in the trap
 * frame (kwemu's register file), so copying the frame copies them all.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/limits.h>
#include <sys/proc.h>
#include <sys/sf_buf.h>
#include <sys/signal.h>
#include <sys/sysent.h>
#include <sys/unistd.h>

#include <vm/vm.h>
#include <vm/vm_page.h>
#include <vm/vm_map.h>
#include <vm/vm_object.h>
#include <vm/uma.h>

#include <machine/armreg.h>
#include <machine/cpu.h>
#include <machine/frame.h>
#include <machine/md_var.h>
#include <machine/pcb.h>

static uma_zone_t pcb_zone;

/*
 * Finish a fork operation, with thread td2 in process p2. Set up the new
 * thread so that, when it is first switched to, it runs fork_return() and
 * returns to user space with the parent's registers and 0 from fork().
 */
void
cpu_fork(struct thread *td1, struct proc *p2, struct thread *td2, int flags)
{
	struct trapframe *tf;

	if ((flags & RFPROC) == 0)
		return;

	bcopy(td1->td_pcb, td2->td_pcb, sizeof(*td2->td_pcb));
	td2->td_pcb->pcb_flags = 0;

	tf = td2->td_frame;
	bcopy(td1->td_frame, tf, sizeof(*tf));
	tf->tf_x[0] = 0;
	tf->tf_x[1] = 0;
	tf->tf_spsr &= ~PSR_C;

	td2->td_pcb->pcb_func = (void (*)(void *, struct trapframe *))fork_return;
	td2->td_pcb->pcb_kfunc = NULL;
	td2->td_pcb->pcb_arg = td2;

	/*
	 * A thread recycled with its proc keeps its old td_md: a recorded
	 * restart (park.c) must not pass to the child.
	 */
	bzero(&td2->td_md, sizeof(td2->td_md));
	/* fork_exit() releases the spin count. */
	td2->td_md.md_spinlock_count = 1;
	td2->td_md.md_saved_intr = 1;
}

void
cpu_set_syscall_retval(struct thread *td, int error)
{
	struct trapframe *frame;

	frame = td->td_frame;
	if (__predict_true(error == 0)) {
		frame->tf_x[0] = td->td_retval[0];
		frame->tf_x[1] = td->td_retval[1];
		frame->tf_spsr &= ~PSR_C;	/* carry bit */
		return;
	}

	switch (error) {
	case ERESTART:
		frame->tf_elr -= 4;
		wasm_park_erestart(td, frame);
		break;
	case EJUSTRETURN:
		break;
	default:
		frame->tf_spsr |= PSR_C;	/* carry bit */
		frame->tf_x[0] = error;
		break;
	}
}

/*
 * Set up a new thread td, copied from td0, to return to user space
 * through fork_return().
 */
void
cpu_copy_thread(struct thread *td, struct thread *td0)
{
	bcopy(td0->td_frame, td->td_frame, sizeof(struct trapframe));
	bcopy(td0->td_pcb, td->td_pcb, sizeof(struct pcb));
	td->td_pcb->pcb_flags = 0;
	td->td_pcb->pcb_func = (void (*)(void *, struct trapframe *))fork_return;
	td->td_pcb->pcb_kfunc = NULL;
	td->td_pcb->pcb_arg = td;

	bzero(&td->td_md, sizeof(td->td_md));
	td->td_md.md_spinlock_count = 1;
	td->td_md.md_saved_intr = 1;
}

/* Set up an upcall that starts entry(arg) on the given stack. */
int
cpu_set_upcall(struct thread *td, void (*entry)(void *), void *arg,
    stack_t *stack)
{
	struct trapframe *tf = td->td_frame;

	tf->tf_sp = STACKALIGN((uintptr_t)stack->ss_sp + stack->ss_size);
	tf->tf_elr = (register_t)entry;
	tf->tf_x[0] = (register_t)arg;
	tf->tf_x[29] = 0;
	tf->tf_lr = 0;
	return (0);
}

int
cpu_set_user_tls(struct thread *td, void *tls_base, int thr_flags __unused)
{
	if ((uintptr_t)tls_base >= VM_MAXUSER_ADDRESS)
		return (EINVAL);
	td->td_frame->tf_tpidr = (register_t)tls_base;
	return (0);
}

void
cpu_thread_exit(struct thread *td)
{
}

void
cpu_thread_alloc(struct thread *td)
{
	td->td_pcb = uma_zalloc(pcb_zone, M_WAITOK | M_ZERO);
	/* The thread zone does not zero td_md. */
	td->td_md.md_parked = 0;
}

void
cpu_thread_new_kstack(struct thread *td)
{
	td->td_frame = (struct trapframe *)td_kstack_top(td) - 1;
}

void
cpu_thread_free(struct thread *td)
{
	uma_zfree(pcb_zone, td->td_pcb);
}

void
cpu_thread_clean(struct thread *td)
{
}

/* A new kernel thread runs func(arg) instead of returning to user space. */
void
cpu_fork_kthread_handler(struct thread *td, void (*func)(void *), void *arg)
{
	td->td_pcb->pcb_func = NULL;
	td->td_pcb->pcb_kfunc = func;
	td->td_pcb->pcb_arg = arg;
}

void
cpu_update_pcb(struct thread *td)
{
}

void
cpu_exit(struct thread *td)
{
}

bool
cpu_exec_vmspace_reuse(struct proc *p __unused, vm_map_t map __unused)
{
	return (true);
}

int
cpu_procctl(struct thread *td __unused, int idtype __unused, id_t id __unused,
    int com __unused, void *data __unused)
{
	return (EINVAL);
}

void
cpu_sync_core(void)
{
	/* kwemu flushes its code caches when page tables change. */
}

static void
pcbinit(void *dummy __unused)
{
	pcb_zone = uma_zcreate("pcb", sizeof(struct pcb), NULL, NULL, NULL,
	    NULL, UMA_ALIGNOF(struct pcb), 0);
}
SYSINIT(pcbinit, SI_SUB_INTRINSIC, SI_ORDER_ANY, pcbinit, NULL);
