/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * Machine snapshots: the kernel's side of unkernel's snapshot contract
 * (js/core/kernel.ts snapshot(), snapshotPoint() and loadSnapshot()).
 *
 * The host asks for a snapshot with WASM_IRQ_SNAPSHOT, and with
 * WASM_IRQ_DROP_CACHES beside it for a sync first, and waits for the
 * kernel's call of wasm_snapshot_point(), which ends the cycle: with
 * result 0 at the consistent point, where the host copies the memory, or
 * with a negated errno that refuses the snapshot. The request runs a park
 * cycle (park.c); its idle thread reaches the point, marks the free pages
 * and takes the snapshot here.
 *
 * A restored machine enters at the export kw_resume (swtch.S) instead of
 * _start, on a new stack of a new instance whose memory is the
 * snapshot's: it sets __stack_pointer to the idle thread's stack, saved
 * at the point, and calls wasm_resume(), which leaves the point as the
 * idle thread would have and runs the idle loop again. The host matches a
 * snapshot to its kernel by the module's build id (wasm-ld --build-id,
 * Makefile.wasm).
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bitstring.h>
#include <sys/eventhandler.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/random.h>
#include <sys/taskqueue.h>
#include <sys/time.h>
#include <sys/timetc.h>
#include <sys/vdso.h>

#include <dev/random/randomdev.h>

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/vm_page.h>
#include <vm/vm_phys.h>

#include <machine/kw_emu.h>
#include <machine/md_var.h>
#include <machine/pcb.h>
#include <machine/wasm.h>

/* The host's errno values are Linux's. */
#define	WASM_HOST_EBUSY		16

/*
 * End a snapshot cycle. With result 0 the host copies the memory, leaving
 * out the pages whose bit is set in free_map (free_bits bits), and returns
 * 0, or a negated errno if it cannot take the snapshot. Any other result
 * refuses the snapshot; blocker names what refused it ("-": nothing to
 * name). The host returns at once (0, or -EBUSY when no snapshot was
 * asked for) unless result is 0; then it may suspend (snapshot() with
 * commit or hold).
 */
int	wasm_snapshot_point(int result, const char *blocker,
	    const u_long *free_map, u_long free_bits)
	    __attribute__((import_module("unkernel"),
	    import_name("wasm_snapshot_point")));

void	wasm_resume(void) __dead2;

extern struct kw_cpu *wasm_kw_cpu;

/*
 * The idle thread's C stack at the point, for kw_resume; 0 until a
 * snapshot was taken, so that a restore of memory without one traps.
 */
uintptr_t wasm_resume_sp;

/* One bit per page below snapshot_free_bits: set for a free page. */
static bitstr_t *snapshot_free_map;
static u_long snapshot_free_bits;

static struct task snapshot_task;
static u_int snapshot_sync;		/* WASM_IRQ_DROP_CACHES came too */

/*
 * The reseed after a restore comes as this source's events, which Fortuna
 * puts in pool 0 and uses at the next read (fortuna.c). Like vmgenc(4)'s,
 * the source has no read method: registering it lets its events in.
 */
static const struct random_source snapshot_random = {
	.rs_ident = "Snapshot restore",
	.rs_source = RANDOM_PURE_VMGENID,
};

/*
 * The free map, 32 KiB per GiB, is allocated here: nothing may allocate
 * at the point.
 */
static void
snapshot_free_map_init(void)
{
	vm_paddr_t end;
	int i;

	end = 0;
	for (i = 0; i < vm_phys_nsegs; i++)
		end = MAX(end, vm_phys_segs[i].end);
	snapshot_free_bits = atop(end);
	snapshot_free_map = bit_alloc(snapshot_free_bits, M_DEVBUF, M_WAITOK);
}

/*
 * Mark the pages of every block on vm_phys's free lists: the first page
 * of a free block of 2^order pages has m->order < VM_NFREEORDER, any other
 * page VM_NFREEORDER (vm_page.c tests the same). Every other thread is
 * parked, so the lists stand still. Pages in the per-CPU caches of
 * vm_page_alloc() are not drained and stay in the snapshot: at most
 * 0.1 % of memory per pool (vm_page_init_cache_zones()).
 */
static void
snapshot_mark_free(void)
{
	struct vm_phys_seg *seg;
	vm_pindex_t i, n, run;
	u_long first;
	int s;

	bit_nclear(snapshot_free_map, 0, snapshot_free_bits - 1);
	for (s = 0; s < vm_phys_nsegs; s++) {
		seg = &vm_phys_segs[s];
		n = atop(seg->end - seg->start);
		for (i = 0; i < n; i += run) {
			run = 1;
			if (seg->first_page[i].order >= VM_NFREEORDER)
				continue;
			run = MIN((vm_pindex_t)1 << seg->first_page[i].order,
			    n - i);
			first = atop(seg->start) + i;
			KASSERT(first + run <= snapshot_free_bits,
			    ("snapshot_mark_free: page %#lx past the map",
			    first + run - 1));
			bit_nset(snapshot_free_map, first, first + run - 1);
		}
	}
}

/*
 * At the consistent point (wasm_park_idle(), the idle thread in a spin
 * section of its own, every other thread parked): mark the free pages and
 * have the host copy the memory. Returns 0 when the host took the
 * snapshot, or its errno. A restore of the snapshot comes back to the
 * point through kw_resume, not here.
 */
int
wasm_snapshot_take(void)
{
	int error;

	wasm_resume_sp = (uintptr_t)curthread->td_frame & ~(uintptr_t)15;
	snapshot_mark_free();
	error = -wasm_snapshot_point(0, "-", snapshot_free_map,
	    snapshot_free_bits);
	wasm_resume_sp = 0;
	return (error);
}

/* A snapshot cycle that did not reach the point: refuse the snapshot. */
void
wasm_snapshot_refuse(const char *blocker)
{
	(void)wasm_snapshot_point(-WASM_HOST_EBUSY, blocker, NULL, 0);
}

static void
snapshot_request(void *arg __unused, int pending __unused)
{
	bool sync;

	sync = atomic_readandclear_int(&snapshot_sync) != 0;
	wasm_park_request(true, sync);
}

/*
 * WASM_IRQ_SNAPSHOT and WASM_IRQ_DROP_CACHES: filters (wasm_intr_establish()),
 * so the request goes to a task. The host raises both bits at once, and
 * wasm_poll_irqs() runs the handlers before the task can run. A cache
 * drop is a sync: FreeBSD has no drop_caches, and a snapshot with the
 * caches in it is correct (PLAN.md section 3.12).
 */
static void
snapshot_intr(void *arg __unused)
{
	taskqueue_enqueue(taskqueue_fast, &snapshot_task);
}

static void
snapshot_drop_caches_intr(void *arg __unused)
{
	atomic_store_int(&snapshot_sync, 1);
}

static void
snapshot_init(void *arg __unused)
{
	snapshot_free_map_init();
	TASK_INIT(&snapshot_task, 0, snapshot_request, NULL);
	if (wasm_intr_establish(WASM_IRQ_SNAPSHOT, snapshot_intr, NULL) != 0)
		panic("snapshot_init: WASM_IRQ_SNAPSHOT is taken");
	if (wasm_intr_establish(WASM_IRQ_DROP_CACHES,
	    snapshot_drop_caches_intr, NULL) != 0)
		panic("snapshot_init: WASM_IRQ_DROP_CACHES is taken");
}
SYSINIT(wasm_snapshot, SI_SUB_CPU, SI_ORDER_ANY, snapshot_init, NULL);

static void
snapshot_random_init(void *arg __unused)
{
	random_source_register(&snapshot_random);
}
SYSINIT(wasm_snapshot_random, SI_SUB_RANDOM, SI_ORDER_FOURTH,
    snapshot_random_init, NULL);

/*
 * 64 bytes of the host's randomness, as VMGENID events of 8 bytes each
 * (an event's most): Fortuna's pool 0 then holds enough for a reseed
 * (fs_minpoolsize, 64), which the next read does. Then rekey the kernel's
 * arc4random(9) from it. Without the host's randomness, every restore of
 * a snapshot would go on with the generators' state in it. Last, step the
 * seed generation word in the shared page, so that libc's arc4random(3)
 * in each process of the snapshot rekeys from getrandom(2) before its
 * next draw. The count is the snapshot's: each restore of it steps it
 * from the same value, which is enough, since a process compares it only
 * with the value it saw last.
 */
static uint64_t snapshot_seed_gen;

static void
snapshot_reseed(void)
{
	uint8_t buf[64];
	u_int i;

	if (wasm_random(buf, sizeof(buf)) != 0)
		panic("snapshot_reseed: no randomness from the host");
	for (i = 0; i < sizeof(buf); i += 8)
		random_harvest_direct(buf + i, 8, RANDOM_PURE_VMGENID);
	explicit_bzero(buf, sizeof(buf));
	arc4rand(NULL, 0, 1);
	fxrng_push_seed_generation(++snapshot_seed_gen);
}

/*
 * After a snapshot point, run by kwparkd before it unparks anyone. Step
 * the wall clock to the host's: the monotonic clock went on from the
 * point, but the machine was held there (snapshot() with commit or hold)
 * or, restored, the host's realtime has moved on. After a restore, reseed
 * the random generators, let the subsystems draw again the secrets they
 * drew once (vm_generation: every restore of a snapshot would share them)
 * and let the drivers drop what the old host held.
 */
void
wasm_snapshot_after(bool restored)
{
	struct timespec ts;
	uint64_t ns;

	/* First, before anything else draws from the snapshot's state. */
	if (restored)
		snapshot_reseed();
	ns = wasm_realtime_ns();
	ts.tv_sec = ns / 1000000000;
	ts.tv_nsec = ns % 1000000000;
	tc_setclock(&ts);
	if (restored) {
		EVENTHANDLER_INVOKE(vm_generation);
		EVENTHANDLER_INVOKE(wasm_restore);
	}
}

/*
 * The C half of kw_resume, on the idle thread's stack: curthread and all
 * else are the snapshot's memory, as the idle thread left it inside
 * wasm_snapshot_point(). kwemu's state of the old instance (decoded and
 * compiled code) is gone; reset it. Then leave the point the way
 * wasm_park_idle() does, and the spin section cpu_idle() took for it, and
 * start the idle loop afresh: the function the idle thread was created to
 * run (pcb_kfunc, sched_idletd()) takes the THREAD_NO_SLEEPING() count
 * again, so drop the one it took before.
 */
void
wasm_resume(void)
{
	struct thread *td;

	td = curthread;
	KASSERT(TD_IS_IDLETHREAD(td) && td->td_md.md_spinlock_count == 1 &&
	    td->td_critnest == 1 && td->td_no_sleeping == 1,
	    ("wasm_resume: not the idle thread at its point"));
	KASSERT(wasm_resume_sp > (uintptr_t)td->td_kstack &&
	    wasm_resume_sp <= (uintptr_t)td_kstack_top(td),
	    ("wasm_resume: the stack is not the idle thread's"));
	wasm_resume_sp = 0;
	kw_host_reset(wasm_kw_cpu);
	wasm_park_point_leave(true);
	spinlock_exit();
	THREAD_SLEEPING_OK();
	td->td_pcb->pcb_kfunc(td->td_pcb->pcb_arg);
	panic("wasm_resume: the idle loop returned");
}
