/*-
 * Copyright (c) 1990 The Regents of the University of California.
 * All rights reserved.
 * Copyright (c) 1994 John S. Dyson
 * All rights reserved.
 *
 * This code is derived from software contributed to Berkeley by
 * William Jolitz.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the University nor the names of its contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE REGENTS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE REGENTS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 *	from: FreeBSD: src/sys/i386/include/vmparam.h,v 1.33 2000/03/30
 */

#ifndef	_MACHINE_VMPARAM_H_
#define	_MACHINE_VMPARAM_H_

/*
 * Virtual memory related constants, all in bytes
 */
#ifndef MAXTSIZ
#define	MAXTSIZ		(1*1024*1024*1024)	/* max text size */
#endif
#ifndef DFLDSIZ
#define	DFLDSIZ		(128*1024*1024)		/* initial data size limit */
#endif
#ifndef MAXDSIZ
#define	MAXDSIZ		(1*1024*1024*1024)	/* max data size */
#endif
#ifndef DFLSSIZ
#define	DFLSSIZ		(128*1024*1024)		/* initial stack size limit */
#endif
#ifndef MAXSSIZ
#define	MAXSSIZ		(1*1024*1024*1024)	/* max stack size */
#endif
#ifndef SGROWSIZ
#define	SGROWSIZ	(128*1024)		/* amount to grow stack */
#endif

/*
 * The physical address space is sparsely populated.
 */
#define	VM_PHYSSEG_SPARSE

/*
 * The number of PHYSSEG entries.
 */
#define	VM_PHYSSEG_MAX		64

/*
 * Create two free page pools: VM_FREEPOOL_DEFAULT is the default pool
 * from which physical pages are allocated and VM_FREEPOOL_DIRECT is
 * the pool from which physical pages for small UMA objects are
 * allocated.
 */
#define	VM_NFREEPOOL		2
#define	VM_FREEPOOL_DEFAULT	0
#define	VM_FREEPOOL_DIRECT	1

/*
 * Create one free page list: VM_FREELIST_DEFAULT is for all physical
 * pages.
 */
#define	VM_NFREELIST		1
#define	VM_FREELIST_DEFAULT	0

/*
 * An allocation size of 16MB is supported in order to optimize the
 * use of the direct map by UMA.  Specifically, a cache line contains
 * at most four TTEs, collectively mapping 16MB of physical memory.
 * By reducing the number of distinct 16MB "pages" that are used by UMA,
 * the physical memory allocator reduces the likelihood of both 4MB
 * page TLB misses and cache misses caused by 4MB page TLB misses.
 */
#define	VM_NFREEORDER		12

/*
 * No superpages, so no superpage reservations: kwemu honours leaves only at
 * the last page table level.
 */
#ifndef	VM_NRESERVLEVEL
#define	VM_NRESERVLEVEL		0
#endif

/**
 * Address space layout.
 *
 * The kernel and each user process have separate address spaces.
 *
 * The kernel has no MMU.  All memory it touches is reached through the
 * direct map, where a virtual address equals the physical address (the
 * offset in the wasm linear memory):
 *
 * 0x0000000000000000 - dmap_max_addr         direct map of all memory
 * 0x00000100c0000000 - 0x00000100ffffffff    1GB kernel map (never backed)
 *
 * The kernel map is bookkeeping only: kva_alloc() and kernel_map hand out
 * addresses there, above the largest possible memory, and no access to
 * them succeeds.  The kernel also runs lowered to 32-bit memory (Binaryen's
 * --memory64-lowering), which drops the high 32 bits of every address
 * without a check: the low 32 bits of the kernel map lie above
 * WASM_MEMORY_MAX, so its addresses are out of bounds either way.  The boot
 * code checks that memory ends at or below WASM_MEMORY_MAX.
 *
 * User address spaces use RISC-V Sv48 page tables, walked by kwemu:
 *
 * 0x0000000000000000 - 0x0000ffffffffffff    256TB user map
 *
 * VM_MIN_ADDRESS and VM_MAX_ADDRESS define the start and end of the entire
 * 64 bit address space, mostly just for convenience.
 *
 * VM_MIN_KERNEL_ADDRESS and VM_MAX_KERNEL_ADDRESS define the start and end of
 * the kernel map.
 *
 * VM_MIN_USER_ADDRESS and VM_MAX_USER_ADDRESS define the start and end of the
 * user address space.
 */
#define	VM_MIN_ADDRESS		(0x0000000000000000UL)
#define	VM_MAX_ADDRESS		(0xffffffffffffffffUL)

#define	VM_MIN_KERNEL_ADDRESS	(0x00000100c0000000UL)
#define	VM_MAX_KERNEL_ADDRESS	(0x0000010100000000UL)

/* The largest linear memory: below the kernel map's low 32 bits. */
#define	WASM_MEMORY_MAX		(VM_MIN_KERNEL_ADDRESS & 0xffffffffUL)

#define	DMAP_MIN_ADDRESS	(0x0000000000000000UL)
#define	DMAP_MAX_ADDRESS	(VM_MIN_KERNEL_ADDRESS)

#define	DMAP_MIN_PHYSADDR	(0)
#define	DMAP_MAX_PHYSADDR	(dmap_phys_max)

/* True if pa is in the dmap range */
#define	PHYS_IN_DMAP(pa)	((vm_paddr_t)(pa) < DMAP_MAX_PHYSADDR)
/* True if va is in the dmap range */
#define	VIRT_IN_DMAP(va)	((uintptr_t)(va) < dmap_max_addr)

#define	PMAP_HAS_DMAP	1
#define	PHYS_TO_DMAP_ADDR(pa)						\
({									\
	KASSERT(PHYS_IN_DMAP(pa),					\
	    ("%s: PA out of range, PA: 0x%lx", __func__,		\
	    (vm_paddr_t)(pa)));						\
	(vm_offset_t)(pa);						\
})
#define	PHYS_TO_DMAP(x)		((void *)PHYS_TO_DMAP_ADDR(x))

#define	DMAP_TO_PHYS(va)						\
({									\
	uintptr_t _va = (uintptr_t)(va);				\
									\
	KASSERT(VIRT_IN_DMAP(_va),					\
	    ("%s: VA out of range, VA: %p", __func__, (void *)_va));	\
	(vm_paddr_t)_va;						\
})

#define	VM_MIN_USER_ADDRESS	(0x0000000000000000UL)
#define	VM_MAX_USER_ADDRESS	(0x0001000000000000UL)

#define	VM_MINUSER_ADDRESS	(VM_MIN_USER_ADDRESS)
#define	VM_MAXUSER_ADDRESS	(VM_MAX_USER_ADDRESS)

#define	KERNBASE		(0)
#define	SHAREDPAGE		(VM_MAX_USER_ADDRESS - PAGE_SIZE)
#define	USRSTACK		SHAREDPAGE

/*
 * How many physical pages per kmem arena virtual page.
 */
#ifndef VM_KMEM_SIZE_SCALE
#define	VM_KMEM_SIZE_SCALE	(1)
#endif

/*
 * Optional ceiling (in bytes) on the size of the kmem arena.  Kernel memory
 * comes from the direct map (VM_KVA_FLAT), so the ceiling is memory's.
 */
#ifndef VM_KMEM_SIZE_MAX
#define	VM_KMEM_SIZE_MAX	WASM_MEMORY_MAX
#endif

/*
 * Initial pagein size of beginning of executable file.
 */
#ifndef	VM_INITIAL_PAGEIN
#define	VM_INITIAL_PAGEIN	16
#endif

#define UMA_USE_DMAP

/*
 * The kernel has no MMU of its own and touches memory only through the
 * direct map.  Under VM_KVA_FLAT the MI code hands out physically
 * contiguous memory at its direct map address wherever it would otherwise
 * map pages into kernel virtual address space, and kva_alloc() addresses
 * serve only as tokens that are never backed.
 */
#define	VM_KVA_FLAT

#ifndef LOCORE
extern vm_paddr_t dmap_phys_max;
extern vm_offset_t dmap_max_addr;
#endif

#define	ZERO_REGION_SIZE	(64 * 1024)	/* 64KB */

/*
 * No non-transparent large page support in the pmap.
 */
#define	PMAP_HAS_LARGEPAGES	0

/*
 * Need a page dump array for minidump.
 */
#define MINIDUMP_PAGE_TRACKING	1
#define MINIDUMP_STARTUP_PAGE_TRACKING 1

#endif /* !_MACHINE_VMPARAM_H_ */
