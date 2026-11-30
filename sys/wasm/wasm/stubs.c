/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * Machine-dependent functions not written yet. Each one panics with its
 * name, so the first use shows what to write next.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kerneldump.h>
#include <sys/linker.h>
#include <sys/pcpu.h>
#include <sys/proc.h>
#include <sys/ptrace.h>
#include <sys/reg.h>
#include <sys/sysproto.h>
#include <sys/ucontext.h>

#include <vm/vm.h>
#include <vm/vm_param.h>

#include <machine/md_var.h>
#include <machine/pcb.h>

/* get_curthread() reads the first word of the pcpu. */
_Static_assert(__offsetof(struct pcpu, pc_curthread) == 0,
    "pc_curthread is not first in struct pcpu");

/* uname -m: the user ABI is FreeBSD/arm64. */
const char machine[] = "arm64";

#define	NOTYET(name)	panic("%s: not implemented on wasm", name)

int
savectx(struct pcb *pcb __unused)
{
	return (0);
}

void
longjmp(struct _jmp_buf *buf __unused, int val __unused)
{
	NOTYET(__func__);
}

int
cpu_minidumpsys(struct dumperinfo *di __unused,
    const struct minidumpstate *state __unused)
{
	return (ENOSYS);
}
