/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * kwblk: block devices served by the unkernel host (a disk image file under
 * Node, HTTP range requests plus an in-memory overlay in a browser), as
 * GEOM disks kwblk0, kwblk1, ..., one per host device.
 *
 * The protocol is that of unkernel's Linux driver (drivers/block/kwblk.c,
 * host side js/core/block.ts). The driver describes a request in a PDU
 * (struct kwblk_req: op, sector, the addresses of its data) and passes it
 * to the import wasm_driver_block_submit(), which never suspends. The host
 * finishes the request at once (the return value <= 0 is the status) or
 * later (it returns 1): then it writes the status into the PDU, queues the
 * PDU for wasm_driver_block_reap() and raises WASM_IRQ_BLOCK. The host
 * touches kernel memory only during an import call, and the bio's data
 * stays where it is until the bio completes.
 *
 * Kernel virtual, physical and host linear addresses are the same, so the
 * PDU holds the bio's own data addresses: bio_data, or the physical
 * addresses of the pages of an unmapped bio.
 *
 * The PDUs are shared by all disks, since reap returns those of any disk.
 * A bio that finds them all in flight waits in kwblk_waitq until a
 * completion frees one. A BIO_ORDERED bio waits until no PDU is in flight,
 * and the bios behind it wait until it ends. The interrupt handler only
 * schedules a task, which reaps the finished PDUs and completes their bios.
 *
 * A host disk with a write cache (KWBLK_F_FLUSH: e.g. a browser data disk
 * in IndexedDB, saved on a flush; files and OPFS make writes durable on a
 * flush) needs flushes, but FreeBSD's file systems do not send them (UFS
 * only with journaled soft updates and debug.softdep.flushcache set).  So
 * the driver flushes such a disk itself, KWBLK_FLUSH_DELAY after a write
 * completes that no flush has covered yet, and at shutdown.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bio.h>
#include <sys/bus.h>
#include <sys/eventhandler.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/priority.h>
#include <sys/taskqueue.h>

#include <geom/geom.h>
#include <geom/geom_disk.h>

#include <vm/vm.h>
#include <vm/pmap.h>
#include <vm/vm_page.h>

#include <machine/wasm.h>

#define	KWBLK_MAX_DEVS		16
#define	KWBLK_QUEUE_DEPTH	32		/* PDUs, a bit each in kwblk_free */
#define	KWBLK_ALL_FREE		((uint32_t)((1ull << KWBLK_QUEUE_DEPTH) - 1))
#define	KWBLK_MAXIO		(512 * 1024)
#define	KWBLK_MAX_SEGS		(KWBLK_MAXIO / PAGE_SIZE + 1)
#define	KWBLK_DELMAXSIZE	((off_t)1 << 30)
#define	KWBLK_SECTOR		512		/* unit of kwblk_req.sector */

/* Shared with the host (js/core/block.ts); little-endian. */
#define	KWBLK_OP_READ		0
#define	KWBLK_OP_WRITE		1
#define	KWBLK_OP_FLUSH		2
#define	KWBLK_OP_DISCARD	3

#define	KWBLK_F_RO		0x1	/* read-only medium */
#define	KWBLK_F_FLUSH		0x2	/* volatile write cache: send flushes */
#define	KWBLK_F_DISCARD		0x4	/* accepts discard */

/* The host's status values are negated Linux errno values. */
#define	KWBLK_HOST_ENODEV	19
#define	KWBLK_HOST_EROFS	30
#define	KWBLK_HOST_EOPNOTSUPP	95

struct kwblk_info {
	uint64_t	size;		/* bytes */
	uint32_t	flags;		/* KWBLK_F_* */
	uint32_t	block_size;	/* logical block size, 0 = 512 */
};

struct kwblk_seg {
	uint64_t	addr;		/* linear (= physical) address */
	uint64_t	len;
};

struct kwblk_req {
	uint32_t	dev;
	uint32_t	op;		/* KWBLK_OP_* */
	uint64_t	sector;		/* KWBLK_SECTOR units */
	uint64_t	bytes;		/* total length */
	uint32_t	nr_segs;
	int32_t		status;		/* written by the host: 0 or -errno */
	struct kwblk_seg segs[KWBLK_MAX_SEGS];
};

CTASSERT(sizeof(struct kwblk_info) == 16);
CTASSERT(offsetof(struct kwblk_req, sector) == 8);
CTASSERT(offsetof(struct kwblk_req, bytes) == 16);
CTASSERT(offsetof(struct kwblk_req, nr_segs) == 24);
CTASSERT(offsetof(struct kwblk_req, status) == 28);
CTASSERT(offsetof(struct kwblk_req, segs) == 32);
CTASSERT(sizeof(struct kwblk_seg) == 16);
CTASSERT(KWBLK_QUEUE_DEPTH <= 32);

#define	__unkernel_import(name)						\
	__attribute__((import_module("unkernel"), import_name(#name)))

int	wasm_driver_block_info(uint32_t dev, struct kwblk_info *info)
	    __unkernel_import(wasm_driver_block_info);
int	wasm_driver_block_submit(struct kwblk_req *req)
	    __unkernel_import(wasm_driver_block_submit);
struct kwblk_req *wasm_driver_block_reap(void)
	    __unkernel_import(wasm_driver_block_reap);

struct kwblk_softc {
	device_t		dev;
	struct disk		*disk;
	struct kwblk_info	info;
	struct timeout_task	flush_task;	/* the flush after writes */
	bool			flush_armed;	/* under kwblk_mtx */
};

/* How long after a write the driver flushes a disk with a write cache. */
#define	KWBLK_FLUSH_DELAY	hz

/* The PDUs and their bios, the free ones, and the bios that wait for one. */
static struct mtx kwblk_mtx;
static struct kwblk_req kwblk_reqs[KWBLK_QUEUE_DEPTH];
static struct bio *kwblk_bios[KWBLK_QUEUE_DEPTH];
static uint32_t kwblk_free;
static bool kwblk_barrier;		/* a BIO_ORDERED bio is in flight */
static struct bio_queue_head kwblk_waitq;
static bool kwblk_have_intr;

static struct taskqueue *kwblk_tq;
static struct task kwblk_task;
static struct kwblk_softc *kwblk_softcs[KWBLK_MAX_DEVS];

static void	kwblk_strategy(struct bio *bp);

static int
kwblk_errno(int32_t status)
{
	switch (status) {
	case 0:
		return (0);
	case -KWBLK_HOST_ENODEV:
		return (ENXIO);
	case -KWBLK_HOST_EROFS:
		return (EROFS);
	case -KWBLK_HOST_EOPNOTSUPP:
		return (EOPNOTSUPP);
	default:
		return (EIO);
	}
}

/* Append [addr, addr + len) to req's segments, merging contiguous ones. */
static int
kwblk_add_seg(struct kwblk_req *req, vm_paddr_t addr, size_t len)
{
	struct kwblk_seg *seg;

	if (req->nr_segs > 0) {
		seg = &req->segs[req->nr_segs - 1];
		if (seg->addr + seg->len == addr) {
			seg->len += len;
			return (0);
		}
	}
	if (req->nr_segs == KWBLK_MAX_SEGS)
		return (EIO);
	seg = &req->segs[req->nr_segs++];
	seg->addr = addr;
	seg->len = len;
	return (0);
}

/*
 * Describe the data of a read or write bio. A mapped buffer is a single
 * range of the direct map; an unmapped one is a list of pages.
 */
static int
kwblk_fill_segs(struct kwblk_req *req, struct bio *bp)
{
	vm_offset_t off;
	size_t len, resid;
	int error;

	if ((bp->bio_flags & BIO_VLIST) != 0)
		return (EOPNOTSUPP);
	if ((bp->bio_flags & BIO_UNMAPPED) == 0)
		return (kwblk_add_seg(req,
		    pmap_kextract((vm_offset_t)bp->bio_data), bp->bio_bcount));

	off = bp->bio_ma_offset;
	for (resid = bp->bio_bcount; resid > 0; resid -= len) {
		if (off / PAGE_SIZE >= (vm_offset_t)bp->bio_ma_n)
			return (EIO);
		len = MIN(PAGE_SIZE - off % PAGE_SIZE, resid);
		error = kwblk_add_seg(req,
		    VM_PAGE_TO_PHYS(bp->bio_ma[off / PAGE_SIZE]) +
		    off % PAGE_SIZE, len);
		if (error != 0)
			return (error);
		off += len;
	}
	return (0);
}

static int
kwblk_fill(struct kwblk_req *req, struct bio *bp)
{
	struct kwblk_softc *sc;

	sc = bp->bio_disk->d_drv1;
	if ((sc->info.flags & KWBLK_F_RO) != 0 &&
	    (bp->bio_cmd == BIO_WRITE || bp->bio_cmd == BIO_DELETE))
		return (EROFS);
	memset(req, 0, offsetof(struct kwblk_req, segs));
	req->dev = device_get_unit(sc->dev);
	req->sector = bp->bio_offset / KWBLK_SECTOR;
	req->bytes = bp->bio_bcount;
	switch (bp->bio_cmd) {
	case BIO_READ:
		req->op = KWBLK_OP_READ;
		return (kwblk_fill_segs(req, bp));
	case BIO_WRITE:
		req->op = KWBLK_OP_WRITE;
		return (kwblk_fill_segs(req, bp));
	case BIO_FLUSH:
		req->op = KWBLK_OP_FLUSH;
		req->sector = 0;
		req->bytes = 0;
		return (0);
	case BIO_DELETE:
		if ((sc->info.flags & KWBLK_F_DISCARD) == 0)
			return (EOPNOTSUPP);
		req->op = KWBLK_OP_DISCARD;
		return (0);
	default:
		return (EOPNOTSUPP);
	}
}

/* Queue bp, ended with error, on done. */
static void
kwblk_finish(struct bio *bp, int error, struct bio_queue_head *done)
{
	bp->bio_error = error;
	if (error != 0) {
		bp->bio_flags |= BIO_ERROR;
		bp->bio_resid = bp->bio_bcount;
	} else
		bp->bio_resid = 0;
	bioq_insert_tail(done, bp);
}

/*
 * A write to sc completed: flush the disk's write cache soon, unless a
 * flush is already due (it is sent after this completion, so it covers
 * the write).
 */
static void
kwblk_arm_flush(struct kwblk_softc *sc)
{

	mtx_assert(&kwblk_mtx, MA_OWNED);
	if ((sc->info.flags & KWBLK_F_FLUSH) == 0 || sc->flush_armed)
		return;
	sc->flush_armed = true;
	taskqueue_enqueue_timeout(kwblk_tq, &sc->flush_task,
	    KWBLK_FLUSH_DELAY);
}

static void
kwblk_flush_done(struct bio *bp)
{

	if (bp->bio_error != 0)
		printf("kwblk%d: flush failed: %d\n", bp->bio_disk->d_unit,
		    bp->bio_error);
	g_destroy_bio(bp);
}

/*
 * The delayed flush.  It runs on the thread that also completes requests,
 * so it must not sleep for memory: if no bio is free it tries again later.
 */
static void
kwblk_flush(void *arg, int pending __unused)
{
	struct kwblk_softc *sc;
	struct bio *bp;

	sc = arg;
	bp = g_new_bio();
	mtx_lock(&kwblk_mtx);
	sc->flush_armed = false;
	if (bp == NULL)
		kwblk_arm_flush(sc);
	mtx_unlock(&kwblk_mtx);
	if (bp == NULL)
		return;
	bp->bio_cmd = BIO_FLUSH;
	bp->bio_disk = sc->disk;
	bp->bio_done = kwblk_flush_done;
	kwblk_strategy(bp);
}

/* Free PDU slot and queue its bio, ended with host status, on done. */
static void
kwblk_end(int slot, int32_t status, struct bio_queue_head *done)
{
	struct bio *bp;

	mtx_assert(&kwblk_mtx, MA_OWNED);
	bp = kwblk_bios[slot];
	kwblk_bios[slot] = NULL;
	kwblk_free |= 1u << slot;
	if ((bp->bio_flags & BIO_ORDERED) != 0)
		kwblk_barrier = false;
	if (bp->bio_cmd == BIO_WRITE && status == 0)
		kwblk_arm_flush(bp->bio_disk->d_drv1);
	kwblk_finish(bp, kwblk_errno(status), done);
}

/*
 * Submit waiting bios while PDUs are free. The ones that end at once go on
 * done, for the caller to complete once it has dropped kwblk_mtx.
 */
static void
kwblk_run(struct bio_queue_head *done)
{
	struct kwblk_req *req;
	struct bio *bp;
	int error, ret, slot;

	mtx_assert(&kwblk_mtx, MA_OWNED);
	while (kwblk_free != 0 && !kwblk_barrier &&
	    (bp = bioq_first(&kwblk_waitq)) != NULL) {
		if ((bp->bio_flags & BIO_ORDERED) != 0 &&
		    kwblk_free != KWBLK_ALL_FREE)
			break;
		bioq_remove(&kwblk_waitq, bp);
		slot = ffs(kwblk_free) - 1;
		req = &kwblk_reqs[slot];
		error = kwblk_fill(req, bp);
		if (error != 0) {
			kwblk_finish(bp, error, done);
			continue;
		}
		kwblk_free &= ~(1u << slot);
		kwblk_bios[slot] = bp;
		ret = wasm_driver_block_submit(req);
		if (ret <= 0)
			kwblk_end(slot, ret, done);
		else if ((bp->bio_flags & BIO_ORDERED) != 0)
			kwblk_barrier = true;
	}
}

static void
kwblk_done(struct bio_queue_head *done)
{
	struct bio *bp;

	while ((bp = bioq_takefirst(done)) != NULL)
		biodone(bp);
}

static void
kwblk_strategy(struct bio *bp)
{
	struct bio_queue_head done;

	bioq_init(&done);
	mtx_lock(&kwblk_mtx);
	bioq_insert_tail(&kwblk_waitq, bp);
	kwblk_run(&done);
	mtx_unlock(&kwblk_mtx);
	kwblk_done(&done);
}

/* Reap the PDUs the host has finished, and submit the bios that wait. */
static void
kwblk_reap(void *arg __unused, int pending __unused)
{
	struct bio_queue_head done;
	struct kwblk_req *req;
	uintptr_t off;
	int slot;

	bioq_init(&done);
	mtx_lock(&kwblk_mtx);
	while ((req = wasm_driver_block_reap()) != NULL) {
		off = (uintptr_t)req - (uintptr_t)kwblk_reqs;
		slot = off / sizeof(*req);
		if ((uintptr_t)req < (uintptr_t)kwblk_reqs ||
		    off >= sizeof(kwblk_reqs) || off % sizeof(*req) != 0 ||
		    kwblk_bios[slot] == NULL) {
			printf("kwblk: host reaped unknown request %p\n", req);
			continue;
		}
		kwblk_end(slot, req->status, &done);
	}
	kwblk_run(&done);
	mtx_unlock(&kwblk_mtx);
	kwblk_done(&done);
}

/*
 * After the final sync: flush the disks with a write cache and wait, since
 * the delayed flush would not run before the kernel exits.
 */
static void
kwblk_shutdown(void *arg __unused, int howto __unused)
{
	struct kwblk_softc *sc;
	struct bio *bp;
	int i;

	if (SCHEDULER_STOPPED())
		return;
	for (i = 0; i < KWBLK_MAX_DEVS; i++) {
		sc = kwblk_softcs[i];
		if (sc == NULL || (sc->info.flags & KWBLK_F_FLUSH) == 0)
			continue;
		bp = g_alloc_bio();
		bp->bio_cmd = BIO_FLUSH;
		bp->bio_disk = sc->disk;
		kwblk_strategy(bp);
		if (biowait(bp, "kwflush") != 0)
			printf("kwblk%d: flush failed: %d\n", i, bp->bio_error);
		g_destroy_bio(bp);
	}
}

/*
 * Whether a PDU is in flight (or finished and not reaped yet) or a bio
 * waits for one. A snapshot's point waits until neither (park.c): the
 * host has no request in flight then, and the bios of the snapshot were
 * all completed. It runs at the point, where nothing else runs, so it
 * reads without kwblk_mtx.
 */
static bool
kwblk_busy(void)
{
	return (kwblk_free != KWBLK_ALL_FREE ||
	    bioq_first(&kwblk_waitq) != NULL);
}

/* WASM_IRQ_BLOCK: a filter, so leave the work to the task. */
static void
kwblk_intr(void *arg __unused)
{
	taskqueue_enqueue(kwblk_tq, &kwblk_task);
}

static void
kwblk_identify(driver_t *driver __unused, device_t parent)
{
	struct kwblk_info info;
	int i;

	for (i = 0; i < KWBLK_MAX_DEVS; i++) {
		memset(&info, 0, sizeof(info));
		if (wasm_driver_block_info(i, &info) < 0)
			break;
		if (info.size == 0)
			continue;
		if (device_find_child(parent, "kwblk", i) == NULL)
			BUS_ADD_CHILD(parent, 0, "kwblk", i);
	}
}

static int
kwblk_probe(device_t dev)
{
	device_set_desc(dev, "Host block device");
	return (BUS_PROBE_DEFAULT);
}

static int
kwblk_attach(device_t dev)
{
	struct kwblk_softc *sc;
	struct disk *dp;
	u_int bsize;

	if (device_get_unit(dev) >= KWBLK_MAX_DEVS)
		return (ENXIO);
	sc = device_get_softc(dev);
	sc->dev = dev;
	if (wasm_driver_block_info(device_get_unit(dev), &sc->info) < 0)
		return (ENXIO);
	bsize = sc->info.block_size != 0 ? sc->info.block_size : KWBLK_SECTOR;
	if (!powerof2(bsize) || bsize < KWBLK_SECTOR || bsize > PAGE_SIZE ||
	    sc->info.size < bsize) {
		device_printf(dev, "unusable: %ju bytes, block size %u\n",
		    (uintmax_t)sc->info.size, bsize);
		return (ENXIO);
	}
	if (!kwblk_have_intr) {
		device_printf(dev, "no block interrupt\n");
		return (ENXIO);
	}

	dp = disk_alloc();
	dp->d_name = "kwblk";
	dp->d_unit = device_get_unit(dev);
	dp->d_drv1 = sc;
	dp->d_strategy = kwblk_strategy;
	dp->d_sectorsize = bsize;
	dp->d_mediasize = rounddown2(sc->info.size, bsize);
	dp->d_maxsize = KWBLK_MAXIO;
	dp->d_flags = DISKFLAG_UNMAPPED_BIO;
	if ((sc->info.flags & KWBLK_F_RO) != 0)
		dp->d_flags |= DISKFLAG_WRITE_PROTECT;
	if ((sc->info.flags & KWBLK_F_FLUSH) != 0)
		dp->d_flags |= DISKFLAG_CANFLUSHCACHE;
	if ((sc->info.flags & KWBLK_F_DISCARD) != 0) {
		dp->d_flags |= DISKFLAG_CANDELETE;
		dp->d_delmaxsize = KWBLK_DELMAXSIZE;
	}
	strlcpy(dp->d_descr, "Host block device", sizeof(dp->d_descr));
	sc->disk = dp;
	TIMEOUT_TASK_INIT(kwblk_tq, &sc->flush_task, 0, kwblk_flush, sc);
	kwblk_softcs[dp->d_unit] = sc;
	disk_create(dp, DISK_VERSION);

	device_printf(dev, "%ju MB, %u-byte blocks%s%s%s\n",
	    (uintmax_t)dp->d_mediasize >> 20, bsize,
	    (sc->info.flags & KWBLK_F_RO) != 0 ? ", read-only" : "",
	    (sc->info.flags & KWBLK_F_FLUSH) != 0 ? ", flush" : "",
	    (sc->info.flags & KWBLK_F_DISCARD) != 0 ? ", discard" : "");
	return (0);
}

static int
kwblk_modevent(module_t mod __unused, int type, void *data __unused)
{
	int error;

	switch (type) {
	case MOD_LOAD:
		mtx_init(&kwblk_mtx, "kwblk", NULL, MTX_DEF);
		bioq_init(&kwblk_waitq);
		kwblk_free = KWBLK_ALL_FREE;
		TASK_INIT(&kwblk_task, 0, kwblk_reap, NULL);
		kwblk_tq = taskqueue_create_fast("kwblk", M_WAITOK,
		    taskqueue_thread_enqueue, &kwblk_tq);
		taskqueue_start_threads(&kwblk_tq, 1, PI_DISK, "kwblk taskq");
		/* The attach refuses the disks if this fails. */
		EVENTHANDLER_REGISTER(shutdown_post_sync, kwblk_shutdown, NULL,
		    SHUTDOWN_PRI_DEFAULT);
		error = wasm_intr_establish(WASM_IRQ_BLOCK, kwblk_intr, NULL);
		kwblk_have_intr = error == 0;
		wasm_block_busy = kwblk_busy;
		return (error);
	case MOD_QUIESCE:
	case MOD_UNLOAD:
		return (EBUSY);
	default:
		return (0);
	}
}

static device_method_t kwblk_methods[] = {
	DEVMETHOD(device_identify,	kwblk_identify),
	DEVMETHOD(device_probe,		kwblk_probe),
	DEVMETHOD(device_attach,	kwblk_attach),
	DEVMETHOD_END
};

static driver_t kwblk_driver = {
	"kwblk",
	kwblk_methods,
	sizeof(struct kwblk_softc)
};

DRIVER_MODULE(kwblk, nexus, kwblk_driver, kwblk_modevent, NULL);
