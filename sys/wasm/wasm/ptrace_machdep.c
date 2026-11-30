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
 * ptrace machine-dependent parts, from arm64's ptrace_machdep.c. TPIDR_EL0
 * is the trap frame's tf_tpidr. There is no 32-bit compat, so no VFP32
 * requests or regsets. Single step is not implemented.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/elf.h>
#include <sys/exec.h>
#include <sys/imgact.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/ptrace.h>
#include <sys/reg.h>

#include <machine/frame.h>

/* arm64 handles only 32-bit VFP requests here. */
int
cpu_ptrace(struct thread *td __unused, int req __unused, void *arg __unused,
    int data __unused)
{

	return (EINVAL);
}

static bool
get_arm64_tls(struct regset *rs, struct thread *td, void *buf,
    size_t *sizep)
{
	if (buf != NULL) {
		KASSERT(*sizep == sizeof(td->td_frame->tf_tpidr),
		    ("%s: invalid size", __func__));
		memcpy(buf, &td->td_frame->tf_tpidr,
		    sizeof(td->td_frame->tf_tpidr));
	}
	*sizep = sizeof(td->td_frame->tf_tpidr);

	return (true);
}

static struct regset regset_arm64_tls = {
	.note = NT_ARM_TLS,
	.size = sizeof(uint64_t),
	.get = get_arm64_tls,
};
ELF_REGSET(regset_arm64_tls);

int
ptrace_set_pc(struct thread *td, u_long addr)
{

	td->td_frame->tf_elr = addr;
	return (0);
}

/*
 * Single step would run kw_run() with a budget of one instruction; it is
 * not implemented, so PT_STEP and PT_SETSTEP fail. Clearing a step that
 * cannot be set succeeds, so PT_CLEARSTEP does.
 */
int
ptrace_single_step(struct thread *td)
{

	PROC_LOCK_ASSERT(td->td_proc, MA_OWNED);
	return (EOPNOTSUPP);
}

int
ptrace_clear_single_step(struct thread *td)
{

	PROC_LOCK_ASSERT(td->td_proc, MA_OWNED);
	return (0);
}
