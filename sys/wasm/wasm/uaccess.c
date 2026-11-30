/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * Kernel access to user memory.
 *
 * The kernel has no MMU: it cannot dereference a user address.  Each access
 * walks the current process's page tables in software, page by page, with
 * the checks the user access itself would get (pmap_uaccess_begin()), and
 * copies through the direct map while the pmap lock keeps the mapping in
 * place.  A page that is missing, or lacks the permission or the
 * accessed/dirty bits, goes through vm_fault() as a page fault taken in
 * kernel mode would, and the access is retried.
 *
 * Addresses at or above VM_MAXUSER_ADDRESS are refused.  The kernel's own
 * address ranges (the direct map from 0 and the unbacked kernel map) lie
 * numerically inside the user range, so a kernel pointer passed here by
 * mistake is not refused: it reaches whatever the user mapped at that
 * address, never kernel memory.
 *
 * Every access takes the pmap mutex, the nofault variants included, so
 * callers must not hold spin locks.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/proc.h>

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_extern.h>
#include <vm/vm_map.h>

#include <machine/atomic.h>
#include <machine/vmparam.h>

/*
 * How many times one page is faulted in before giving up.  A successful
 * fault leaves the page mapped; only a concurrent unmap by another thread
 * or the page daemon can undo it before the retry.
 */
#define	UACCESS_FAULT_TRIES	4

/*
 * Look up the user page at va for an access of type prot and return its
 * direct map address with the pmap locked, or NULL if the access faults.
 */
static void *
uaccess_begin(pmap_t *pmapp, vm_offset_t va, vm_prot_t prot)
{
	struct thread *td;
	vm_map_t map;
	pmap_t pmap;
	void *p;
	int tries;

	if (va >= VM_MAXUSER_ADDRESS)
		return (NULL);
	td = curthread;
	map = &td->td_proc->p_vmspace->vm_map;
	pmap = vmspace_pmap(td->td_proc->p_vmspace);
	for (tries = 0;; tries++) {
		p = pmap_uaccess_begin(pmap, va, prot);
		if (p != NULL) {
			*pmapp = pmap;
			return (p);
		}
		if (tries == UACCESS_FAULT_TRIES ||
		    (td->td_pflags & TDP_NOFAULTING) != 0)
			return (NULL);
		/* As a page fault taken in kernel mode would. */
		if (td->td_critnest != 0 ||
		    WITNESS_CHECK(WARN_SLEEPOK | WARN_GIANTOK, NULL,
		    "user access fault at %#lx", va) != 0)
			panic("user access fault at %#lx in a critical section "
			    "or with non-sleepable locks held", va);
		if (vm_fault(map, trunc_page(va), prot, VM_FAULT_NORMAL,
		    NULL) != KERN_SUCCESS)
			return (NULL);
	}
}

/*
 * Copy len bytes between kernel address kaddr and user address uaddr, in
 * the direction prot gives: VM_PROT_READ copies in, VM_PROT_WRITE copies
 * out.
 */
static int
uaccess_copy(vm_offset_t uaddr, void *kaddr, size_t len, vm_prot_t prot)
{
	pmap_t pmap;
	char *kp, *up;
	size_t n;

	if (uaddr > VM_MAXUSER_ADDRESS || len > VM_MAXUSER_ADDRESS - uaddr)
		return (EFAULT);
	kp = kaddr;
	while (len > 0) {
		n = MIN(len, PAGE_SIZE - (uaddr & PAGE_MASK));
		up = uaccess_begin(&pmap, uaddr, prot);
		if (up == NULL)
			return (EFAULT);
		if (prot == VM_PROT_WRITE)
			memcpy(up, kp, n);
		else
			memcpy(kp, up, n);
		pmap_uaccess_end(pmap);
		uaddr += n;
		kp += n;
		len -= n;
	}
	return (0);
}

int
copyin(const void *udaddr, void *kaddr, size_t len)
{

	return (uaccess_copy((vm_offset_t)udaddr, kaddr, len, VM_PROT_READ));
}

int
copyout(const void *kaddr, void *udaddr, size_t len)
{

	return (uaccess_copy((vm_offset_t)udaddr, __DECONST(void *, kaddr),
	    len, VM_PROT_WRITE));
}

/*
 * Copy a NUL-terminated string of at most maxlen bytes, the NUL included,
 * from user space.  ENAMETOOLONG if there is no NUL in maxlen bytes.
 */
int
copyinstr(const void *udaddr, void *kaddr, size_t maxlen, size_t *lencopied)
{
	vm_offset_t uaddr;
	pmap_t pmap;
	char *kp, *up;
	size_t copied, i, n;
	int error;

	uaddr = (vm_offset_t)udaddr;
	kp = kaddr;
	copied = 0;
	error = ENAMETOOLONG;
	while (copied < maxlen) {
		n = MIN(maxlen - copied, PAGE_SIZE - (uaddr & PAGE_MASK));
		up = uaccess_begin(&pmap, uaddr, VM_PROT_READ);
		if (up == NULL) {
			error = EFAULT;
			break;
		}
		for (i = 0; i < n; i++) {
			if ((kp[copied + i] = up[i]) == '\0')
				break;
		}
		pmap_uaccess_end(pmap);
		if (i < n) {
			copied += i + 1;
			error = 0;
			break;
		}
		copied += n;
		uaddr += n;
	}
	if (lencopied != NULL)
		*lencopied = copied;
	return (error);
}

int
fubyte(volatile const void *base)
{
	uint8_t val;

	if (uaccess_copy((vm_offset_t)base, &val, sizeof(val), VM_PROT_READ) != 0)
		return (-1);
	return (val);
}

int
fuword16(volatile const void *base)
{
	uint16_t val;

	if (uaccess_copy((vm_offset_t)base, &val, sizeof(val), VM_PROT_READ) != 0)
		return (-1);
	return (val);
}

int
fueword32(volatile const void *base, int32_t *val)
{
	int32_t v;

	if (uaccess_copy((vm_offset_t)base, &v, sizeof(v), VM_PROT_READ) != 0)
		return (-1);
	*val = v;
	return (0);
}

int
fueword64(volatile const void *base, int64_t *val)
{
	int64_t v;

	if (uaccess_copy((vm_offset_t)base, &v, sizeof(v), VM_PROT_READ) != 0)
		return (-1);
	*val = v;
	return (0);
}

int
fueword(volatile const void *base, long *val)
{
	long v;

	if (uaccess_copy((vm_offset_t)base, &v, sizeof(v), VM_PROT_READ) != 0)
		return (-1);
	*val = v;
	return (0);
}

int
subyte(volatile void *base, int byte)
{
	uint8_t val;

	val = byte;
	return (uaccess_copy((vm_offset_t)base, &val, sizeof(val), VM_PROT_WRITE) != 0 ?
	    -1 : 0);
}

int
suword16(volatile void *base, int word)
{
	uint16_t val;

	val = word;
	return (uaccess_copy((vm_offset_t)base, &val, sizeof(val), VM_PROT_WRITE) != 0 ?
	    -1 : 0);
}

int
suword32(volatile void *base, int32_t word)
{

	return (uaccess_copy((vm_offset_t)base, &word, sizeof(word), VM_PROT_WRITE) != 0 ?
	    -1 : 0);
}

int
suword64(volatile void *base, int64_t word)
{

	return (uaccess_copy((vm_offset_t)base, &word, sizeof(word), VM_PROT_WRITE) != 0 ?
	    -1 : 0);
}

int
suword(volatile void *base, long word)
{

	return (uaccess_copy((vm_offset_t)base, &word, sizeof(word), VM_PROT_WRITE) != 0 ?
	    -1 : 0);
}

/*
 * Compare and set a naturally aligned user word.  Return -1 on a fault, 0
 * otherwise, with the value found in *oldvalp: the store happened if it
 * equals oldval.
 */
int
casueword32(volatile uint32_t *base, uint32_t oldval, uint32_t *oldvalp,
    uint32_t newval)
{
	volatile uint32_t *p;
	pmap_t pmap;
	uint32_t cur;

	if (((vm_offset_t)base & (sizeof(*base) - 1)) != 0)
		return (-1);
	p = uaccess_begin(&pmap, (vm_offset_t)base,
	    VM_PROT_READ | VM_PROT_WRITE);
	if (p == NULL)
		return (-1);
	cur = oldval;
	(void)atomic_fcmpset_32(p, &cur, newval);
	pmap_uaccess_end(pmap);
	*oldvalp = cur;
	return (0);
}

int
casueword(volatile u_long *base, u_long oldval, u_long *oldvalp,
    u_long newval)
{
	volatile u_long *p;
	pmap_t pmap;
	u_long cur;

	if (((vm_offset_t)base & (sizeof(*base) - 1)) != 0)
		return (-1);
	p = uaccess_begin(&pmap, (vm_offset_t)base,
	    VM_PROT_READ | VM_PROT_WRITE);
	if (p == NULL)
		return (-1);
	cur = oldval;
	(void)atomic_fcmpset_long(p, &cur, newval);
	pmap_uaccess_end(pmap);
	*oldvalp = cur;
	return (0);
}
