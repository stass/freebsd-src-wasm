/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * Machine-dependent boot and CPU support for the wasm kernel.
 *
 * The host calls the exported _start() (locore.c) on a fresh wasm stack;
 * it runs initwasm() and then mi_startup(). Physical memory is the wasm
 * linear memory: physical address == kernel virtual address, from 0 to
 * memory.size. The kernel image (data, bss, then the boot stack) sits at
 * its bottom, above an unused first 64 KiB (Makefile.wasm).
 */

#include "opt_md.h"

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/boot.h>
#include <sys/buf.h>
#include <sys/bus.h>
#include <sys/cons.h>
#include <sys/eventhandler.h>
#include <sys/kdb.h>
#include <sys/kernel.h>
#include <sys/ktr.h>
#include <sys/linker.h>
#include <sys/lock.h>
#include <sys/msgbuf.h>
#include <sys/pcpu.h>
#include <sys/physmem.h>
#include <sys/proc.h>
#include <sys/reboot.h>
#include <sys/rwlock.h>
#include <sys/sched.h>
#include <sys/sysctl.h>
#include <sys/sysent.h>
#include <sys/vmmeter.h>

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/vm_page.h>
#include <vm/vm_phys.h>
#include <vm/pmap.h>
#include <vm/vm_map.h>
#include <vm/vm_object.h>
#include <vm/vm_pager.h>

#include <machine/cpu.h>
#include <machine/frame.h>
#include <machine/md_var.h>
#include <machine/pcb.h>
#include <machine/wasm.h>

/* Bounds of the boot stack and the end of the image, from wasm-ld. */
extern char __stack_low[], __stack_high[], __heap_base[];

/* The user-visible machine is arm64: user space is FreeBSD/arm64. */
const char machine[] = "arm64";
SYSCTL_CONST_STRING(_hw, HW_MACHINE, machine, CTLFLAG_RD | CTLFLAG_CAPRD,
    machine, "Machine class");

struct pcpu __pcpu[MAXCPU];
struct pcpu *wasm_pcpu = &__pcpu[0];

/* Interrupts start disabled; configure_final() (autoconf.c) enables them. */
int wasm_intr_enabled;

/* Pending host interrupts: the host sets bits (machine/wasm.h). */
volatile uint32_t wasm_host_irqs;
u_int wasm_poll_hint_count;

/* The handler of each host interrupt bit (wasm_intr_establish()). */
static struct {
	void	(*fn)(void *);
	void	*arg;
} wasm_intr_handlers[WASM_NIRQ];

int early_boot = 1;
int cold = 1;

static struct trapframe proc0_tf;
static struct pcb pcb0;

static char static_kenv[PAGE_SIZE];
static char wasm_cmdline_buf[4096];

struct kva_md_info kmi;

void wasm_thread_start(struct thread *, struct thread *);
struct thread *wasm_arch_switch(struct thread *, struct thread *, int, int);

/*
 * Power off (shutdown -p, halt -p) ends the kernel: the host's halt code 0
 * (unkernel js/core/wasi.ts). It runs before shutdown_halt, which would
 * wait for a key.
 */
static void
wasm_poweroff(void *arg __unused, int howto)
{
	if ((howto & RB_POWEROFF) != 0)
		wasm_halt(0);
}

static void
cpu_startup(void *dummy __unused)
{
	printf("real memory  = %ju (%ju MB)\n", ptoa((uintmax_t)realmem),
	    ptoa((uintmax_t)realmem) / (1024 * 1024));

	vm_ksubmap_init(&kmi);

	printf("avail memory = %ju (%ju MB)\n",
	    ptoa((uintmax_t)vm_free_count()),
	    ptoa((uintmax_t)vm_free_count()) / (1024 * 1024));

	bufinit();
	vm_pager_bufferinit();
	EVENTHANDLER_REGISTER(shutdown_final, wasm_poweroff, NULL,
	    SHUTDOWN_PRI_LAST);
}
SYSINIT(cpu, SI_SUB_CPU, SI_ORDER_FIRST, cpu_startup, NULL);

/*
 * Install the handler of host interrupt bit irq. It runs as an interrupt
 * filter does: from wasm_poll_irqs(), in a critical section with
 * interrupts disabled, so it may take only spin mutexes and must not
 * sleep; work that needs more goes to a taskqueue or a software interrupt.
 * Each bit has at most one handler.
 */
int
wasm_intr_establish(int irq, void (*fn)(void *), void *arg)
{
	register_t s;
	int error;

	if (irq < 0 || irq >= WASM_NIRQ || fn == NULL)
		return (EINVAL);
	error = 0;
	s = intr_disable();
	if (wasm_intr_handlers[irq].fn != NULL)
		error = EBUSY;
	else {
		wasm_intr_handlers[irq].fn = fn;
		wasm_intr_handlers[irq].arg = arg;
	}
	intr_restore(s);
	return (error);
}

/*
 * Take the pending host interrupts and expired timers. Runs at the poll
 * points (the idle loop, between slices of user code, spin waits, and
 * the CPU_POLL_HINT points: mutex releases and critical section ends) as
 * an interrupt would arrive: in a critical section, with a trap frame
 * that says whether the CPU was in user mode. With interrupts disabled it
 * does nothing.
 */
void
wasm_poll_irqs(void)
{
	struct trapframe kframe, *oframe;
	struct thread *td;
	uint32_t irqs;
	int irq;

	if (!wasm_intr_enabled)
		return;
	td = curthread;
	intr_disable();
	critical_enter();
	td->td_intr_nesting_level++;
	oframe = td->td_intr_frame;
	if (oframe == NULL) {
		memset(&kframe, 0, sizeof(kframe));
		td->td_intr_frame = &kframe;
	}

	wasm_clock_poll();
	irqs = __atomic_exchange_n(&wasm_host_irqs, 0, __ATOMIC_RELAXED);
	/*
	 * A bit without a handler is dropped: the console, for one, polls
	 * its input with a callout.
	 */
	while (irqs != 0) {
		irq = ffs(irqs) - 1;
		irqs &= ~(1u << irq);
		if (wasm_intr_handlers[irq].fn != NULL)
			wasm_intr_handlers[irq].fn(wasm_intr_handlers[irq].arg);
	}

	td->td_intr_frame = oframe;
	td->td_intr_nesting_level--;
	critical_exit();
	intr_enable();
}

void
wasm_spinwait(void)
{
	wasm_poll_irqs();
}

int
cpu_idle_wakeup(int cpu __unused)
{
	return (0);
}

/*
 * A park cycle waits for this thread to reach its point (park.c), in a
 * spin section of its own: a restore leaves the point through the same
 * spin section (wasm_resume()). While the point waits, the idle wait is
 * short, so that it looks again.
 */
void
cpu_idle(int busy)
{
	int64_t timeout;
	bool wait;

	wait = false;
	if (__predict_false(atomic_load_int(&wasm_park_point) != 0)) {
		spinlock_enter();
		wait = wasm_park_idle();
		spinlock_exit();
	}
	spinlock_enter();
	if (!busy)
		cpu_idleclock();
	if (!sched_runnable()) {
		timeout = wasm_clock_timeout();
		if (wait && (timeout < 0 || timeout > WASM_PARK_POINT_POLL_NS))
			timeout = WASM_PARK_POINT_POLL_NS;
		wasm_idle(timeout);
	}
	if (!busy)
		cpu_activeclock();
	spinlock_exit();
	wasm_poll_irqs();
}

void
cpu_halt(void)
{
	intr_disable();
	wasm_halt(1);
}

void
cpu_reset(void)
{
	wasm_halt(2);
}

void
cpu_flush_dcache(void *ptr __unused, size_t len __unused)
{
}

int
cpu_est_clockrate(int cpu_id __unused, uint64_t *rate __unused)
{
	return (EOPNOTSUPP);
}

void
cpu_pcpu_init(struct pcpu *pcpu __unused, int cpuid __unused,
    size_t size __unused)
{
}

void
spinlock_enter(void)
{
	struct thread *td;
	register_t s;

	td = curthread;
	if (td->td_md.md_spinlock_count == 0) {
		s = intr_disable();
		td->td_md.md_spinlock_count = 1;
		td->td_md.md_saved_intr = s;
		critical_enter();
	} else
		td->td_md.md_spinlock_count++;
}

void
spinlock_exit(void)
{
	struct thread *td;
	register_t s;

	td = curthread;
	s = td->td_md.md_saved_intr;
	td->td_md.md_spinlock_count--;
	if (td->td_md.md_spinlock_count == 0) {
		critical_exit();
		intr_restore(s);
	}
}

/* The kernel has no register context to save for a debugger. */
void
makectx(struct trapframe *tf __unused, struct pcb *pcb __unused)
{
}

/*
 * Switch from thread old to thread new. Each thread has its own wasm stack,
 * so the switch itself is the host's (wasm_arch_switch, swtch.S). It
 * returns when another thread switches back to old.
 */
void
cpu_switch(struct thread *old, struct thread *new, struct mtx *mtx)
{
	struct pcb *pcb;
	int isnew;

	pcb = new->td_pcb;
	isnew = (pcb->pcb_flags & PCB_STARTED) == 0;
	pcb->pcb_flags |= PCB_STARTED;

	PCPU_SET(curthread, new);
	PCPU_SET(curpcb, pcb);
	pmap_activate_sw(new);
	atomic_store_rel_ptr((volatile uintptr_t *)&old->td_lock,
	    (uintptr_t)mtx);

	wasm_arch_switch(old, new, isnew, 0);
}

/* As cpu_switch(), for an old thread that never runs again. */
void
cpu_throw(struct thread *old, struct thread *new)
{
	struct pcb *pcb;
	int isnew;

	pcb = new->td_pcb;
	isnew = (pcb->pcb_flags & PCB_STARTED) == 0;
	pcb->pcb_flags |= PCB_STARTED;

	PCPU_SET(curthread, new);
	PCPU_SET(curpcb, pcb);
	pmap_activate_sw(new);

	/* The host drops old's wasm stack; a recycled old starts afresh. */
	if (old != NULL)
		old->td_pcb->pcb_flags &= ~PCB_STARTED;
	wasm_arch_switch(old, new, isnew, 1);
	panic("cpu_throw: a dead thread ran again");
}

/*
 * The first code of a new or unparked thread (park.c), on a new wasm
 * stack (ret_from_fork in swtch.S). Kernel threads run their function and
 * never return here.
 */
static void
wasm_kthread_start(void *arg, struct trapframe *frame __unused)
{
	struct pcb *pcb = ((struct thread *)arg)->td_pcb;

	pcb->pcb_kfunc(pcb->pcb_arg);
}

void
wasm_thread_start(struct thread *prev __unused, struct thread *td)
{
	struct pcb *pcb = td->td_pcb;

	if (pcb->pcb_kfunc != NULL)
		fork_exit(wasm_kthread_start, td, td->td_frame);
	else
		fork_exit(pcb->pcb_func, pcb->pcb_arg, td->td_frame);
	/* A user thread, or a kernel thread that became one (init). */
	wasm_user_mode(td);
}

static void
init_proc0(void)
{
	if ((uintptr_t)__stack_low < 65536)
		panic("initwasm: the boot stack overlaps the unused first 64 KiB");
	proc_linkup0(&proc0, &thread0);
	thread0.td_kstack = __stack_low;
	thread0.td_kstack_pages = (__stack_high - __stack_low) / PAGE_SIZE;
	thread0.td_pcb = &pcb0;
	thread0.td_pcb->pcb_flags = PCB_STARTED;
	thread0.td_frame = &proc0_tf;
	PCPU_SET(curpcb, thread0.td_pcb);
}

/*
 * Boot arguments: the host's command line holds kernel environment
 * variables (name=value) and boot flags (-s, -v, ...).
 */
static void
init_kenv(void)
{
	init_static_kenv(static_kenv, sizeof(static_kenv));
	if (wasm_cmdline(wasm_cmdline_buf, sizeof(wasm_cmdline_buf)) != 0)
		boothowto |= boot_parse_cmdline(wasm_cmdline_buf);
}

#ifdef MD_ROOT_MEM
extern u_char *mfs_root;
extern int mfs_root_size;
#endif

/*
 * The host's initrd (a file it offers over WASI) is the root file system
 * image: read it to the top of memory and hand it to md(4) as md0.
 */
static void
init_initrd(vm_paddr_t memsize)
{
#ifdef MD_ROOT_MEM
	vm_paddr_t base;
	uint64_t size;

	size = wasm_initrd_size();
	if (size == 0)
		return;
	if (size > INT_MAX || size > memsize / 2) {
		printf("initrd: %ju bytes is too large, ignored\n",
		    (uintmax_t)size);
		return;
	}
	base = trunc_page(memsize - size);
	if (wasm_initrd_read((void *)(uintptr_t)base, size) != 0) {
		printf("initrd: cannot read it, ignored\n");
		return;
	}
	physmem_exclude_region(base, memsize - base,
	    EXFLAG_NOALLOC | EXFLAG_NODUMP);
	mfs_root = (u_char *)(uintptr_t)base;
	mfs_root_size = size;
#endif
}

/*
 * A kernel map address must stay out of bounds when the 32-bit kernel
 * drops its high 32 bits: the map lies in one 4 GiB-aligned window, above
 * the largest memory in its low 32 bits.
 */
CTASSERT((VM_MIN_KERNEL_ADDRESS >> 32) == ((VM_MAX_KERNEL_ADDRESS - 1) >> 32));
CTASSERT(WASM_MEMORY_MAX <= (VM_MIN_KERNEL_ADDRESS & 0xffffffffUL));

static void
init_physmem(void)
{
	vm_paddr_t memsize, kernend;

	memsize = (vm_paddr_t)__builtin_wasm_memory_size(0) * 65536;
	kernend = round_page((vm_paddr_t)(uintptr_t)__heap_base);
	if (memsize > WASM_MEMORY_MAX)
		panic("initwasm: %ju bytes of memory, more than the %ju the "
		    "kernel map leaves", (uintmax_t)memsize,
		    (uintmax_t)WASM_MEMORY_MAX);

	physmem_hardware_region(0, memsize);
	/* The unused first 64 KiB and the kernel image. */
	physmem_exclude_region(0, kernend, EXFLAG_NOALLOC | EXFLAG_NODUMP);
	init_initrd(memsize);
}

void
initwasm(void)
{
	struct pcpu *pcpup;

	pcpup = &__pcpu[0];
	pcpu_init(pcpup, 0, sizeof(struct pcpu));
	wasm_pcpu = pcpup;
	PCPU_SET(curthread, &thread0);

	init_kenv();
	/* The console needs nothing else, so that early panics are seen. */
	cninit();
	init_physmem();

	sched_instance_select();
	init_param1();

	wasm_kwemu_init();
	pmap_bootstrap();
	physmem_init_kernel_globals();

	init_proc0();

	/* pmap_bootstrap() took msgbufp and the dpcpu area from memory. */
	msgbufinit(msgbufp, msgbufsize);
	mutex_init();
	init_param2(physmem);
	kdb_init();

	early_boot = 0;
}
