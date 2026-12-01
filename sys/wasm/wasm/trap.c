/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * User mode. A user thread's "return to user space" is a loop around
 * kw_run(): kwemu executes its arm64 code until an event (a syscall, a
 * page fault, an illegal instruction, the end of a slice or a host
 * interrupt), and the kernel handles the event as the corresponding
 * exception on arm64 would be handled (arm64's trap.c), then runs on.
 *
 * Time and host events are polled: every KW_SLICE instructions of user
 * code (each kernel entry counts KW_ENTRY_COST of them, so a loop that
 * keeps entering the kernel still ends its slice) the kernel takes host
 * interrupts and expired timers, and at least every KW_YIELD_NS it lets
 * the host's event loop run. The numbers are unkernel's (traps.c).
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/ktr.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/ptrace.h>
#include <sys/signalvar.h>
#include <sys/syscall.h>
#include <sys/sysent.h>
#include <sys/uio.h>

#include <vm/vm.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <vm/vm_map.h>
#include <vm/vm_param.h>
#include <vm/vm_extern.h>

#include <machine/elf.h>
#include <machine/frame.h>
#include <machine/kw_emu.h>
#include <machine/md_var.h>
#include <machine/pcb.h>
#include <machine/wasm.h>

#define	KW_SLICE	200000ULL
#define	KW_ENTRY_COST	1000ULL
#define	KW_YIELD_NS	(20 * 1000 * 1000ULL)

/* PSTATE.{N,Z,C,V}: the only PSTATE bits kwemu keeps in kw_regs.nzcv. */
#define	PSR_NZCV	0xf0000000u

_Static_assert(sizeof(struct kw_regs) == __offsetof(struct trapframe, tf_esr),
    "the trap frame starts with struct kw_regs");

/* CPU 0's kwemu state, owned by the kernel (kw_emu.h: KW_CPU_SIZE). */
static uint8_t wasm_kw_cpu0[KW_CPU_SIZE] __aligned(64);
struct kw_cpu *wasm_kw_cpu;

static uint64_t wasm_last_yield_ns;

/* Set up kwemu for CPU 0. Called once at boot. */
void
wasm_kwemu_init(void)
{
	uint64_t isa;

	if (kw_abi_version() != KW_ABI_VERSION)
		panic("kwemu ABI version %u, the kernel needs %u",
		    kw_abi_version(), KW_ABI_VERSION);
	wasm_kw_cpu = (struct kw_cpu *)wasm_kw_cpu0;
	kw_cpu_init(wasm_kw_cpu);
	wasm_kw_cpu->phys_base = 0;
	wasm_kw_cpu->irq_pending = &wasm_host_irqs;

	isa = kw_set_isa(wasm_kw_cpu, kw_isa_supported());
	elf_hwcap = HWCAP_FP | HWCAP_ASIMD | HWCAP_EVTSTRM | HWCAP_CPUID;
	if ((isa & KW_ISA_AES) != 0)
		elf_hwcap |= HWCAP_AES;
	if ((isa & KW_ISA_PMULL) != 0)
		elf_hwcap |= HWCAP_PMULL;
	if ((isa & KW_ISA_SHA1) != 0)
		elf_hwcap |= HWCAP_SHA1;
	if ((isa & KW_ISA_SHA2) != 0)
		elf_hwcap |= HWCAP_SHA2;
	if ((isa & KW_ISA_CRC32) != 0)
		elf_hwcap |= HWCAP_CRC32;
	if ((isa & KW_ISA_LSE) != 0)
		elf_hwcap |= HWCAP_ATOMICS;
	if ((isa & KW_ISA_SHA512) != 0)
		elf_hwcap |= HWCAP_SHA512;
	if ((isa & KW_ISA_SHA3) != 0)
		elf_hwcap |= HWCAP_SHA3;
}

static void
call_trapsignal(struct thread *td, int sig, int code, void *addr, int trapno)
{
	ksiginfo_t ksi;

	ksiginfo_init_trap(&ksi);
	ksi.ksi_signo = sig;
	ksi.ksi_code = code;
	ksi.ksi_addr = addr;
	ksi.ksi_trapno = trapno;
	ksi.ksi_flags |= KSI_EXCEPT;
	trapsignal(td, &ksi);
}

/* As arm64's: the number in x8, the arguments in x0-x7. */
int
cpu_fetch_syscall_args(struct thread *td)
{
	struct proc *p;
	syscallarg_t *ap, *dst_ap;
	struct syscall_args *sa;

	p = td->td_proc;
	sa = &td->td_sa;
	ap = td->td_frame->tf_x;
	dst_ap = &sa->args[0];

	sa->code = td->td_frame->tf_x[8];
	sa->original_code = sa->code;

	if (__predict_false(sa->code == SYS_syscall ||
	    sa->code == SYS___syscall))
		sa->code = *ap++;
	else
		*dst_ap++ = *ap++;

	if (__predict_false(sa->code >= p->p_sysent->sv_size))
		sa->callp = &nosys_sysent;
	else
		sa->callp = &p->p_sysent->sv_table[sa->code];

	KASSERT(sa->callp->sy_narg <= nitems(sa->args),
	    ("Syscall %d takes too many arguments", sa->code));

	memcpy(dst_ap, ap, (nitems(sa->args) - 1) * sizeof(*dst_ap));

	td->td_retval[0] = 0;
	td->td_retval[1] = 0;

	return (0);
}

#include "../../kern/subr_syscall.c"

/* A page fault of user code at addr: kwemu's KW_EV_FAULT. */
static void
user_fault(struct thread *td, struct trapframe *tf, uint64_t addr,
    uint32_t access)
{
	vm_map_t map;
	vm_prot_t ftype;
	int error, sig, ucode;

	switch (access) {
	case KW_ACCESS_WRITE:
		ftype = VM_PROT_WRITE;
		break;
	case KW_ACCESS_EXEC:
		ftype = VM_PROT_EXECUTE;
		break;
	default:
		ftype = VM_PROT_READ;
		break;
	}

	map = &td->td_proc->p_vmspace->vm_map;
	if (addr >= VM_MAXUSER_ADDRESS) {
		call_trapsignal(td, SIGSEGV, SEGV_MAPERR, (void *)addr,
		    KW_EV_FAULT);
		return;
	}

	/*
	 * Referenced and dirty bits are kept in software: pmap_fault()
	 * returns nonzero when setting them was all the access needed.
	 */
	if (pmap_fault(map->pmap, addr, ftype))
		return;

	error = vm_fault_trap(map, addr, ftype, VM_FAULT_NORMAL, &sig, &ucode);
	if (error != KERN_SUCCESS)
		call_trapsignal(td, sig, ucode, (void *)addr, KW_EV_FAULT);
}

/* The end of a slice or a host interrupt. */
static void
user_poll(struct thread *td, struct trapframe *tf)
{
	struct trapframe *oframe;
	uint64_t now;

	KASSERT(wasm_intr_enabled, ("user_poll: interrupts disabled"));
	oframe = td->td_intr_frame;
	td->td_intr_frame = tf;
	wasm_poll_irqs();
	td->td_intr_frame = oframe;

	now = wasm_monotonic_ns();
	if (now - wasm_last_yield_ns >= KW_YIELD_NS) {
		wasm_yield();
		wasm_last_yield_ns = wasm_monotonic_ns();
	}
}

/*
 * Run td's user code. Called on the thread's own wasm stack after
 * fork_exit(); exec returns through syscallret() into the same loop, and
 * exit switches away for good. Never returns.
 */
void
wasm_user_mode(struct thread *td)
{
	struct kw_cpu *cpu;
	struct trapframe *tf;
	uint32_t ev;

	cpu = wasm_kw_cpu;
	tf = td->td_frame;
	if (cpu->budget == 0)
		cpu->budget = KW_SLICE;
	/* The frame is a user frame from here on, also before the first run. */
	tf->tf_flags = TF_USER;

	for (;;) {
		/* A park-and-resume cycle parks the thread here (park.c). */
		if (__predict_false(atomic_load_int(&wasm_park_users) != 0))
			wasm_park_user(td);
		/* Leave the kernel: deliver pending ASTs (signals, preemption). */
		while (td->td_ast != 0)
			ast(tf);
		/* kwemu requires the PSTATE bits other than NZCV to be zero. */
		tf->tf_spsr &= PSR_NZCV;

		ev = kw_run(cpu, (struct kw_regs *)tf);

		tf->tf_esr = ev;
		tf->tf_far = cpu->ev.addr;
		kw_clear_reservation(cpu);

		switch (ev) {
		case KW_EV_SYSCALL:
			cpu->budget -= MIN(cpu->budget, KW_ENTRY_COST);
			wasm_park_syscall(td, tf);
			syscallenter(td);
			syscallret(td);
			break;
		case KW_EV_FAULT:
			cpu->budget -= MIN(cpu->budget, KW_ENTRY_COST);
			user_fault(td, tf, cpu->ev.addr, cpu->ev.access);
			userret(td, tf);
			break;
		case KW_EV_ILLEGAL:
			call_trapsignal(td, SIGILL, ILL_ILLOPC,
			    (void *)tf->tf_elr, ev);
			userret(td, tf);
			break;
		case KW_EV_BREAKPOINT:
			call_trapsignal(td, SIGTRAP, TRAP_BRKPT,
			    (void *)tf->tf_elr, ev);
			userret(td, tf);
			break;
		case KW_EV_MISALIGNED:
			call_trapsignal(td, SIGBUS, BUS_ADRALN,
			    (void *)cpu->ev.addr, ev);
			userret(td, tf);
			break;
		/*
		 * After a slice or an interrupt, userret() runs as after any
		 * other kernel entry; it also resets td_pticks.
		 */
		case KW_EV_BUDGET:
			cpu->budget = KW_SLICE;
			user_poll(td, tf);
			userret(td, tf);
			break;
		case KW_EV_INTERRUPT:
			user_poll(td, tf);
			userret(td, tf);
			break;
		default:
			panic("kw_run: unknown event %u", ev);
		}
	}
}
