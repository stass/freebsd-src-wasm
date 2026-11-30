/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * Machine-dependent functions not written yet. Each one traps, so a call
 * shows up as a wasm "unreachable" with this name on the stack.
 */

#include <sys/param.h>
#include <sys/systm.h>

#include <sys/pcpu.h>

#include <machine/md_var.h>

/* get_curthread() reads the first word of the pcpu. */
_Static_assert(__offsetof(struct pcpu, pc_curthread) == 0,
    "pc_curthread is not first in struct pcpu");

void
initwasm(void)
{
	__builtin_trap();
}
