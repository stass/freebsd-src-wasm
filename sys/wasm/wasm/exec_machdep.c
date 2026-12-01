/*-
 * Copyright (c) 2014 Andrew Turner
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 *
 */

/*
 * Register access and signal delivery, from arm64's exec_machdep.c. The
 * user-visible structures (struct reg, struct fpreg, mcontext_t, struct
 * sigframe) are arm64's; only their storage differs. The trap frame is
 * kwemu's register file, so the FP/SIMD state and TPIDR_EL0 live in it,
 * not in the pcb, and tf_spsr holds PSTATE.NZCV only. There is no
 * hardware debug, single step, SVE, PAC, MTE or 32-bit compat.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/exec.h>
#include <sys/imgact.h>
#include <sys/kernel.h>
#include <sys/ktr.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/ptrace.h>
#include <sys/reg.h>
#include <sys/signalvar.h>
#include <sys/syscallsubr.h>
#include <sys/sysent.h>
#include <sys/sysproto.h>
#include <sys/ucontext.h>

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_map.h>

#include <machine/armreg.h>
#include <machine/frame.h>
#include <machine/md_var.h>
#include <machine/pcb.h>
#include <machine/vfp.h>

_Static_assert(sizeof(mcontext_t) == 880, "mcontext_t size incorrect");
_Static_assert(sizeof(ucontext_t) == 960, "ucontext_t size incorrect");
_Static_assert(sizeof(siginfo_t) == 80, "siginfo_t size incorrect");
_Static_assert(sizeof(struct sigframe) == 1040,
    "struct sigframe size differs from arm64");
_Static_assert(__offsetof(ucontext_t, uc_mcontext) == 16,
    "uc_mcontext offset differs from arm64");
_Static_assert(__offsetof(struct sigframe, sf_uc) == 80,
    "sf_uc offset differs from arm64 (sigcode adds it to sp)");

/*
 * The trap frame holds x0-x30 in tf_x, where struct reg and struct gpregs
 * hold x0-x29 in x[] and x30 in lr. The V registers are copied whole.
 */
CTASSERT(nitems(((struct trapframe *)0)->tf_x) ==
    nitems(((struct reg *)0)->x) + 1);
CTASSERT(sizeof(((struct gpregs *)0)->gp_x) ==
    sizeof(((struct reg *)0)->x));
CTASSERT(sizeof(((struct trapframe *)0)->tf_v) ==
    sizeof(((struct fpreg *)0)->fp_q));
CTASSERT(sizeof(((struct trapframe *)0)->tf_v) ==
    sizeof(((struct fpregs *)0)->fp_q));

/*
 * The FPCR and FPSR bits kwemu implements; its MSR drops the others, as
 * hardware does for bits it lacks. Register values from user space are
 * masked the same way, so kwemu never sees a bit it does not model.
 */
#define	KW_FPCR_MASK	(VFPCR_AHP | VFPCR_DN | VFPCR_FZ | VFPCR_RMODE_MASK)
#define	KW_FPSR_MASK	0x0800009f	/* QC, IDC, IXC, UFC, OFC, DZC, IOC */

/*
 * arm64's PCB_FP_STARTED, reported in fp_flags. The FP state of a user
 * thread always exists here, as it does on arm64 once a thread has used
 * the FPU.
 */
#define	MC_FP_STARTED	0x1

static void get_fpcontext(struct thread *td, mcontext_t *mcp);
static void set_fpcontext(struct thread *td, mcontext_t *mcp);

int
fill_regs(struct thread *td, struct reg *regs)
{
	struct trapframe *frame;

	frame = td->td_frame;
	regs->sp = frame->tf_sp;
	regs->lr = frame->tf_lr;
	regs->elr = frame->tf_elr;
	regs->spsr = frame->tf_spsr;

	memcpy(regs->x, frame->tf_x, sizeof(regs->x));

	return (0);
}

int
set_regs(struct thread *td, struct reg *regs)
{
	struct trapframe *frame;

	frame = td->td_frame;
	frame->tf_sp = regs->sp;
	frame->tf_lr = regs->lr;

	memcpy(frame->tf_x, regs->x, sizeof(regs->x));

	frame->tf_elr = regs->elr;
	/*
	 * arm64 lets a debugger set NZCV and SS. kwemu has no single step,
	 * so only NZCV is settable.
	 */
	frame->tf_spsr = regs->spsr & PSR_FLAGS;

	return (0);
}

int
fill_fpregs(struct thread *td, struct fpreg *regs)
{
	struct trapframe *frame;

	frame = td->td_frame;
	memset(regs, 0, sizeof(*regs));
	memcpy(regs->fp_q, frame->tf_v, sizeof(regs->fp_q));
	regs->fp_cr = frame->tf_fpcr;
	regs->fp_sr = frame->tf_fpsr;

	return (0);
}

int
set_fpregs(struct thread *td, struct fpreg *regs)
{
	struct trapframe *frame;

	frame = td->td_frame;
	memcpy(frame->tf_v, regs->fp_q, sizeof(regs->fp_q));
	frame->tf_fpcr = regs->fp_cr & KW_FPCR_MASK;
	frame->tf_fpsr = regs->fp_sr & KW_FPSR_MASK;

	return (0);
}

/*
 * kwemu has no hardware breakpoints or watchpoints: report none, and
 * refuse to enable one.
 */
int
fill_dbregs(struct thread *td __unused, struct dbreg *regs)
{

	memset(regs, 0, sizeof(*regs));

	return (0);
}

int
set_dbregs(struct thread *td __unused, struct dbreg *regs)
{
	int i;

	for (i = 0; i < nitems(regs->db_breakregs); i++)
		if ((regs->db_breakregs[i].dbr_ctrl & DBGBCR_EN) != 0)
			return (EINVAL);
	for (i = 0; i < nitems(regs->db_watchregs); i++)
		if ((regs->db_watchregs[i].dbw_ctrl & DBGWCR_EN) != 0)
			return (EINVAL);

	return (0);
}

void
exec_setregs(struct thread *td, struct image_params *imgp, uintptr_t stack)
{
	struct trapframe *tf = td->td_frame;

	/*
	 * Clear the register file and the last trap's ESR and FAR. tf_flags
	 * belongs to the trap code, which is still returning from execve.
	 */
	memset(tf, 0, __offsetof(struct trapframe, tf_flags));

	tf->tf_x[0] = stack;
	tf->tf_sp = STACKALIGN(stack);
	tf->tf_lr = imgp->entry_addr;
	tf->tf_elr = imgp->entry_addr;
	tf->tf_fpcr = VFPCR_INIT;
}

int
get_mcontext(struct thread *td, mcontext_t *mcp, int clear_ret)
{
	struct trapframe *tf = td->td_frame;

	if (clear_ret & GET_MC_CLEAR_RET) {
		mcp->mc_gpregs.gp_x[0] = 0;
		mcp->mc_gpregs.gp_spsr = tf->tf_spsr & ~PSR_C;
	} else {
		mcp->mc_gpregs.gp_x[0] = tf->tf_x[0];
		mcp->mc_gpregs.gp_spsr = tf->tf_spsr;
	}

	memcpy(&mcp->mc_gpregs.gp_x[1], &tf->tf_x[1],
	    sizeof(mcp->mc_gpregs.gp_x[1]) * (nitems(mcp->mc_gpregs.gp_x) - 1));

	mcp->mc_gpregs.gp_sp = tf->tf_sp;
	mcp->mc_gpregs.gp_lr = tf->tf_lr;
	mcp->mc_gpregs.gp_elr = tf->tf_elr;
	/*
	 * arm64 reports ESR_EL1 in mc_esr for a signal from an exception.
	 * tf_esr holds a kwemu event kind, not an ESR, so _MC_ESR_VALID is
	 * never set and mc_esr stays as the caller cleared it.
	 */
	get_fpcontext(td, mcp);

	return (0);
}

int
set_mcontext(struct thread *td, mcontext_t *mcp)
{
	struct arm64_reg_context ctx;
	struct trapframe *tf = td->td_frame;
	uint64_t spsr;
	vm_offset_t addr;
	int error;

	/*
	 * arm64 refuses a context that is not EL0t AArch64 or that changes
	 * DAIF; a user thread's DAIF is clear. Of the rest only NZCV is
	 * kept, as kwemu requires: user space never sets another bit.
	 */
	spsr = mcp->mc_gpregs.gp_spsr;
	if ((spsr & PSR_M_MASK) != PSR_M_EL0t ||
	    (spsr & PSR_AARCH32) != 0 ||
	    (spsr & PSR_DAIF) != 0)
		return (EINVAL);

	/*
	 * Check the extra register context list. arm64 walks it, accepting
	 * SVE contexts, after it has loaded the registers; with no SVE the
	 * only valid list is a lone end marker, and checking it first means
	 * a bad context leaves the thread untouched.
	 */
	if (mcp->mc_ptr != 0) {
		addr = mcp->mc_ptr;
		if (!__is_aligned(addr, _Alignof(struct arm64_reg_context)))
			return (EINVAL);
		error = copyin((const void *)addr, &ctx, sizeof(ctx));
		if (error != 0)
			return (error);
		if (ctx.ctx_id != ARM64_CTX_END)
			return (EINVAL);
	}

	memcpy(tf->tf_x, mcp->mc_gpregs.gp_x, sizeof(mcp->mc_gpregs.gp_x));

	tf->tf_sp = mcp->mc_gpregs.gp_sp;
	tf->tf_lr = mcp->mc_gpregs.gp_lr;
	tf->tf_elr = mcp->mc_gpregs.gp_elr;
	tf->tf_spsr = spsr & PSR_FLAGS;

	set_fpcontext(td, mcp);

	return (0);
}

static void
get_fpcontext(struct thread *td, mcontext_t *mcp)
{
	struct trapframe *tf = td->td_frame;

	memcpy(mcp->mc_fpregs.fp_q, tf->tf_v, sizeof(mcp->mc_fpregs.fp_q));
	mcp->mc_fpregs.fp_cr = tf->tf_fpcr;
	mcp->mc_fpregs.fp_sr = tf->tf_fpsr;
	mcp->mc_fpregs.fp_flags = MC_FP_STARTED;
	mcp->mc_flags |= _MC_FP_VALID;
}

static void
set_fpcontext(struct thread *td, mcontext_t *mcp)
{
	struct trapframe *tf = td->td_frame;

	if ((mcp->mc_flags & _MC_FP_VALID) != 0) {
		memcpy(tf->tf_v, mcp->mc_fpregs.fp_q,
		    sizeof(mcp->mc_fpregs.fp_q));
		tf->tf_fpcr = mcp->mc_fpregs.fp_cr & KW_FPCR_MASK;
		tf->tf_fpsr = mcp->mc_fpregs.fp_sr & KW_FPSR_MASK;
	}
}

int
sys_sigreturn(struct thread *td, struct sigreturn_args *uap)
{
	ucontext_t uc;
	int error;

	if (copyin(uap->sigcntxp, &uc, sizeof(uc)))
		return (EFAULT);

	error = set_mcontext(td, &uc.uc_mcontext);
	if (error != 0)
		return (error);

	/* Restore signal mask. */
	kern_sigprocmask(td, SIG_SETMASK, &uc.uc_sigmask, NULL, 0);

	return (EJUSTRETURN);
}

/*
 * Push the end marker of the extra register context list, below the
 * signal frame. arm64 may push an SVE context before it; there is none
 * here.
 */
static bool
sendsig_ctx_end(struct thread *td, vm_offset_t *addrp)
{
	struct arm64_reg_context end_ctx;
	vm_offset_t ctx_addr;

	*addrp -= sizeof(end_ctx);
	ctx_addr = *addrp;

	memset(&end_ctx, 0, sizeof(end_ctx));
	end_ctx.ctx_id = ARM64_CTX_END;
	end_ctx.ctx_size = sizeof(end_ctx);

	if (copyout(&end_ctx, (void *)ctx_addr, sizeof(end_ctx)) != 0)
		return (false);

	return (true);
}

void
sendsig(sig_t catcher, ksiginfo_t *ksi, sigset_t *mask)
{
	struct thread *td;
	struct proc *p;
	struct trapframe *tf;
	struct sigframe *fp, frame;
	struct sigacts *psp;
	vm_offset_t addr;
	int onstack, sig;

	td = curthread;
	p = td->td_proc;
	PROC_LOCK_ASSERT(p, MA_OWNED);

	sig = ksi->ksi_signo;
	psp = p->p_sigacts;
	mtx_assert(&psp->ps_mtx, MA_OWNED);

	tf = td->td_frame;
	/* A call a park cycle restarts ends with EINTR instead (park.c). */
	wasm_park_sendsig(td, tf, ksi);
	onstack = sigonstack(tf->tf_sp);

	CTR4(KTR_SIG, "sendsig: td=%p (%s) catcher=%p sig=%d", td, p->p_comm,
	    catcher, sig);

	/* Allocate and validate space for the signal handler context. */
	if ((td->td_pflags & TDP_ALTSTACK) != 0 && !onstack &&
	    SIGISMEMBER(psp->ps_sigonstack, sig)) {
		addr = ((uintptr_t)td->td_sigstk.ss_sp +
		    td->td_sigstk.ss_size);
#if defined(COMPAT_43)
		td->td_sigstk.ss_flags |= SS_ONSTACK;
#endif
	} else {
		addr = td->td_frame->tf_sp;
	}

	/* Fill in the frame to copy out */
	bzero(&frame, sizeof(frame));
	get_mcontext(td, &frame.sf_uc.uc_mcontext, 0);
	frame.sf_si = ksi->ksi_info;
	frame.sf_uc.uc_sigmask = *mask;
	frame.sf_uc.uc_stack = td->td_sigstk;
	frame.sf_uc.uc_stack.ss_flags = (td->td_pflags & TDP_ALTSTACK) != 0 ?
	    (onstack ? SS_ONSTACK : 0) : SS_DISABLE;
	mtx_unlock(&psp->ps_mtx);
	PROC_UNLOCK(td->td_proc);

	if (!sendsig_ctx_end(td, &addr)) {
		/* Process has trashed its stack. Kill it. */
		CTR2(KTR_SIG, "sendsig: ctx sigexit td=%p addr=%#lx", td, addr);
		PROC_LOCK(p);
		sigexit(td, SIGILL);
		/* NOTREACHED */
	}

	/* Point at the first context */
	frame.sf_uc.uc_mcontext.mc_ptr = addr;

	/* Make room, keeping the stack aligned */
	fp = (struct sigframe *)addr;
	fp--;
	fp = STACKALIGN(fp);

	/* Copy the sigframe out to the user's stack. */
	if (copyout(&frame, fp, sizeof(*fp)) != 0) {
		/* Process has trashed its stack. Kill it. */
		CTR2(KTR_SIG, "sendsig: sigexit td=%p fp=%p", td, fp);
		PROC_LOCK(p);
		sigexit(td, SIGILL);
	}

	tf->tf_x[0] = sig;
	tf->tf_x[1] = (register_t)&fp->sf_si;
	tf->tf_x[2] = (register_t)&fp->sf_uc;
	tf->tf_x[8] = (register_t)catcher;
	tf->tf_sp = (register_t)fp;
	tf->tf_elr = (register_t)PROC_SIGCODE(p);

	CTR3(KTR_SIG, "sendsig: return td=%p pc=%#x sp=%#x", td, tf->tf_elr,
	    tf->tf_sp);

	PROC_LOCK(p);
	mtx_lock(&psp->ps_mtx);
}
