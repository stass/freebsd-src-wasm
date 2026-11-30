/*-
 * Copyright (c) 2014 The FreeBSD Foundation
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * This software was developed by Andrew Turner under sponsorship from
 * the FreeBSD Foundation.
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
 */

/*
 * The signal trampoline, from arm64's sigtramp.S. It is AArch64 user code
 * that kwemu runs from the shared page, so it is kept here as the
 * instruction words an AArch64 assembler produces for arm64's source,
 * stored little-endian. sendsig() enters it with the handler in x8 and
 * sp at the struct sigframe.
 */

#include <sys/param.h>
#include <sys/syscall.h>
#include <sys/signal.h>
#include <sys/ucontext.h>

#include <machine/frame.h>
#include <machine/md_var.h>

#define	INSN(w)								\
	(char)((w) & 0xff), (char)(((w) >> 8) & 0xff),			\
	(char)(((w) >> 16) & 0xff), (char)(((w) >> 24) & 0xff)

/* The immediates below are encoded in the words. */
_Static_assert(__offsetof(struct sigframe, sf_uc) == 80, "SF_UC");
_Static_assert(SYS_sigreturn == 417, "SYS_sigreturn");
_Static_assert(SYS_exit == 1, "SYS_exit");

/* This may be copied to the stack; keep it 16-byte aligned. */
char sigcode[] __aligned(16) = {
	INSN(0xd63f0100),	/* blr	x8 */
	INSN(0x910003e0),	/* mov	x0, sp */
	INSN(0x91014000),	/* add	x0, x0, #SF_UC (80) */
				/* 1: */
	INSN(0xd2803428),	/* mov	x8, #SYS_sigreturn (417) */
	INSN(0xd4000001),	/* svc	0 */
				/* sigreturn failed, exit */
	INSN(0xd2800028),	/* mov	x8, #SYS_exit (1) */
	INSN(0xd4000001),	/* svc	0 */
	INSN(0x17fffffc),	/* b	1b */
};

int szsigcode = sizeof(sigcode);
