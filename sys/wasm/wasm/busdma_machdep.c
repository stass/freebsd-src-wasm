/*-
 * Copyright (c) 1997, 1998 Justin T. Gibbs.
 * Copyright (c) 2013, 2015 The FreeBSD Foundation
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 * All rights reserved.
 *
 * Portions of this software were developed by Konstantin Belousov
 * <kib@FreeBSD.org> and by Semihalf under sponsorship from the FreeBSD
 * Foundation.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions, and the following disclaimer,
 *    without modification, immediately at the beginning of the file.
 * 2. The name of the author may not be used to endorse or promote products
 *    derived from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE FOR
 * ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*
 * busdma(9) for wasm: the identity over the direct map. Every device is
 * the host, which reads and writes the kernel's linear memory in place, so
 * a bus address is the physical address, which is the kernel virtual
 * address (DMAP_MIN_ADDRESS is 0), and there is no cache to maintain and
 * no IOMMU. Nothing is bounced: memory that breaks a tag's constraints
 * (an address above lowaddr, a segment start off its alignment, more
 * segments than it allows) fails the load with EFBIG, as a bounce
 * implementation out of bounce pages would. The common tag code is
 * arm64's (busdma_machdep.c).
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/memdesc.h>
#include <sys/mutex.h>
#include <vm/vm.h>
#include <vm/vm_extern.h>
#include <vm/vm_phys.h>
#include <vm/pmap.h>

#include <machine/atomic.h>
#include <machine/bus.h>
#include <machine/bus_dma_impl.h>

struct bus_dma_tag {
	struct bus_dma_tag_common common;
	bus_dma_segment_t	*segments;	/* loads without their own */
};

static MALLOC_DEFINE(M_BUSDMA, "busdma", "busdma metadata");

int
common_bus_dma_tag_create(struct bus_dma_tag_common *parent,
    bus_size_t alignment, bus_addr_t boundary, bus_addr_t lowaddr,
    bus_addr_t highaddr, bus_size_t maxsize, int nsegments,
    bus_size_t maxsegsz, int flags, bus_dma_lock_t *lockfunc,
    void *lockfuncarg, size_t sz, void **dmat)
{
	void *newtag;
	struct bus_dma_tag_common *common;

	KASSERT(sz >= sizeof(struct bus_dma_tag_common), ("sz"));
	*dmat = NULL;
	if (boundary != 0 && boundary < maxsegsz)
		maxsegsz = boundary;
	if (maxsegsz == 0)
		return (EINVAL);

	newtag = malloc(sz, M_DEVBUF, M_ZERO | M_NOWAIT);
	if (newtag == NULL)
		return (ENOMEM);

	common = newtag;
	common->impl = &bus_dma_ident_impl;
	common->alignment = alignment;
	common->boundary = boundary;
	common->lowaddr = trunc_page((vm_paddr_t)lowaddr) + (PAGE_SIZE - 1);
	common->highaddr = trunc_page((vm_paddr_t)highaddr) + (PAGE_SIZE - 1);
	common->maxsize = maxsize;
	common->nsegments = nsegments;
	common->maxsegsz = maxsegsz;
	common->flags = flags;
	if (lockfunc != NULL) {
		common->lockfunc = lockfunc;
		common->lockfuncarg = lockfuncarg;
	} else {
		common->lockfunc = _busdma_dflt_lock;
		common->lockfuncarg = NULL;
	}

	/* Take into account any restrictions imposed by our parent tag. */
	if (parent != NULL) {
		common->impl = parent->impl;
		common->lowaddr = MIN(parent->lowaddr, common->lowaddr);
		common->highaddr = MAX(parent->highaddr, common->highaddr);
		common->alignment = MAX(parent->alignment, common->alignment);
		if (common->boundary == 0)
			common->boundary = parent->boundary;
		else if (parent->boundary != 0) {
			common->boundary = MIN(parent->boundary,
			    common->boundary);
		}
		common->domain = parent->domain;
	}
	common->domain = vm_phys_domain_match(common->domain, 0ul,
	    common->lowaddr);
	*dmat = common;
	return (0);
}

int
bus_dma_tag_create(bus_dma_tag_t parent, bus_size_t alignment,
    bus_addr_t boundary, bus_addr_t lowaddr, bus_addr_t highaddr,
    bus_dma_filter_t *filter, void *filterarg, bus_size_t maxsize,
    int nsegments, bus_size_t maxsegsz, int flags, bus_dma_lock_t *lockfunc,
    void *lockfuncarg, bus_dma_tag_t *dmat)
{
	struct bus_dma_impl *impl;

	/* Filters are no longer supported. */
	if (filter != NULL || filterarg != NULL)
		return (EINVAL);
	impl = parent == NULL ? &bus_dma_ident_impl :
	    ((struct bus_dma_tag_common *)parent)->impl;
	return (impl->tag_create(parent, alignment, boundary, lowaddr,
	    highaddr, maxsize, nsegments, maxsegsz, flags, lockfunc,
	    lockfuncarg, dmat));
}

void
bus_dma_template_clone(bus_dma_template_t *t, bus_dma_tag_t dmat)
{
	struct bus_dma_tag_common *common;

	if (t == NULL || dmat == NULL)
		return;

	common = (struct bus_dma_tag_common *)dmat;

	t->alignment = common->alignment;
	t->boundary = common->boundary;
	t->lowaddr = common->lowaddr;
	t->highaddr = common->highaddr;
	t->maxsize = common->maxsize;
	t->nsegments = common->nsegments;
	t->maxsegsize = common->maxsegsz;
	t->flags = common->flags;
	t->lockfunc = common->lockfunc;
	t->lockfuncarg = common->lockfuncarg;
}

int
bus_dma_tag_destroy(bus_dma_tag_t dmat)
{
	struct bus_dma_tag_common *tc;

	tc = (struct bus_dma_tag_common *)dmat;
	return (tc->impl->tag_destroy(dmat));
}

int
bus_dma_tag_set_domain(bus_dma_tag_t dmat, int domain)
{
	struct bus_dma_tag_common *tc;

	tc = (struct bus_dma_tag_common *)dmat;
	domain = vm_phys_domain_match(domain, 0ul, tc->lowaddr);
	if (domain == tc->domain)
		return (0);
	tc->domain = domain;
	return (tc->impl->tag_set_domain(dmat));
}

static int
ident_tag_create(bus_dma_tag_t parent, bus_size_t alignment,
    bus_addr_t boundary, bus_addr_t lowaddr, bus_addr_t highaddr,
    bus_size_t maxsize, int nsegments, bus_size_t maxsegsz, int flags,
    bus_dma_lock_t *lockfunc, void *lockfuncarg, bus_dma_tag_t *dmat)
{
	bus_dma_tag_t newtag;
	int error;

	*dmat = NULL;
	if (nsegments <= 0)
		return (EINVAL);
	error = common_bus_dma_tag_create(parent != NULL ? &parent->common :
	    NULL, alignment, boundary, lowaddr, highaddr, maxsize, nsegments,
	    maxsegsz, flags, lockfunc, lockfuncarg, sizeof(struct bus_dma_tag),
	    (void **)&newtag);
	if (error != 0)
		return (error);
	newtag->segments = mallocarray(nsegments, sizeof(bus_dma_segment_t),
	    M_BUSDMA, M_NOWAIT);
	if (newtag->segments == NULL) {
		free(newtag, M_DEVBUF);
		return (ENOMEM);
	}
	*dmat = newtag;
	return (0);
}

static int
ident_tag_destroy(bus_dma_tag_t dmat)
{
	if (dmat != NULL) {
		free(dmat->segments, M_BUSDMA);
		free(dmat, M_DEVBUF);
	}
	return (0);
}

static int
ident_tag_set_domain(bus_dma_tag_t dmat __unused)
{
	return (0);
}

static bool
ident_id_mapped(bus_dma_tag_t dmat __unused, vm_paddr_t buf __unused,
    bus_size_t buflen __unused)
{
	return (true);
}

/* A map holds nothing: the segments live in the tag or the caller. */
static int
ident_map_create(bus_dma_tag_t dmat __unused, int flags __unused,
    bus_dmamap_t *mapp)
{
	*mapp = NULL;
	return (0);
}

static int
ident_map_destroy(bus_dma_tag_t dmat __unused, bus_dmamap_t map __unused)
{
	return (0);
}

static int
ident_mem_alloc(bus_dma_tag_t dmat, void **vaddr, int flags,
    bus_dmamap_t *mapp)
{
	struct bus_dma_tag_common *tc;
	int mflags;

	tc = &dmat->common;
	mflags = (flags & BUS_DMA_NOWAIT) != 0 ? M_NOWAIT : M_WAITOK;
	if ((flags & BUS_DMA_ZERO) != 0)
		mflags |= M_ZERO;
	*mapp = NULL;
	*vaddr = kmem_alloc_contig(tc->maxsize, mflags, 0, tc->lowaddr,
	    MAX(tc->alignment, PAGE_SIZE), tc->boundary, VM_MEMATTR_DEFAULT);
	return (*vaddr == NULL ? ENOMEM : 0);
}

static void
ident_mem_free(bus_dma_tag_t dmat, void *vaddr, bus_dmamap_t map __unused)
{
	kmem_free(vaddr, dmat->common.maxsize);
}

/*
 * Add [curaddr, curaddr + sgsize) to the load, as the bounce code's
 * _bus_dmamap_addsegs() does without bouncing: return how much of it went
 * into a segment, 0 if none could.
 */
static bus_size_t
ident_addseg(bus_dma_tag_t dmat, bus_addr_t curaddr, bus_size_t sgsize,
    bus_dma_segment_t *segs, int *segp)
{
	struct bus_dma_tag_common *tc;
	bus_addr_t baddr, bmask;
	int seg;

	tc = &dmat->common;
	sgsize = MIN(sgsize, tc->maxsegsz);
	if (tc->boundary != 0) {
		bmask = ~(tc->boundary - 1);
		baddr = (curaddr + tc->boundary) & bmask;
		sgsize = MIN(sgsize, baddr - curaddr);
	} else
		bmask = 0;
	if (curaddr > tc->lowaddr || sgsize - 1 > tc->lowaddr - curaddr)
		return (0);

	seg = *segp;
	if (seg >= 0 &&
	    curaddr == segs[seg].ds_addr + segs[seg].ds_len &&
	    segs[seg].ds_len + sgsize <= tc->maxsegsz &&
	    (tc->boundary == 0 ||
	    (segs[seg].ds_addr & bmask) == (curaddr & bmask))) {
		segs[seg].ds_len += sgsize;
		return (sgsize);
	}
	if (++seg >= (int)tc->nsegments || (tc->alignment > 1 &&
	    !vm_addr_align_ok(curaddr, tc->alignment)))
		return (0);
	segs[seg].ds_addr = curaddr;
	segs[seg].ds_len = sgsize;
	*segp = seg;
	return (sgsize);
}

static int
ident_load_phys(bus_dma_tag_t dmat, bus_dmamap_t map __unused,
    vm_paddr_t buf, bus_size_t buflen, int flags __unused,
    bus_dma_segment_t *segs, int *segp)
{
	bus_size_t sgsize;

	if (segs == NULL)
		segs = dmat->segments;
	while (buflen > 0) {
		sgsize = ident_addseg(dmat, buf, buflen, segs, segp);
		if (sgsize == 0)
			return (EFBIG);
		buf += sgsize;
		buflen -= sgsize;
	}
	return (0);
}

static int
ident_load_buffer(bus_dma_tag_t dmat, bus_dmamap_t map __unused, void *buf,
    bus_size_t buflen, pmap_t pmap, int flags __unused,
    bus_dma_segment_t *segs, int *segp)
{
	bus_size_t sgsize;
	vm_paddr_t curaddr;
	vm_offset_t va;

	if (segs == NULL)
		segs = dmat->segments;
	va = (vm_offset_t)buf;
	while (buflen > 0) {
		curaddr = pmap_extract(pmap, va);
		if (curaddr == 0)
			return (EFAULT);
		sgsize = MIN(buflen, PAGE_SIZE - (va & PAGE_MASK));
		sgsize = ident_addseg(dmat, curaddr, sgsize, segs, segp);
		if (sgsize == 0)
			return (EFBIG);
		va += sgsize;
		buflen -= sgsize;
	}
	return (0);
}

static int
ident_load_ma(bus_dma_tag_t dmat, bus_dmamap_t map, struct vm_page **ma,
    bus_size_t tlen, int ma_offs, int flags, bus_dma_segment_t *segs,
    int *segp)
{
	return (bus_dmamap_load_ma_triv(dmat, map, ma, tlen, ma_offs, flags,
	    segs, segp));
}

static void
ident_map_waitok(bus_dma_tag_t dmat __unused, bus_dmamap_t map __unused,
    struct memdesc *mem __unused, bus_dmamap_callback_t *callback __unused,
    void *callback_arg __unused)
{
}

static bus_dma_segment_t *
ident_map_complete(bus_dma_tag_t dmat, bus_dmamap_t map __unused,
    bus_dma_segment_t *segs, int nsegs __unused, int error __unused)
{
	return (segs != NULL ? segs : dmat->segments);
}

static void
ident_map_unload(bus_dma_tag_t dmat __unused, bus_dmamap_t map __unused)
{
}

/*
 * The host reads and writes the memory only during an import call, on
 * this CPU; keep the compiler from moving the accesses across a sync.
 */
static void
ident_map_sync(bus_dma_tag_t dmat __unused, bus_dmamap_t map __unused,
    bus_dmasync_op_t op __unused)
{
	atomic_thread_fence_seq_cst();
}

struct bus_dma_impl bus_dma_ident_impl = {
	.tag_create = ident_tag_create,
	.tag_destroy = ident_tag_destroy,
	.tag_set_domain = ident_tag_set_domain,
	.id_mapped = ident_id_mapped,
	.map_create = ident_map_create,
	.map_destroy = ident_map_destroy,
	.mem_alloc = ident_mem_alloc,
	.mem_free = ident_mem_free,
	.load_ma = ident_load_ma,
	.load_phys = ident_load_phys,
	.load_buffer = ident_load_buffer,
	.map_waitok = ident_map_waitok,
	.map_complete = ident_map_complete,
	.map_unload = ident_map_unload,
	.map_sync = ident_map_sync,
};
