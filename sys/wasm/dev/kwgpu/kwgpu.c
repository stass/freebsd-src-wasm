/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * kwgpu: the unkernel host's virtio-gpu (unkernel js/core/virtio-gpu.ts,
 * its 3D side js/core/gl-gpu.ts) on kwvirtio, for its 3D renderer only
 * (PLAN.md section 3.13, part G). It attaches only when the host offers
 * VIRTIO_GPU_F_VIRGL, which it does when the page gives the device a
 * renderer, and asks for nothing else: no EDID, no scanout, no 2D command,
 * so the host's device holds nothing of the driver's own.
 *
 * At attach it reads num_capsets from the config space and each capset's
 * id, version and size (GET_CAPSET_INFO), which the host answers from
 * constants without loading its renderer; the renderer loads at the first
 * GET_CAPSET, which only a program's use sends.
 *
 * A command and its response are one zeroed malloc(9) block, a readable
 * and a writable descriptor on the control queue (built by hand, see
 * kwgpu_submit()). The host answers during
 * the notification or later; the waiter takes the answers itself before
 * it sleeps, and the queue's interrupt takes them otherwise. A waiter that
 * gives up (a timeout, a signal) leaves the block to the driver, which
 * frees it when the answer comes, since until then the host may write it.
 *
 * After a restore of a snapshot (the wasm_restore event) the host may be
 * another one: the driver drops the capset information and reads
 * num_capsets again. If the host lacks the device or its VIRGL
 * (kwvirtio_gone()), the driver says so once and fails every command with
 * ENXIO from then on.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/endian.h>
#include <sys/eventhandler.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/sglist.h>

#include <vm/vm.h>
#include <vm/pmap.h>

#include <machine/wasm.h>

#include <dev/virtio/virtio.h>
#include <dev/virtio/virtio_ids.h>
#include <dev/virtio/virtqueue.h>
#include <dev/virtio/gpu/virtio_gpu.h>

#include <wasm/dev/kwvirtio/kwvirtio.h>

#include "virtio_if.h"

#define	KWGPU_F_VIRGL		(1ULL << VIRTIO_GPU_F_VIRGL)
#define	KWGPU_F_EDID		(1ULL << VIRTIO_GPU_F_EDID)
#define	KWGPU_FEATURES		KWGPU_F_VIRGL

/* Capsets the driver keeps the information of (the host has two). */
#define	KWGPU_MAX_CAPSETS	8

/* GET_CAPSET_INFO: the host answers from constants, during the notify. */
#define	KWGPU_INFO_TIMEOUT	(5 * hz)

static MALLOC_DEFINE(M_KWGPU, "kwgpu", "kwgpu commands");

struct kwgpu_capinfo {
	uint32_t	id;
	uint32_t	version;
	uint32_t	size;
};

/* A command and its response, followed by their bytes. */
struct kwgpu_req {
	void		*cmd;
	void		*resp;
	uint32_t	 cmdlen;
	uint32_t	 resplen;
	uint32_t	 len;		/* (m) bytes the host wrote */
	bool		 done;		/* (m) answered */
	bool		 abandoned;	/* (m) the waiter left; free it */
};

/*
 * Locking: (m) is sc->mtx, which also covers the control queue. It is
 * dropped while a waiter sleeps for an answer.
 */
struct kwgpu_softc {
	device_t		 dev;
	struct mtx		 mtx;
	struct virtqueue	*ctrlq;
	bool			 said_gone;		/* (m) */
	uint32_t		 num_capsets;		/* (m) */
	u_int			 ncapinfo;		/* (m) valid capinfo */
	struct kwgpu_capinfo	 capinfo[KWGPU_MAX_CAPSETS]; /* (m) */
	eventhandler_tag	 restore_tag;
};

static struct virtio_feature_desc kwgpu_feature_desc[] = {
	{ KWGPU_F_VIRGL,	"VIRGL"	},
	{ KWGPU_F_EDID,		"EDID"	},
	{ 0, NULL }
};

VIRTIO_SIMPLE_PNPINFO(kwgpu, VIRTIO_ID_GPU, "VirtIO GPU");

static struct kwgpu_req *
kwgpu_req_alloc(uint32_t cmdlen, uint32_t resplen)
{
	struct kwgpu_req *req;

	req = malloc(sizeof(*req) + cmdlen + resplen, M_KWGPU,
	    M_WAITOK | M_ZERO);
	req->cmd = req + 1;
	req->resp = (char *)req->cmd + cmdlen;
	req->cmdlen = cmdlen;
	req->resplen = resplen;
	return (req);
}

/* Take the answered commands off the control queue. */
static void
kwgpu_reap_locked(struct kwgpu_softc *sc)
{
	struct kwgpu_req *req;
	uint32_t len;

	mtx_assert(&sc->mtx, MA_OWNED);
	while ((req = virtqueue_dequeue(sc->ctrlq, &len)) != NULL) {
		if (req->abandoned) {
			free(req, M_KWGPU);
			continue;
		}
		req->len = MIN(len, req->resplen);
		req->done = true;
		wakeup(req);
	}
}

static void
kwgpu_ctrlq_intr(void *arg)
{
	struct kwgpu_softc *sc;

	sc = arg;
	mtx_lock(&sc->mtx);
	kwgpu_reap_locked(sc);
	mtx_unlock(&sc->mtx);
}

/*
 * Send req and wait up to timo ticks for its answer. On an error the
 * request is the driver's, which frees it when the host answers; on
 * success it is the caller's again.
 */
static int
kwgpu_submit(struct kwgpu_softc *sc, struct kwgpu_req *req, int timo)
{
	struct sglist_seg segs[2];
	struct sglist sg;
	int error, left, t0;

	/*
	 * Two descriptors, built by hand: sglist_append() would merge the
	 * response into the command's segment, as they are adjacent. Each is
	 * one physical range, as all kernel memory is on the direct map.
	 */
	sglist_init(&sg, nitems(segs), segs);
	segs[0].ss_paddr = vtophys(req->cmd);
	segs[0].ss_len = req->cmdlen;
	segs[1].ss_paddr = vtophys(req->resp);
	segs[1].ss_len = req->resplen;
	sg.sg_nseg = nitems(segs);

	mtx_lock(&sc->mtx);
	/* After kwvirtio_restored() decided, nothing goes on the queue. */
	error = kwvirtio_gone(sc->dev) ? ENXIO :
	    virtqueue_enqueue(sc->ctrlq, req, &sg, 1, 1);
	if (error != 0) {
		mtx_unlock(&sc->mtx);
		goto out;
	}
	virtqueue_notify(sc->ctrlq);
	t0 = ticks;
	for (;;) {
		kwgpu_reap_locked(sc);
		if (req->done)
			break;
		left = timo - (ticks - t0);
		if (left <= 0) {
			error = ETIMEDOUT;
			break;
		}
		/*
		 * During the boot (cold) interrupts and timeouts are off
		 * until configure_final(): an answer the host did not give
		 * during the notification would never come, so give up.
		 */
		if (cold) {
			error = ETIMEDOUT;
			break;
		}
		error = msleep(req, &sc->mtx, PCATCH, "kwgpu", left);
		if (error != 0 && error != EWOULDBLOCK)
			break;
		error = 0;
	}
	/* An answer that raced a signal or the timeout still counts. */
	if (req->done)
		error = 0;
	else
		req->abandoned = true;
	mtx_unlock(&sc->mtx);
	return (error);
out:
	free(req, M_KWGPU);
	return (error);
}

static int
kwgpu_capset_info(struct kwgpu_softc *sc, uint32_t index,
    struct kwgpu_capinfo *ci)
{
	struct virtio_gpu_get_capset_info *cmd;
	struct virtio_gpu_resp_capset_info *resp;
	struct kwgpu_req *req;
	int error;

	req = kwgpu_req_alloc(sizeof(*cmd), sizeof(*resp));
	cmd = req->cmd;
	resp = req->resp;
	cmd->hdr.type = htole32(VIRTIO_GPU_CMD_GET_CAPSET_INFO);
	cmd->capset_index = htole32(index);
	if ((error = kwgpu_submit(sc, req, KWGPU_INFO_TIMEOUT)) != 0)
		return (error);
	if (req->len < sizeof(*resp) ||
	    le32toh(resp->hdr.type) != VIRTIO_GPU_RESP_OK_CAPSET_INFO) {
		device_printf(sc->dev, "capset index %u: answer %#x, %u bytes\n",
		    index, le32toh(resp->hdr.type), req->len);
		error = EIO;
	} else {
		ci->id = le32toh(resp->capset_id);
		ci->version = le32toh(resp->capset_max_version);
		ci->size = le32toh(resp->capset_max_size);
	}
	free(req, M_KWGPU);
	return (error);
}

static uint32_t
kwgpu_num_capsets(device_t dev)
{
	return (virtio_read_dev_config_4(dev,
	    offsetof(struct virtio_gpu_config, num_capsets)));
}

/*
 * The wasm_restore event, after kwvirtio's: the host may be another one,
 * with other capsets, or without the device. Nothing else is held (no
 * command is in flight at a snapshot point, kwvirtio_busy()).
 */
static void
kwgpu_restored(void *arg)
{
	struct kwgpu_softc *sc;
	uint32_t n;
	bool report;

	sc = arg;
	if (kwvirtio_gone(sc->dev)) {
		mtx_lock(&sc->mtx);
		report = !sc->said_gone;
		KASSERT(!report || virtqueue_empty(sc->ctrlq),
		    ("%s: a command in flight at a restore", __func__));
		sc->said_gone = true;
		sc->num_capsets = 0;
		sc->ncapinfo = 0;
		mtx_unlock(&sc->mtx);
		if (report)
			device_printf(sc->dev,
			    "the device is gone; commands fail with ENXIO\n");
		return;
	}
	n = kwgpu_num_capsets(sc->dev);
	mtx_lock(&sc->mtx);
	sc->num_capsets = n;
	sc->ncapinfo = 0;
	mtx_unlock(&sc->mtx);
	device_printf(sc->dev, "restored: num_capsets %u\n", n);
}

static int
kwgpu_probe(device_t dev)
{
	return (VIRTIO_SIMPLE_PROBE(dev, kwgpu));
}

static int
kwgpu_attach(device_t dev)
{
	struct kwgpu_softc *sc;
	struct vq_alloc_info vqi;
	uint64_t features;
	int error;

	sc = device_get_softc(dev);
	sc->dev = dev;
	virtio_set_feature_desc(dev, kwgpu_feature_desc);
	features = virtio_negotiate_features(dev, KWGPU_FEATURES);
	if ((features & KWGPU_F_VIRGL) == 0) {
		device_printf(dev, "the host offers no VIRGL\n");
		return (ENXIO);
	}
	if ((error = virtio_finalize_features(dev)) != 0)
		return (error);

	sc->num_capsets = kwgpu_num_capsets(dev);
	device_printf(dev, "num_capsets %u\n", sc->num_capsets);

	mtx_init(&sc->mtx, device_get_nameunit(dev), NULL, MTX_DEF);
	VQ_ALLOC_INFO_INIT(&vqi, 0, kwgpu_ctrlq_intr, sc, &sc->ctrlq,
	    "%s control", device_get_nameunit(dev));
	error = virtio_alloc_virtqueues(dev, 1, &vqi);
	if (error == 0)
		error = virtio_setup_intr(dev, INTR_TYPE_MISC);
	if (error != 0) {
		device_printf(dev, "cannot set the control queue up: %d\n",
		    error);
		mtx_destroy(&sc->mtx);
		return (error);
	}
	virtqueue_enable_intr(sc->ctrlq);
	sc->restore_tag = EVENTHANDLER_REGISTER(wasm_restore, kwgpu_restored,
	    sc, EVENTHANDLER_PRI_ANY);
	return (0);
}

/* After DRIVER_OK: the capsets' information. */
static int
kwgpu_attach_completed(device_t dev)
{
	struct kwgpu_softc *sc;
	struct kwgpu_capinfo ci;
	uint32_t i, n;
	int error;

	sc = device_get_softc(dev);
	n = MIN(sc->num_capsets, KWGPU_MAX_CAPSETS);
	for (i = 0; i < n; i++) {
		if ((error = kwgpu_capset_info(sc, i, &ci)) != 0) {
			device_printf(dev, "capset index %u: error %d\n", i,
			    error);
			break;
		}
		/* Id 0: the host has no capset at this index. */
		if (ci.id == 0)
			continue;
		device_printf(dev, "capset %u (version %u, %u bytes)\n",
		    ci.id, ci.version, ci.size);
		mtx_lock(&sc->mtx);
		sc->capinfo[sc->ncapinfo++] = ci;
		mtx_unlock(&sc->mtx);
	}
	return (0);
}

static device_method_t kwgpu_methods[] = {
	DEVMETHOD(device_probe,			kwgpu_probe),
	DEVMETHOD(device_attach,		kwgpu_attach),

	DEVMETHOD(virtio_attach_completed,	kwgpu_attach_completed),

	DEVMETHOD_END
};

static driver_t kwgpu_driver = {
	"kwgpu",
	kwgpu_methods,
	sizeof(struct kwgpu_softc)
};

DRIVER_MODULE(kwgpu, kwvirtio, kwgpu_driver, NULL, NULL);
MODULE_VERSION(kwgpu, 1);
MODULE_DEPEND(kwgpu, virtio, 1, 1, 1);
