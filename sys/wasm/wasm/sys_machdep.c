/*-
 * Copyright (c) 2015 The FreeBSD Foundation
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * This software was developed by Andrew Turner under
 * sponsorship from the FreeBSD Foundation.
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
 * sysarch(2), from arm64's sys_machdep.c. kwemu has neither BTI nor SVE:
 * ARM64_GUARD_PAGE checks its arguments and then has nothing to mark, as
 * on arm64 hardware without BTI, and ARM64_GET_SVE_VL fails as it does
 * for a thread that has no SVE state.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/sysproto.h>

#include <vm/vm.h>

#include <machine/sysarch.h>
#include <machine/vmparam.h>

int
sysarch(struct thread *td, struct sysarch_args *uap)
{
	struct arm64_guard_page_args gp_args;
	vm_offset_t eva;
	int error;

	switch (uap->op) {
	case ARM64_GUARD_PAGE:
		error = copyin(uap->parms, &gp_args, sizeof(gp_args));
		if (error != 0)
			return (error);

		/*
		 * arm64 also rejects a non-canonical address and returns
		 * early for a zero length. A non-canonical address fails the
		 * bounds check below, and there is nothing to do either way.
		 */
		eva = gp_args.addr + gp_args.len;

		/* Check for a length overflow */
		if (gp_args.addr > eva)
			return (EINVAL);

		/* Check in the correct address space */
		if (eva >= VM_MAX_USER_ADDRESS)
			return (EINVAL);

		/* No BTI: there is nothing to mark. */
		error = 0;
		break;
	default:
		error = EINVAL;
		break;
	}

	return (error);
}
