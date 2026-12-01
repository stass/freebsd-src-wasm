/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * Machine snapshots: the kernel's side of unkernel's snapshot contract
 * (js/core/kernel.ts snapshot(), snapshotPoint() and loadSnapshot()).
 *
 * The host asks for a snapshot with WASM_IRQ_SNAPSHOT and waits for the
 * kernel's call of wasm_snapshot_point(), which ends the cycle: with result
 * 0 at the consistent point, where the host copies the memory, or with a
 * negated errno that refuses the snapshot. A restored machine enters at
 * the export kw_resume instead of _start. The host matches a snapshot to
 * its kernel by the module's build id (wasm-ld --build-id, Makefile.wasm).
 *
 * This kernel does not park its threads (PLAN.md section 3.12), so it has
 * no consistent point: it refuses every snapshot with EOPNOTSUPP, and
 * kw_resume, which no snapshot of it can reach, stops the machine.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>

#include <machine/wasm.h>

/* The host's errno values are Linux's. */
#define	WASM_HOST_EOPNOTSUPP	95

/*
 * End a snapshot cycle. With result 0 the host copies the memory, leaving
 * out the pages whose bit is set in free_map (free_bits bits), and returns
 * 0, or a negated errno if it cannot take the snapshot. Any other result
 * refuses the snapshot; blocker names what refused it ("-": nothing to
 * name). The host returns at once (0, or -EBUSY when no snapshot was
 * asked for) unless result is 0.
 */
int	wasm_snapshot_point(int result, const char *blocker,
	    const u_long *free_map, u_long free_bits)
	    __attribute__((import_module("unkernel"),
	    import_name("wasm_snapshot_point")));

void	kw_resume(void);

/*
 * WASM_IRQ_SNAPSHOT: refuse the snapshot at once, so that the host's
 * snapshot() rejects instead of waiting for a consistent point. Runs as
 * an interrupt filter does (wasm_intr_establish()); the import returns
 * without suspending. WASM_IRQ_DROP_CACHES, which comes with it, has no
 * handler and is dropped.
 */
static void
wasm_snapshot_intr(void *arg __unused)
{
	(void)wasm_snapshot_point(-WASM_HOST_EOPNOTSUPP, "-", NULL, 0);
}

static void
wasm_snapshot_init(void *arg __unused)
{
	if (wasm_intr_establish(WASM_IRQ_SNAPSHOT, wasm_snapshot_intr,
	    NULL) != 0)
		panic("wasm_snapshot_init: WASM_IRQ_SNAPSHOT is taken");
}
SYSINIT(wasm_snapshot, SI_SUB_CPU, SI_ORDER_ANY, wasm_snapshot_init, NULL);

/*
 * The entry of a restored machine (exported, Makefile.wasm), on a fresh
 * stack of a new instance whose memory is the snapshot's. This kernel
 * takes no snapshots, so the memory cannot be one of its consistent
 * points, and nothing in it is to be trusted, not even a message for
 * wasm_panic(): stop the machine with a trap, which reads no memory and
 * which the host reports with kw_resume on its stack.
 */
void
kw_resume(void)
{
	__builtin_trap();
}
