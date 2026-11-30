/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * Kernel entry from the host: _start() runs on the module's own stack,
 * sets up the boot thread and calls mi_startup().
 */

#include <sys/param.h>
#include <sys/systm.h>

#include <machine/md_var.h>

void	_start(void);

__attribute__((export_name("_start"))) void
_start(void)
{
	initwasm();
	mi_startup();
	__builtin_unreachable();
}
