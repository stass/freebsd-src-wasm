/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * Device configuration, as on arm64: add nexus0, the root of the host's
 * devices (nexus.c), configure the bus tree, then enable
 * interrupt reception (the poll points), finish the console and leave the
 * cold boot state.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/cons.h>
#include <sys/kernel.h>

#include <machine/cpufunc.h>

static void
configure_first(void *dummy __unused)
{
	device_add_child(root_bus, "nexus", 0);
}
SYSINIT(configure1, SI_SUB_CONFIGURE, SI_ORDER_FIRST, configure_first, NULL);

static void
configure(void *dummy __unused)
{
	root_bus_configure();
}
SYSINIT(configure2, SI_SUB_CONFIGURE, SI_ORDER_THIRD, configure, NULL);

static void
configure_final(void *dummy __unused)
{
	intr_enable();
	cninit_finish();
	if (bootverbose)
		printf("Device configuration finished.\n");
	cold = 0;
}
SYSINIT(configure3, SI_SUB_CONFIGURE, SI_ORDER_ANY, configure_final, NULL);
