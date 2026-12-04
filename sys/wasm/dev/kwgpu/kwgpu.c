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
 * It creates the render node /dev/drm/128 (root:video 0660), with the link
 * /dev/dri/renderD128 to it, as drm-kmod names a render node, and gives it
 * the PCI identity a virtio-gpu has on a virtual machine (kwgpu_pci.c),
 * which FreeBSD's libdrm needs to find it.  The node answers the virtgpu
 * ioctls Mesa's virgl winsys issues and the generic DRM ones it needs
 * (virtgpu_drm.h), with no DRM core:
 *
 *  - A buffer (struct kwgpu_bo) is an OBJT_PHYS object whose pages are
 *    allocated zeroed and wired at RESOURCE_CREATE and given to the host
 *    (ATTACH_BACKING), which reads and writes them in place. MAP returns
 *    an offset naming the handle, and d_mmap_single returns the object, so
 *    a mapping is ordinary pages; it keeps the object (not the buffer)
 *    alive. The pages are unwired only once the host has answered the
 *    buffer's RESOURCE_UNREF, sent after every fenced command naming it
 *    completed, so the host never writes a page the driver gave back.
 *  - An open file (struct kwgpu_file) has a handle table and at most one
 *    host context, created by its first command that needs one; every
 *    buffer it creates is attached to it. Its last close drops both.
 *  - Fences are one 64-bit sequence for the device. EXECBUFFER and the
 *    transfers are sent fenced and not waited for; the host answers fenced
 *    commands in order, and each answer advances the completed number.
 *    WAIT compares a buffer's stamp with it.
 *  - Capsets: their information is read at attach (the host answers from
 *    constants), dropped at a restore and read again at the next use;
 *    their contents are read at the first GET_CAPS, which makes the host
 *    load its renderer, and cached.
 *
 * Wired pages are counted against hw.kwgpu.wired_max (default a quarter of
 * memory), and a buffer is at most KWGPU_BO_MAX bytes; a size of zero is a
 * page, so the ceiling bounds the number of buffers too.
 *
 * A command and its response are one zeroed malloc(9) block, a readable
 * and a writable descriptor on the control queue (built by hand, see
 * kwgpu_submit()). The host answers during the notification or later; the
 * waiter takes the answers itself before it sleeps, and the queue's
 * interrupt takes them otherwise. A waiter that gives up (a timeout, a
 * signal) and a command not waited for leave the block to the driver,
 * which frees it when the answer comes, since until then the host may
 * write it. Commands that make host state are waited for without signals,
 * so the driver always knows what the host holds.
 *
 * A host that leaves a command unanswered (KWGPU_TIMEOUT) has stopped:
 * the driver says so once and fails every later command with EIO at once.
 * A resource or context id is reused only when the host cannot hold it
 * (kwgpu_id_put()), and a buffer whose release was not answered stays
 * wired.
 *
 * After a restore of a snapshot (the wasm_restore event) the host may be
 * another one: the driver drops the capset information and reads
 * num_capsets again. No buffer exists then, since the host refuses a
 * snapshot while it holds a resource; a file's context that never
 * submitted may, and the host makes it again at its next use. If the host
 * lacks the device or its VIRGL (kwvirtio_gone()), the driver says so
 * once and fails every open and command with ENXIO from then on.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/caprights.h>
#include <sys/conf.h>
#include <sys/endian.h>
#include <sys/eventhandler.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include <sys/sglist.h>
#include <sys/stat.h>
#include <sys/sx.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/tree.h>
#include <sys/user.h>

#include <vm/vm.h>
#include <vm/pmap.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>
#include <vm/vm_param.h>

#include <machine/wasm.h>

#include <dev/virtio/virtio.h>
#include <dev/virtio/virtio_ids.h>
#include <dev/virtio/virtqueue.h>
#include <dev/virtio/gpu/virtio_gpu.h>

#include <wasm/dev/kwvirtio/kwvirtio.h>
#include <wasm/dev/kwgpu/kwgpu_pci.h>
#include <wasm/dev/kwgpu/virtgpu_drm.h>

#include "virtio_if.h"

#define	KWGPU_F_VIRGL		(1ULL << VIRTIO_GPU_F_VIRGL)
#define	KWGPU_F_EDID		(1ULL << VIRTIO_GPU_F_EDID)
#define	KWGPU_FEATURES		KWGPU_F_VIRGL

/* Capsets the driver keeps (the host has two), and their largest size. */
#define	KWGPU_MAX_CAPSETS	8
#define	KWGPU_CAPSET_MAX	65536

/* Limits on what user space asks (PLAN.md section 3.13, Memory). */
#define	KWGPU_BO_MAX		(64 * 1024 * 1024)
#define	KWGPU_EXEC_MAX		(1024 * 1024)
#define	KWGPU_EXEC_MAX_BOS	16384
#define	KWGPU_HANDLE_MAX	INT32_MAX

/* MAP's offset: the handle in the high half, so off_t stays positive. */
#define	KWGPU_MAP_SHIFT		32

/* GET_CAPSET_INFO at attach: the host answers from constants. */
#define	KWGPU_INFO_TIMEOUT	(5 * hz)
/* Any other answer, the renderer's load included (unkernel's Linux: 30 s). */
#define	KWGPU_TIMEOUT		(30 * hz)
/* WAIT gives up with EBUSY, as Linux's does. */
#define	KWGPU_WAIT_TIMEOUT	(15 * hz)

/* kwgpu_submit() flags. */
#define	KWGPU_INTR		0x01	/* a signal ends the wait */
#define	KWGPU_ASYNC		0x02	/* fenced; the answer is not waited for */

static MALLOC_DEFINE(M_KWGPU, "kwgpu", "kwgpu render node");

static SYSCTL_NODE(_hw, OID_AUTO, kwgpu, CTLFLAG_RD | CTLFLAG_MPSAFE, 0,
    "kwgpu render node");
static u_long kwgpu_wired_max;
SYSCTL_ULONG(_hw_kwgpu, OID_AUTO, wired_max, CTLFLAG_RWTUN,
    &kwgpu_wired_max, 0,
    "Bytes of buffers the render node may wire (0: a quarter of memory)");

struct kwgpu_capinfo {
	uint32_t	id;
	uint32_t	version;
	uint32_t	size;
	uint32_t	cached_version;	/* of data, if not NULL */
	void		*data;		/* the capset's bytes, size long */
};

/* A command and its response, followed by their bytes. */
struct kwgpu_req {
	void		*cmd;
	void		*resp;
	uint32_t	 cmdlen;
	uint32_t	 resplen;
	uint32_t	 len;		/* (m) bytes the host wrote */
	uint64_t	 fence;		/* (m) its fence sequence, or 0 */
	bool		 done;		/* (m) answered */
	bool		 abandoned;	/* (m) nobody waits; free it */
};

struct kwgpu_softc;

struct kwgpu_bo {
	struct kwgpu_softc *sc;
	u_int		 refs;		/* (m) handles and users */
	uint32_t	 res_id;
	uint32_t	 size;		/* bytes, whole pages */
	uint32_t	 target;
	uint32_t	 width;
	uint32_t	 height;
	uint32_t	 layers;	/* depth times array_size */
	uint32_t	 last_level;
	uint64_t	 fence;		/* (m) the last fence naming it */
	vm_object_t	 obj;
};

struct kwgpu_handle {
	RB_ENTRY(kwgpu_handle) link;
	uint32_t	 handle;
	struct kwgpu_bo	*bo;
};

RB_HEAD(kwgpu_handles, kwgpu_handle);

struct kwgpu_file {
	struct kwgpu_softc *sc;
	struct kwgpu_handles handles;	/* (m) */
	uint32_t	 next_handle;	/* (m) */
	struct sx	 ctx_sx;	/* serializes the context's creation, and
					   imports with GEM_CLOSE */
	uint32_t	 ctx_id;	/* (c) 0 until created, then fixed */
};

/*
 * Locking: (m) is sc->mtx, which also covers the control queue. It is
 * dropped while a waiter sleeps for an answer. (c) is the file's ctx_sx.
 * cap_sx serializes the reading of the capsets into the cache.
 */
struct kwgpu_softc {
	device_t		 dev;
	struct mtx		 mtx;
	struct sx		 cap_sx;
	struct virtqueue	*ctrlq;
	struct cdev		*cdev;
	struct unrhdr		*ids;		/* resource and context ids */
	bool			 said_gone;		/* (m) */
	bool			 stopped;		/* (m) the host stopped answering */
	uint32_t		 num_capsets;		/* (m) */
	u_int			 ncapinfo;		/* (m) valid capinfo */
	u_int			 capgen;		/* (m) restores seen */
	struct kwgpu_capinfo	 capinfo[KWGPU_MAX_CAPSETS]; /* (m) */
	uint64_t		 fence_seq;		/* (m) last sent */
	uint64_t		 fence_done;		/* (m) last answered */
	uint64_t		 wired;			/* (m) bytes of buffers */
	struct timeval		 errtime;		/* (m) */
	int			 errpps;		/* (m) */
	u_int			 nbos;			/* (m) */
	u_int			 nfiles;		/* (m) */
	eventhandler_tag	 restore_tag;
};

static d_open_t		kwgpu_open;
static d_ioctl_t	kwgpu_ioctl;
static d_mmap_single_t	kwgpu_mmap_single;

static struct cdevsw kwgpu_cdevsw = {
	.d_version =	D_VERSION,
	.d_open =	kwgpu_open,
	.d_ioctl =	kwgpu_ioctl,
	.d_mmap_single = kwgpu_mmap_single,
	.d_name =	"kwgpu",
};

static struct virtio_feature_desc kwgpu_feature_desc[] = {
	{ KWGPU_F_VIRGL,	"VIRGL"	},
	{ KWGPU_F_EDID,		"EDID"	},
	{ 0, NULL }
};

/*
 * A dmabuf: a file holding one buffer reference, made by
 * PRIME_HANDLE_TO_FD. It is passed over unix sockets, gives the buffer's
 * identity to fstat(2) (st_dev the node's, st_ino the resource id, unique
 * among live buffers) and imports back with PRIME_FD_TO_HANDLE; nothing
 * else. Its poll is always ready: the host runs a submitted command before
 * anything the guest sends after it, so there is no write to wait for.
 * DRM_RDWR is kept in f_flag and not enforced, as in Linux, where it governs
 * only a mapping of the dmabuf: an importer gets a full handle. DTYPE_DEV is
 * shared with LinuxKPI's files, which this kernel does not link.
 */
static fo_stat_t	kwgpu_dmabuf_stat;
static fo_close_t	kwgpu_dmabuf_close;
static fo_fill_kinfo_t	kwgpu_dmabuf_fill_kinfo;

static const struct fileops kwgpu_dmabuf_ops = {
	.fo_read =	invfo_rdwr,
	.fo_write =	invfo_rdwr,
	.fo_truncate =	invfo_truncate,
	.fo_ioctl =	invfo_ioctl,
	.fo_poll =	invfo_poll,
	.fo_kqfilter =	invfo_kqfilter,
	.fo_stat =	kwgpu_dmabuf_stat,
	.fo_close =	kwgpu_dmabuf_close,
	.fo_chmod =	invfo_chmod,
	.fo_chown =	invfo_chown,
	.fo_sendfile =	invfo_sendfile,
	.fo_fill_kinfo = kwgpu_dmabuf_fill_kinfo,
	.fo_flags =	DFLAG_PASSABLE,
};

VIRTIO_SIMPLE_PNPINFO(kwgpu, VIRTIO_ID_GPU, "VirtIO GPU");

static int
kwgpu_handle_cmp(struct kwgpu_handle *a, struct kwgpu_handle *b)
{
	return (a->handle < b->handle ? -1 : a->handle > b->handle);
}

RB_GENERATE_STATIC(kwgpu_handles, kwgpu_handle, link, kwgpu_handle_cmp);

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
	struct virtio_gpu_ctrl_hdr *hdr;
	struct kwgpu_req *req;
	uint32_t len;
	bool any;

	mtx_assert(&sc->mtx, MA_OWNED);
	any = false;
	while ((req = virtqueue_dequeue(sc->ctrlq, &len)) != NULL) {
		any = true;
		if (req->fence > sc->fence_done) {
			sc->fence_done = req->fence;
			wakeup(&sc->fence_done);
		}
		if (req->abandoned) {
			hdr = req->resp;
			/* Mesa ignores them too; say so now and then. */
			if (req->fence != 0 && len >= sizeof(*hdr) &&
			    le32toh(hdr->type) >= VIRTIO_GPU_RESP_ERR_UNSPEC &&
			    ppsratecheck(&sc->errtime, &sc->errpps, 1))
				device_printf(sc->dev,
				    "command %#x: answer %#x\n",
				    le32toh(((struct virtio_gpu_ctrl_hdr *)
				    req->cmd)->type), le32toh(hdr->type));
			free(req, M_KWGPU);
			continue;
		}
		req->len = MIN(len, req->resplen);
		req->done = true;
		wakeup(req);
	}
	/* Descriptors were freed: wake senders waiting for room. */
	if (any)
		wakeup(&sc->ctrlq);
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
 * Send req and, unless KWGPU_ASYNC, wait up to timo ticks for its answer.
 * A KWGPU_ASYNC command is fenced: the sequence it got is stored in
 * *fencep (under the lock, before anything could answer it) and the
 * request is the driver's. On an error the request is the driver's too,
 * which frees it when the host answers; on success of a waited command
 * it is the caller's again.
 */
static int
kwgpu_submit(struct kwgpu_softc *sc, struct kwgpu_req *req, int flags,
    int timo, uint64_t *fencep)
{
	struct virtio_gpu_ctrl_hdr *hdr;
	struct sglist_seg segs[2];
	struct sglist sg;
	uint32_t type;
	int error, left, pri, t0;
	bool report;

	/*
	 * Two descriptors, built by hand: sglist_append() would merge the
	 * response into the command's segment, as they are adjacent. Each is
	 * one physical range, as all kernel memory is on the direct map; a
	 * command with a payload (ATTACH_BACKING's entries, SUBMIT_3D's
	 * stream) is one block with it, so it stays one segment.
	 */
	KASSERT(vtophys((char *)req->cmd + req->cmdlen - 1) ==
	    vtophys(req->cmd) + req->cmdlen - 1 &&
	    vtophys((char *)req->resp + req->resplen - 1) ==
	    vtophys(req->resp) + req->resplen - 1,
	    ("%s: a block of two physical ranges", __func__));
	sglist_init(&sg, nitems(segs), segs);
	segs[0].ss_paddr = vtophys(req->cmd);
	segs[0].ss_len = req->cmdlen;
	segs[1].ss_paddr = vtophys(req->resp);
	segs[1].ss_len = req->resplen;
	sg.sg_nseg = nitems(segs);
	pri = (flags & KWGPU_INTR) != 0 ? PCATCH : 0;

	mtx_lock(&sc->mtx);
	t0 = ticks;
	for (;;) {
		/* After kwvirtio_restored() decided, nothing goes on the queue. */
		if (kwvirtio_gone(sc->dev)) {
			error = ENXIO;
			break;
		}
		if (sc->stopped) {
			error = EIO;
			break;
		}
		if ((flags & KWGPU_ASYNC) != 0) {
			hdr = req->cmd;
			req->fence = sc->fence_seq + 1;
			hdr->flags |= htole32(VIRTIO_GPU_FLAG_FENCE);
			hdr->fence_id = htole64(req->fence);
		}
		error = virtqueue_enqueue(sc->ctrlq, req, &sg, 1, 1);
		if (error != ENOSPC)
			break;
		/* The ring is full: wait for the host to answer something. */
		kwgpu_reap_locked(sc);
		left = timo - (ticks - t0);
		if (left <= 0 || cold) {
			error = ETIMEDOUT;
			break;
		}
		error = msleep(&sc->ctrlq, &sc->mtx, pri, "kwgpuq", left);
		if (error != 0 && error != EWOULDBLOCK)
			break;
	}
	if (error != 0) {
		req->fence = 0;
		mtx_unlock(&sc->mtx);
		free(req, M_KWGPU);
		return (error);
	}
	if ((flags & KWGPU_ASYNC) != 0) {
		sc->fence_seq = req->fence;
		*fencep = req->fence;
		req->abandoned = true;
		virtqueue_notify(sc->ctrlq);
		kwgpu_reap_locked(sc);
		mtx_unlock(&sc->mtx);
		return (0);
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
		error = msleep(req, &sc->mtx, pri, "kwgpu", left);
		if (error != 0 && error != EWOULDBLOCK)
			break;
		error = 0;
	}
	/* An answer that raced a signal or the timeout still counts. */
	if (req->done)
		error = 0;
	else
		req->abandoned = true;
	/*
	 * The host answers every command but GET_CAPSET (the renderer's
	 * load, interruptible) during the notification: one it leaves
	 * unanswered means it stopped.
	 */
	report = false;
	if (error == ETIMEDOUT && (flags & KWGPU_INTR) == 0) {
		report = !sc->stopped;
		sc->stopped = true;
		wakeup(&sc->fence_done);
	}
	/* req is the driver's once the lock is dropped. */
	type = le32toh(((struct virtio_gpu_ctrl_hdr *)req->cmd)->type);
	mtx_unlock(&sc->mtx);
	if (report)
		device_printf(sc->dev, "command %#x: no answer; the host "
		    "stopped, commands fail with EIO\n", type);
	return (error);
}

/*
 * Send a command with no answer but its header, wait for it and free it:
 * 0 if the host did it, ETIMEDOUT if it did not answer, ENXIO or EIO if
 * it was not sent (the device is gone or stopped), else the errno its
 * answer stands for.
 */
static int
kwgpu_call(struct kwgpu_softc *sc, struct kwgpu_req *req, int flags)
{
	struct virtio_gpu_ctrl_hdr *resp;
	uint32_t type;
	int error;

	if ((error = kwgpu_submit(sc, req, flags, KWGPU_TIMEOUT, NULL)) != 0)
		return (error);
	resp = req->resp;
	type = req->len >= sizeof(*resp) ? le32toh(resp->type) : 0;
	switch (type) {
	case VIRTIO_GPU_RESP_OK_NODATA:
		error = 0;
		break;
	case VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY:
		error = ENOMEM;
		break;
	case VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID:
	case VIRTIO_GPU_RESP_ERR_INVALID_CONTEXT_ID:
	case VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER:
		error = EINVAL;
		break;
	default:
		device_printf(sc->dev, "command %#x: answer %#x\n",
		    le32toh(((struct virtio_gpu_ctrl_hdr *)req->cmd)->type),
		    type);
		error = EIO;
		break;
	}
	free(req, M_KWGPU);
	return (error);
}

/* A command of just a header, a resource id and padding. */
static struct kwgpu_req *
kwgpu_res_cmd(uint32_t type, uint32_t ctx_id, uint32_t res_id)
{
	struct virtio_gpu_ctx_resource *cmd;
	struct kwgpu_req *req;

	CTASSERT(sizeof(struct virtio_gpu_ctx_resource) ==
	    sizeof(struct virtio_gpu_resource_unref));
	req = kwgpu_req_alloc(sizeof(*cmd), sizeof(struct virtio_gpu_ctrl_hdr));
	cmd = req->cmd;
	cmd->hdr.type = htole32(type);
	cmd->hdr.ctx_id = htole32(ctx_id);
	cmd->resource_id = htole32(res_id);
	return (req);
}

/*
 * Give back id after a command that made it failed (dropping false) or
 * one that dropped it was sent (dropping true), with that command's
 * kwgpu_call() result. It is reused only if the host cannot hold it: a
 * make that was refused or not sent; a drop that was done, that the host
 * did not know, or a device that is gone (reset).
 */
static void
kwgpu_id_put(struct kwgpu_softc *sc, int id, int error, bool dropping)
{
	bool reuse;

	if (dropping)
		reuse = error == 0 || error == EINVAL || error == ENXIO;
	else
		reuse = error != ETIMEDOUT;
	if (reuse)
		free_unr(sc->ids, id);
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
	if ((error = kwgpu_submit(sc, req, 0, KWGPU_INFO_TIMEOUT, NULL)) != 0)
		return (error);
	if (req->len < sizeof(*resp) ||
	    le32toh(resp->hdr.type) != VIRTIO_GPU_RESP_OK_CAPSET_INFO) {
		device_printf(sc->dev, "capset index %u: answer %#x, %u bytes\n",
		    index, le32toh(resp->hdr.type), req->len);
		error = EIO;
	} else {
		memset(ci, 0, sizeof(*ci));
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

/* Forget the capsets (under the lock); the caller frees *datap's blocks. */
static void
kwgpu_capinfo_drop(struct kwgpu_softc *sc, void **data)
{
	u_int i;

	mtx_assert(&sc->mtx, MA_OWNED);
	for (i = 0; i < KWGPU_MAX_CAPSETS; i++) {
		data[i] = sc->capinfo[i].data;
		sc->capinfo[i].data = NULL;
	}
	sc->ncapinfo = 0;
}

/*
 * Read the capsets' information if it is not known: at attach, and at the
 * first use after a restore dropped it. Called with cap_sx held.
 */
static int
kwgpu_capinfo_load(struct kwgpu_softc *sc, bool verbose)
{
	struct kwgpu_capinfo ci[KWGPU_MAX_CAPSETS];
	uint32_t i, n;
	u_int gen, k;
	int error;

	sx_assert(&sc->cap_sx, SA_XLOCKED);
	mtx_lock(&sc->mtx);
	n = MIN(sc->num_capsets, KWGPU_MAX_CAPSETS);
	gen = sc->capgen;
	k = sc->ncapinfo;
	mtx_unlock(&sc->mtx);
	if (k != 0)
		return (0);
	error = 0;
	for (i = 0; i < n; i++) {
		if ((error = kwgpu_capset_info(sc, i, &ci[k])) != 0) {
			device_printf(sc->dev, "capset index %u: error %d\n",
			    i, error);
			break;
		}
		/* Id 0: the host has no capset at this index. */
		if (ci[k].id == 0)
			continue;
		if (verbose)
			device_printf(sc->dev,
			    "capset %u (version %u, %u bytes)\n",
			    ci[k].id, ci[k].version, ci[k].size);
		k++;
	}
	if (error != 0)
		return (error);
	mtx_lock(&sc->mtx);
	/* A restore in between: what was read may be the other host's. */
	if (gen != sc->capgen)
		error = EAGAIN;
	else if (sc->ncapinfo == 0) {
		memcpy(sc->capinfo, ci, k * sizeof(ci[0]));
		sc->ncapinfo = k;
	}
	mtx_unlock(&sc->mtx);
	return (error);
}

/*
 * The wasm_restore event, after kwvirtio's: the host may be another one,
 * with other capsets, or without the device. No command is in flight at a
 * snapshot point (kwvirtio_busy()) and no buffer exists (the host refuses
 * a snapshot while it holds a resource); a context that never submitted
 * is made again by the host at its next use.
 */
static void
kwgpu_restored(void *arg)
{
	struct kwgpu_softc *sc;
	void *data[KWGPU_MAX_CAPSETS];
	uint32_t n;
	bool gone, report;
	u_int i;

	sc = arg;
	gone = kwvirtio_gone(sc->dev);
	n = gone ? 0 : kwgpu_num_capsets(sc->dev);
	mtx_lock(&sc->mtx);
	report = gone && !sc->said_gone;
	KASSERT(!report || virtqueue_empty(sc->ctrlq),
	    ("%s: a command in flight at a restore", __func__));
	if (gone)
		sc->said_gone = true;
	sc->num_capsets = n;
	sc->capgen++;
	kwgpu_capinfo_drop(sc, data);
	mtx_unlock(&sc->mtx);
	for (i = 0; i < KWGPU_MAX_CAPSETS; i++)
		free(data[i], M_KWGPU);
	if (report)
		device_printf(sc->dev,
		    "the device is gone; commands fail with ENXIO\n");
	else if (!gone)
		device_printf(sc->dev, "restored: num_capsets %u\n", n);
}

/*
 * Buffers. A reference is held by each handle naming the buffer and, for
 * the length of an ioctl, by the ioctl using it.
 */
/*
 * Give a buffer's pages back and free it, once the host has released it
 * or never had it. Its resource id is the caller's (kwgpu_id_put()).
 */
static void
kwgpu_bo_unalloc(struct kwgpu_bo *bo)
{
	struct kwgpu_softc *sc;
	vm_pindex_t i;

	sc = bo->sc;
	VM_OBJECT_WLOCK(bo->obj);
	for (i = 0; i < atop(bo->size); i++)
		vm_page_unwire_noq(vm_page_lookup(bo->obj, i));
	VM_OBJECT_WUNLOCK(bo->obj);
	vm_object_deallocate(bo->obj);
	mtx_lock(&sc->mtx);
	sc->wired -= bo->size;
	sc->nbos--;
	mtx_unlock(&sc->mtx);
	free(bo, M_KWGPU);
}

static void
kwgpu_bo_free(struct kwgpu_bo *bo)
{
	struct kwgpu_softc *sc;
	int error;

	sc = bo->sc;
	/*
	 * The host answers RESOURCE_UNREF at once, perhaps before an earlier
	 * fenced command naming the buffer is done with its pages: wait for
	 * those first.
	 */
	mtx_lock(&sc->mtx);
	while (sc->fence_done < bo->fence && !kwvirtio_gone(sc->dev) &&
	    !sc->stopped) {
		if (msleep(&sc->fence_done, &sc->mtx, 0, "kwgpuf",
		    KWGPU_TIMEOUT) == EWOULDBLOCK)
			break;
	}
	error = sc->fence_done >= bo->fence || kwvirtio_gone(sc->dev) ? 0 :
	    ETIMEDOUT;
	mtx_unlock(&sc->mtx);
	if (error == 0)
		error = kwgpu_call(sc, kwgpu_res_cmd(
		    VIRTIO_GPU_CMD_RESOURCE_UNREF, 0, bo->res_id), 0);
	/*
	 * Released (or unknown to the host), or the device is gone (reset):
	 * the host holds nothing of it.
	 */
	if (error != 0 && error != EINVAL && error != ENXIO) {
		/* The host may still write the pages: they stay wired. */
		device_printf(sc->dev,
		    "resource %u not released (%d); its %u bytes stay wired\n",
		    bo->res_id, error, bo->size);
		return;
	}
	kwgpu_id_put(sc, bo->res_id, error, true);
	kwgpu_bo_unalloc(bo);
}

static void
kwgpu_bo_rele(struct kwgpu_bo *bo)
{
	struct kwgpu_softc *sc;
	bool last;

	sc = bo->sc;
	mtx_lock(&sc->mtx);
	KASSERT(bo->refs > 0, ("%s: no reference", __func__));
	last = --bo->refs == 0;
	mtx_unlock(&sc->mtx);
	if (last)
		kwgpu_bo_free(bo);
}

/* The buffer handle names in f, referenced, or NULL. */
static struct kwgpu_bo *
kwgpu_bo_lookup(struct kwgpu_file *f, uint32_t handle)
{
	struct kwgpu_handle key, *h;
	struct kwgpu_bo *bo;

	key.handle = handle;
	bo = NULL;
	mtx_lock(&f->sc->mtx);
	h = RB_FIND(kwgpu_handles, &f->handles, &key);
	if (h != NULL) {
		bo = h->bo;
		bo->refs++;
	}
	mtx_unlock(&f->sc->mtx);
	return (bo);
}

/* Stamp bo with fence, a command naming it that was just sent. */
static void
kwgpu_bo_fence(struct kwgpu_bo *bo, uint64_t fence)
{
	mtx_lock(&bo->sc->mtx);
	if (fence > bo->fence)
		bo->fence = fence;
	mtx_unlock(&bo->sc->mtx);
}

/* The file's host context, created at its first use. */
static int
kwgpu_file_ctx(struct kwgpu_file *f, uint32_t *ctx_id)
{
	struct virtio_gpu_ctx_create *cmd;
	struct kwgpu_req *req;
	struct kwgpu_softc *sc;
	int error, id;

	sc = f->sc;
	sx_xlock(&f->ctx_sx);
	if (f->ctx_id != 0) {
		*ctx_id = f->ctx_id;
		sx_xunlock(&f->ctx_sx);
		return (0);
	}
	if ((id = alloc_unr(sc->ids)) == -1) {
		sx_xunlock(&f->ctx_sx);
		return (ENOMEM);
	}
	req = kwgpu_req_alloc(sizeof(*cmd), sizeof(struct virtio_gpu_ctrl_hdr));
	cmd = req->cmd;
	cmd->hdr.type = htole32(VIRTIO_GPU_CMD_CTX_CREATE);
	cmd->hdr.ctx_id = htole32(id);
	strlcpy(cmd->debug_name, curproc->p_comm, sizeof(cmd->debug_name));
	cmd->nlen = htole32(strlen(cmd->debug_name));
	if ((error = kwgpu_call(sc, req, 0)) == 0)
		f->ctx_id = *ctx_id = id;
	else
		kwgpu_id_put(sc, id, error, false);
	sx_xunlock(&f->ctx_sx);
	return (error);
}

static void
kwgpu_file_dtor(void *arg)
{
	struct kwgpu_file *f;
	struct kwgpu_softc *sc;
	struct kwgpu_handle *h;
	struct virtio_gpu_ctx_destroy *cmd;
	struct kwgpu_req *req;
	int error;

	f = arg;
	sc = f->sc;
	/* The last close: no ioctl of the file runs. */
	while ((h = RB_MIN(kwgpu_handles, &f->handles)) != NULL) {
		RB_REMOVE(kwgpu_handles, &f->handles, h);
		if (f->ctx_id != 0)
			(void)kwgpu_call(sc, kwgpu_res_cmd(
			    VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE, f->ctx_id,
			    h->bo->res_id), 0);
		kwgpu_bo_rele(h->bo);
		free(h, M_KWGPU);
	}
	if (f->ctx_id != 0) {
		req = kwgpu_req_alloc(sizeof(*cmd),
		    sizeof(struct virtio_gpu_ctrl_hdr));
		cmd = req->cmd;
		cmd->hdr.type = htole32(VIRTIO_GPU_CMD_CTX_DESTROY);
		cmd->hdr.ctx_id = htole32(f->ctx_id);
		error = kwgpu_call(sc, req, 0);
		kwgpu_id_put(sc, f->ctx_id, error, true);
	}
	mtx_lock(&sc->mtx);
	sc->nfiles--;
	mtx_unlock(&sc->mtx);
	sx_destroy(&f->ctx_sx);
	free(f, M_KWGPU);
}

static int
kwgpu_open(struct cdev *cdev, int oflags, int devtype, struct thread *td)
{
	struct kwgpu_softc *sc;
	struct kwgpu_file *f;
	int error;

	sc = cdev->si_drv1;
	if (kwvirtio_gone(sc->dev) || sc->stopped)
		return (ENXIO);
	f = malloc(sizeof(*f), M_KWGPU, M_WAITOK | M_ZERO);
	f->sc = sc;
	RB_INIT(&f->handles);
	f->next_handle = 1;
	sx_init(&f->ctx_sx, "kwgpu context");
	mtx_lock(&sc->mtx);
	sc->nfiles++;
	mtx_unlock(&sc->mtx);
	if ((error = devfs_set_cdevpriv(f, kwgpu_file_dtor)) != 0)
		kwgpu_file_dtor(f);
	return (error);
}

/* The ioctls. f is the caller's file; arguments are validated here. */

static int
kwgpu_copyout_str(const char *s, char *uaddr, size_t *lenp)
{
	size_t len, n;
	int error;

	len = strlen(s);
	n = MIN(*lenp, len);
	error = 0;
	if (n != 0 && uaddr != NULL)
		error = copyout(s, uaddr, n);
	*lenp = len;
	return (error);
}

static int
kwgpu_version(struct drm_version *v)
{
	int error;

	v->version_major = 0;
	v->version_minor = 0;
	v->version_patchlevel = 0;
	if ((error = kwgpu_copyout_str("virtio_gpu", v->name,
	    &v->name_len)) != 0)
		return (error);
	if ((error = kwgpu_copyout_str("0", v->date, &v->date_len)) != 0)
		return (error);
	return (kwgpu_copyout_str("Virtio GPU", v->desc, &v->desc_len));
}

static int
kwgpu_getparam(struct kwgpu_softc *sc, struct drm_virtgpu_getparam *gp)
{
	u_int i, value;
	int error;

	switch (gp->param) {
	case VIRTGPU_PARAM_3D_FEATURES:
	case VIRTGPU_PARAM_CAPSET_QUERY_FIX:
		value = 1;
		break;
	case VIRTGPU_PARAM_RESOURCE_BLOB:
	case VIRTGPU_PARAM_HOST_VISIBLE:
	case VIRTGPU_PARAM_CROSS_DEVICE:
	case VIRTGPU_PARAM_CONTEXT_INIT:
	case VIRTGPU_PARAM_EXPLICIT_DEBUG_NAME:
		value = 0;
		break;
	case VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs:
		if ((error = sx_xlock_sig(&sc->cap_sx)) != 0)
			return (error);
		error = kwgpu_capinfo_load(sc, false);
		sx_xunlock(&sc->cap_sx);
		if (error != 0)
			return (error);
		value = 0;
		mtx_lock(&sc->mtx);
		for (i = 0; i < sc->ncapinfo; i++)
			if (sc->capinfo[i].id < 32)
				value |= 1U << sc->capinfo[i].id;
		mtx_unlock(&sc->mtx);
		break;
	default:
		return (EINVAL);
	}
	return (copyout(&value, (void *)(uintptr_t)gp->value, sizeof(value)));
}

/* Read capset (id, version) from the host into the cache. */
static int
kwgpu_capset_fetch(struct kwgpu_softc *sc, u_int index, uint32_t id,
    uint32_t version, uint32_t size)
{
	struct virtio_gpu_get_capset *cmd;
	struct virtio_gpu_resp_capset *resp;
	struct kwgpu_req *req;
	void *data, *old;
	int error;

	req = kwgpu_req_alloc(sizeof(*cmd), sizeof(*resp) + size);
	cmd = req->cmd;
	resp = req->resp;
	cmd->hdr.type = htole32(VIRTIO_GPU_CMD_GET_CAPSET);
	cmd->capset_id = htole32(id);
	cmd->capset_version = htole32(version);
	error = kwgpu_submit(sc, req, KWGPU_INTR, KWGPU_TIMEOUT, NULL);
	if (error != 0)
		return (error);
	if (req->len < sizeof(*resp) + size ||
	    le32toh(resp->hdr.type) != VIRTIO_GPU_RESP_OK_CAPSET) {
		device_printf(sc->dev, "capset %u: answer %#x, %u bytes\n",
		    id, le32toh(resp->hdr.type), req->len);
		free(req, M_KWGPU);
		return (EIO);
	}
	data = malloc(size, M_KWGPU, M_WAITOK);
	memcpy(data, resp->capset_data, size);
	free(req, M_KWGPU);
	old = NULL;
	mtx_lock(&sc->mtx);
	if (index < sc->ncapinfo && sc->capinfo[index].id == id) {
		old = sc->capinfo[index].data;
		sc->capinfo[index].data = data;
		sc->capinfo[index].cached_version = version;
		data = NULL;
	}
	mtx_unlock(&sc->mtx);
	free(old, M_KWGPU);
	free(data, M_KWGPU);
	return (0);
}

static int
kwgpu_get_caps(struct kwgpu_softc *sc, struct drm_virtgpu_get_caps *gc)
{
	struct kwgpu_capinfo *ci;
	void *buf;
	uint32_t size, n;
	u_int i;
	int error;

	ci = NULL;
	if ((error = sx_xlock_sig(&sc->cap_sx)) != 0)
		return (error);
	if ((error = kwgpu_capinfo_load(sc, false)) != 0)
		goto out;
	mtx_lock(&sc->mtx);
	for (i = 0; i < sc->ncapinfo; i++) {
		ci = &sc->capinfo[i];
		if (ci->id == gc->cap_set_id && gc->cap_set_ver <= ci->version)
			break;
	}
	if (i == sc->ncapinfo) {
		mtx_unlock(&sc->mtx);
		error = EINVAL;
		goto out;
	}
	size = ci->size;
	if (size > KWGPU_CAPSET_MAX) {
		mtx_unlock(&sc->mtx);
		error = EIO;
		goto out;
	}
	if (ci->data == NULL || ci->cached_version != gc->cap_set_ver) {
		mtx_unlock(&sc->mtx);
		if ((error = kwgpu_capset_fetch(sc, i, gc->cap_set_id,
		    gc->cap_set_ver, size)) != 0)
			goto out;
		mtx_lock(&sc->mtx);
		/* A restore in between dropped it: try again. */
		if (i >= sc->ncapinfo || ci->data == NULL) {
			mtx_unlock(&sc->mtx);
			error = EAGAIN;
			goto out;
		}
	}
	n = MIN(gc->size, size);
	buf = malloc(n, M_KWGPU, M_NOWAIT);
	if (buf != NULL)
		memcpy(buf, ci->data, n);
	mtx_unlock(&sc->mtx);
	if (buf == NULL) {
		error = ENOMEM;
		goto out;
	}
	error = copyout(buf, (void *)(uintptr_t)gc->addr, n);
	free(buf, M_KWGPU);
out:
	sx_xunlock(&sc->cap_sx);
	return (error);
}

/* A new buffer of size bytes (whole pages), zeroed and wired. */
static int
kwgpu_bo_alloc(struct kwgpu_softc *sc, uint32_t size, struct kwgpu_bo **bop)
{
	struct kwgpu_bo *bo;
	vm_page_t m;
	vm_pindex_t i;
	int id;

	mtx_lock(&sc->mtx);
	if (sc->wired + size > kwgpu_wired_max) {
		mtx_unlock(&sc->mtx);
		return (ENOMEM);
	}
	sc->wired += size;
	sc->nbos++;
	mtx_unlock(&sc->mtx);
	if ((id = alloc_unr(sc->ids)) == -1) {
		mtx_lock(&sc->mtx);
		sc->wired -= size;
		sc->nbos--;
		mtx_unlock(&sc->mtx);
		return (ENOMEM);
	}
	bo = malloc(sizeof(*bo), M_KWGPU, M_WAITOK | M_ZERO);
	bo->sc = sc;
	bo->refs = 1;
	bo->res_id = id;
	bo->size = size;
	bo->obj = vm_object_allocate(OBJT_PHYS, atop(size));
	VM_OBJECT_WLOCK(bo->obj);
	for (i = 0; i < atop(size); i++) {
		m = vm_page_grab(bo->obj, i, VM_ALLOC_NORMAL | VM_ALLOC_WIRED |
		    VM_ALLOC_ZERO);
		vm_page_valid(m);
		vm_page_xunbusy(m);
	}
	VM_OBJECT_WUNLOCK(bo->obj);
	*bop = bo;
	return (0);
}

/* The host's copy of bo's page list. */
static int
kwgpu_bo_attach_backing(struct kwgpu_softc *sc, struct kwgpu_bo *bo)
{
	struct virtio_gpu_resource_attach_backing *cmd;
	struct virtio_gpu_mem_entry *ent;
	struct kwgpu_req *req;
	vm_paddr_t pa;
	vm_pindex_t i;
	uint32_t n;

	req = kwgpu_req_alloc(sizeof(*cmd) + atop(bo->size) * sizeof(*ent),
	    sizeof(struct virtio_gpu_ctrl_hdr));
	cmd = req->cmd;
	ent = (struct virtio_gpu_mem_entry *)(cmd + 1);
	n = 0;
	VM_OBJECT_RLOCK(bo->obj);
	for (i = 0; i < atop(bo->size); i++) {
		pa = VM_PAGE_TO_PHYS(vm_page_lookup(bo->obj, i));
		/* Adjacent pages are one entry. */
		if (n != 0 && le64toh(ent[n - 1].addr) +
		    le32toh(ent[n - 1].length) == pa) {
			ent[n - 1].length = htole32(le32toh(ent[n - 1].length) +
			    PAGE_SIZE);
			continue;
		}
		ent[n].addr = htole64(pa);
		ent[n].length = htole32(PAGE_SIZE);
		n++;
	}
	VM_OBJECT_RUNLOCK(bo->obj);
	req->cmdlen = sizeof(*cmd) + n * sizeof(*ent);
	cmd->hdr.type = htole32(VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING);
	cmd->resource_id = htole32(bo->res_id);
	cmd->nr_entries = htole32(n);
	return (kwgpu_call(sc, req, 0));
}

static int
kwgpu_resource_create(struct kwgpu_file *f,
    struct drm_virtgpu_resource_create *rc)
{
	struct virtio_gpu_resource_create_3d *cmd;
	struct kwgpu_softc *sc;
	struct kwgpu_handle *h;
	struct kwgpu_req *req;
	struct kwgpu_bo *bo;
	uint32_t ctx_id, handle;
	uint64_t size;
	int error, uerr;

	sc = f->sc;
	size = round_page((uint64_t)MAX(rc->size, 1));
	if (size > KWGPU_BO_MAX)
		return (ENOMEM);
	/* The handle first: a number never named is just skipped. */
	mtx_lock(&sc->mtx);
	handle = f->next_handle <= KWGPU_HANDLE_MAX ? f->next_handle++ : 0;
	mtx_unlock(&sc->mtx);
	if (handle == 0)
		return (ENOMEM);
	if ((error = kwgpu_file_ctx(f, &ctx_id)) != 0)
		return (error);
	if ((error = kwgpu_bo_alloc(sc, size, &bo)) != 0)
		return (error);
	bo->target = rc->target;
	bo->width = rc->width;
	bo->height = MAX(rc->height, 1);
	bo->layers = MAX(rc->depth, 1) * MAX(rc->array_size, 1);
	if (bo->layers / MAX(rc->depth, 1) != MAX(rc->array_size, 1))
		bo->layers = UINT32_MAX;
	bo->last_level = rc->last_level;

	req = kwgpu_req_alloc(sizeof(*cmd), sizeof(struct virtio_gpu_ctrl_hdr));
	cmd = req->cmd;
	cmd->hdr.type = htole32(VIRTIO_GPU_CMD_RESOURCE_CREATE_3D);
	cmd->resource_id = htole32(bo->res_id);
	cmd->target = htole32(rc->target);
	cmd->format = htole32(rc->format);
	cmd->bind = htole32(rc->bind);
	cmd->width = htole32(rc->width);
	cmd->height = htole32(rc->height);
	cmd->depth = htole32(rc->depth);
	cmd->array_size = htole32(rc->array_size);
	cmd->last_level = htole32(rc->last_level);
	cmd->nr_samples = htole32(rc->nr_samples);
	cmd->flags = htole32(rc->flags);
	if ((error = kwgpu_call(sc, req, 0)) != 0) {
		/*
		 * The host keeps the record of a create its renderer refused:
		 * release it. Unanswered (the host stopped) or gone, there
		 * is nothing to send. The pages were never given to the host.
		 */
		if (error == ETIMEDOUT || error == ENXIO)
			kwgpu_id_put(sc, bo->res_id, error, false);
		else {
			uerr = kwgpu_call(sc, kwgpu_res_cmd(
			    VIRTIO_GPU_CMD_RESOURCE_UNREF, 0, bo->res_id), 0);
			kwgpu_id_put(sc, bo->res_id, uerr, true);
		}
		kwgpu_bo_unalloc(bo);
		return (error);
	}
	/* From here the host has it: kwgpu_bo_rele() releases it. */
	if ((error = kwgpu_bo_attach_backing(sc, bo)) != 0 ||
	    (error = kwgpu_call(sc, kwgpu_res_cmd(
	    VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE, ctx_id, bo->res_id), 0)) != 0) {
		kwgpu_bo_rele(bo);
		return (error);
	}

	h = malloc(sizeof(*h), M_KWGPU, M_WAITOK | M_ZERO);
	h->bo = bo;
	h->handle = handle;
	mtx_lock(&sc->mtx);
	RB_INSERT(kwgpu_handles, &f->handles, h);
	mtx_unlock(&sc->mtx);
	rc->bo_handle = h->handle;
	rc->res_handle = bo->res_id;
	return (0);
}

static int
kwgpu_gem_close(struct kwgpu_file *f, struct drm_gem_close *gc)
{
	struct kwgpu_handle key, *h;
	struct kwgpu_softc *sc;

	sc = f->sc;
	key.handle = gc->handle;
	/* An import of the buffer attaches it after this detaches it. */
	sx_xlock(&f->ctx_sx);
	mtx_lock(&sc->mtx);
	h = RB_FIND(kwgpu_handles, &f->handles, &key);
	if (h != NULL)
		RB_REMOVE(kwgpu_handles, &f->handles, h);
	mtx_unlock(&sc->mtx);
	if (h == NULL) {
		sx_xunlock(&f->ctx_sx);
		return (EINVAL);
	}
	/* A handle exists only after the file's context was made. */
	(void)kwgpu_call(sc, kwgpu_res_cmd(VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE,
	    f->ctx_id, h->bo->res_id), 0);
	sx_xunlock(&f->ctx_sx);
	kwgpu_bo_rele(h->bo);
	free(h, M_KWGPU);
	return (0);
}

/* PRIME_HANDLE_TO_FD: a new dmabuf for the buffer handle names. */
static int
kwgpu_prime_export(struct kwgpu_file *f, struct drm_prime_handle *ph,
    struct thread *td)
{
	struct kwgpu_bo *bo;
	struct file *fp;
	int error, fd;

	if ((ph->flags & ~(DRM_CLOEXEC | DRM_RDWR)) != 0)
		return (EINVAL);
	if ((bo = kwgpu_bo_lookup(f, ph->handle)) == NULL)
		return (ENOENT);
	error = falloc_caps(td, &fp, &fd,
	    (ph->flags & DRM_CLOEXEC) != 0 ? O_CLOEXEC : 0, NULL);
	if (error != 0) {
		kwgpu_bo_rele(bo);
		return (error);
	}
	/* The file takes the lookup's reference. */
	finit(fp, FREAD | ((ph->flags & DRM_RDWR) != 0 ? FWRITE : 0),
	    DTYPE_DEV, bo, &kwgpu_dmabuf_ops);
	fdrop(fp, td);
	ph->fd = fd;
	return (0);
}

/*
 * PRIME_FD_TO_HANDLE: the file's handle for a dmabuf's buffer, the one it
 * has if it has one (as DRM does: one handle per file and buffer), else a
 * new one. As in Linux's driver every handle is attached to the file's
 * context, which an import makes if the file has none yet.
 */
static int
kwgpu_prime_import(struct kwgpu_file *f, struct drm_prime_handle *ph,
    struct thread *td)
{
	struct kwgpu_handle *h;
	struct kwgpu_softc *sc;
	struct kwgpu_bo *bo;
	struct file *fp;
	uint32_t ctx_id, handle;
	int error;

	sc = f->sc;
	if ((error = fget(td, ph->fd, &cap_no_rights, &fp)) != 0)
		return (error);
	if (fp->f_ops != &kwgpu_dmabuf_ops ||
	    ((struct kwgpu_bo *)fp->f_data)->sc != sc) {
		fdrop(fp, td);
		return (EINVAL);
	}
	bo = fp->f_data;
	mtx_lock(&sc->mtx);
	bo->refs++;
	mtx_unlock(&sc->mtx);
	fdrop(fp, td);

	if ((error = kwgpu_file_ctx(f, &ctx_id)) != 0) {
		kwgpu_bo_rele(bo);
		return (error);
	}
	sx_xlock(&f->ctx_sx);
	mtx_lock(&sc->mtx);
	RB_FOREACH(h, kwgpu_handles, &f->handles)
		if (h->bo == bo)
			break;
	if (h != NULL) {
		/* The file has the buffer: its handle, no new reference. */
		ph->handle = h->handle;
		mtx_unlock(&sc->mtx);
		sx_xunlock(&f->ctx_sx);
		kwgpu_bo_rele(bo);
		return (0);
	}
	handle = f->next_handle <= KWGPU_HANDLE_MAX ? f->next_handle++ : 0;
	mtx_unlock(&sc->mtx);
	if (handle == 0) {
		sx_xunlock(&f->ctx_sx);
		kwgpu_bo_rele(bo);
		return (ENOMEM);
	}
	error = kwgpu_call(sc, kwgpu_res_cmd(VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE,
	    ctx_id, bo->res_id), 0);
	if (error != 0) {
		sx_xunlock(&f->ctx_sx);
		kwgpu_bo_rele(bo);
		return (error);
	}
	/* The handle takes the reference. */
	h = malloc(sizeof(*h), M_KWGPU, M_WAITOK | M_ZERO);
	h->bo = bo;
	h->handle = handle;
	mtx_lock(&sc->mtx);
	RB_INSERT(kwgpu_handles, &f->handles, h);
	mtx_unlock(&sc->mtx);
	sx_xunlock(&f->ctx_sx);
	ph->handle = handle;
	return (0);
}

static int
kwgpu_dmabuf_stat(struct file *fp, struct stat *sb, struct ucred *active_cred)
{
	struct kwgpu_bo *bo;

	bo = fp->f_data;
	bzero(sb, sizeof(*sb));
	sb->st_mode = S_IFREG | S_IRUSR | S_IWUSR;
	sb->st_nlink = 1;
	sb->st_dev = dev2udev(bo->sc->cdev);
	sb->st_ino = bo->res_id;
	sb->st_size = bo->size;
	sb->st_blksize = PAGE_SIZE;
	return (0);
}

static int
kwgpu_dmabuf_close(struct file *fp, struct thread *td)
{
	kwgpu_bo_rele(fp->f_data);
	return (0);
}

static int
kwgpu_dmabuf_fill_kinfo(struct file *fp, struct kinfo_file *kif,
    struct filedesc *fdp)
{
	kif->kf_type = KF_TYPE_DEV;
	return (0);
}

/*
 * A transfer's box, level and offset against what the buffer was created
 * with. The host checks the bytes it touches against the backing; this
 * keeps nonsense from reaching it and catches arithmetic that wraps.
 */
static bool
kwgpu_box_ok(struct kwgpu_bo *bo, struct drm_virtgpu_3d_transfer_to_host *t)
{
	if (t->level > bo->last_level || t->offset >= bo->size)
		return (false);
	if ((uint64_t)t->box.x + t->box.w > bo->width ||
	    (uint64_t)t->box.y + t->box.h > bo->height ||
	    (uint64_t)t->box.z + t->box.d > bo->layers)
		return (false);
	return (true);
}

static int
kwgpu_transfer(struct kwgpu_file *f, uint32_t type,
    struct drm_virtgpu_3d_transfer_to_host *t)
{
	struct virtio_gpu_transfer_host_3d *cmd;
	struct kwgpu_softc *sc;
	struct kwgpu_req *req;
	struct kwgpu_bo *bo;
	uint32_t ctx_id;
	uint64_t fence;
	int error;

	CTASSERT(sizeof(struct drm_virtgpu_3d_transfer_to_host) ==
	    sizeof(struct drm_virtgpu_3d_transfer_from_host));
	sc = f->sc;
	if ((bo = kwgpu_bo_lookup(f, t->bo_handle)) == NULL)
		return (ENOENT);
	if (!kwgpu_box_ok(bo, t)) {
		kwgpu_bo_rele(bo);
		return (EINVAL);
	}
	if ((error = kwgpu_file_ctx(f, &ctx_id)) != 0) {
		kwgpu_bo_rele(bo);
		return (error);
	}
	req = kwgpu_req_alloc(sizeof(*cmd), sizeof(struct virtio_gpu_ctrl_hdr));
	cmd = req->cmd;
	cmd->hdr.type = htole32(type);
	cmd->hdr.ctx_id = htole32(ctx_id);
	cmd->box.x = htole32(t->box.x);
	cmd->box.y = htole32(t->box.y);
	cmd->box.z = htole32(t->box.z);
	cmd->box.w = htole32(t->box.w);
	cmd->box.h = htole32(t->box.h);
	cmd->box.d = htole32(t->box.d);
	cmd->offset = htole64(t->offset);
	cmd->resource_id = htole32(bo->res_id);
	cmd->level = htole32(t->level);
	cmd->stride = htole32(t->stride);
	cmd->layer_stride = htole32(t->layer_stride);
	error = kwgpu_submit(sc, req, KWGPU_INTR | KWGPU_ASYNC, KWGPU_TIMEOUT,
	    &fence);
	if (error == 0)
		kwgpu_bo_fence(bo, fence);
	kwgpu_bo_rele(bo);
	return (error);
}

static int
kwgpu_execbuffer(struct kwgpu_file *f, struct drm_virtgpu_execbuffer *eb)
{
	struct virtio_gpu_cmd_submit *cmd;
	struct kwgpu_softc *sc;
	struct kwgpu_req *req;
	struct kwgpu_bo **bos;
	uint32_t *handles, ctx_id, i, n;
	uint64_t fence;
	int error;

	sc = f->sc;
	if (eb->flags != 0 || eb->num_in_syncobjs != 0 ||
	    eb->num_out_syncobjs != 0)
		return (EINVAL);
	if (eb->size > KWGPU_EXEC_MAX || eb->num_bo_handles > KWGPU_EXEC_MAX_BOS)
		return (ENOMEM);
	n = eb->num_bo_handles;
	bos = NULL;
	if (n != 0) {
		handles = malloc(n * sizeof(*handles), M_KWGPU, M_WAITOK);
		error = copyin((void *)(uintptr_t)eb->bo_handles, handles,
		    n * sizeof(*handles));
		bos = malloc(n * sizeof(*bos), M_KWGPU, M_WAITOK | M_ZERO);
		for (i = 0; error == 0 && i < n; i++)
			if ((bos[i] = kwgpu_bo_lookup(f, handles[i])) == NULL)
				error = ENOENT;
		free(handles, M_KWGPU);
		if (error != 0)
			goto out;
	}
	if ((error = kwgpu_file_ctx(f, &ctx_id)) != 0)
		goto out;
	req = kwgpu_req_alloc(sizeof(*cmd) + eb->size,
	    sizeof(struct virtio_gpu_ctrl_hdr));
	cmd = req->cmd;
	if ((error = copyin((void *)(uintptr_t)eb->command, cmd + 1,
	    eb->size)) != 0) {
		free(req, M_KWGPU);
		goto out;
	}
	cmd->hdr.type = htole32(VIRTIO_GPU_CMD_SUBMIT_3D);
	cmd->hdr.ctx_id = htole32(ctx_id);
	cmd->size = htole32(eb->size);
	error = kwgpu_submit(sc, req, KWGPU_INTR | KWGPU_ASYNC, KWGPU_TIMEOUT,
	    &fence);
	for (i = 0; error == 0 && i < n; i++)
		kwgpu_bo_fence(bos[i], fence);
out:
	for (i = 0; i < n && bos != NULL; i++)
		if (bos[i] != NULL)
			kwgpu_bo_rele(bos[i]);
	free(bos, M_KWGPU);
	return (error);
}

static int
kwgpu_wait(struct kwgpu_file *f, struct drm_virtgpu_3d_wait *wt)
{
	struct kwgpu_softc *sc;
	struct kwgpu_bo *bo;
	int error, t0, left;

	sc = f->sc;
	if ((bo = kwgpu_bo_lookup(f, wt->handle)) == NULL)
		return (ENOENT);
	error = 0;
	t0 = ticks;
	mtx_lock(&sc->mtx);
	while (sc->fence_done < bo->fence) {
		if (kwvirtio_gone(sc->dev)) {
			error = ENXIO;
			break;
		}
		if (sc->stopped) {
			error = EIO;
			break;
		}
		left = KWGPU_WAIT_TIMEOUT - (ticks - t0);
		if ((wt->flags & VIRTGPU_WAIT_NOWAIT) != 0 || left <= 0) {
			error = EBUSY;
			break;
		}
		kwgpu_reap_locked(sc);
		if (sc->fence_done >= bo->fence)
			break;
		error = msleep(&sc->fence_done, &sc->mtx, PCATCH, "kwgpuw",
		    left);
		if (error != 0 && error != EWOULDBLOCK)
			break;
		error = 0;
	}
	mtx_unlock(&sc->mtx);
	kwgpu_bo_rele(bo);
	return (error);
}

static int
kwgpu_ioctl(struct cdev *cdev, u_long cmd, caddr_t data, int fflag,
    struct thread *td)
{
	struct drm_virtgpu_resource_info *ri;
	struct drm_virtgpu_map *map;
	struct drm_get_cap *gc;
	struct kwgpu_softc *sc;
	struct kwgpu_file *f;
	struct kwgpu_bo *bo;
	int error;

	sc = cdev->si_drv1;
	if ((error = devfs_get_cdevpriv((void **)&f)) != 0)
		return (error);
	/* A gone device: only what drops the file's state still works. */
	if (kwvirtio_gone(sc->dev) && cmd != DRM_IOCTL_GEM_CLOSE)
		return (ENXIO);
	switch (cmd) {
	case DRM_IOCTL_VERSION:
		return (kwgpu_version((struct drm_version *)data));
	case DRM_IOCTL_GET_CAP:
		gc = (struct drm_get_cap *)data;
		switch (gc->capability) {
		case DRM_CAP_TIMESTAMP_MONOTONIC:
			gc->value = 1;
			return (0);
		case DRM_CAP_PRIME:
			gc->value = DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT;
			return (0);
		case DRM_CAP_DUMB_BUFFER:
		case DRM_CAP_SYNCOBJ:
		case DRM_CAP_SYNCOBJ_TIMELINE:
			gc->value = 0;
			return (0);
		}
		return (EINVAL);
	case DRM_IOCTL_SET_CLIENT_CAP:
		return (EINVAL);
	case DRM_IOCTL_GEM_CLOSE:
		return (kwgpu_gem_close(f, (struct drm_gem_close *)data));
	case DRM_IOCTL_PRIME_HANDLE_TO_FD:
		return (kwgpu_prime_export(f, (struct drm_prime_handle *)data,
		    td));
	case DRM_IOCTL_PRIME_FD_TO_HANDLE:
		return (kwgpu_prime_import(f, (struct drm_prime_handle *)data,
		    td));
	case DRM_IOCTL_VIRTGPU_GETPARAM:
		return (kwgpu_getparam(sc, (struct drm_virtgpu_getparam *)data));
	case DRM_IOCTL_VIRTGPU_GET_CAPS:
		return (kwgpu_get_caps(sc, (struct drm_virtgpu_get_caps *)data));
	case DRM_IOCTL_VIRTGPU_RESOURCE_CREATE:
		return (kwgpu_resource_create(f,
		    (struct drm_virtgpu_resource_create *)data));
	case DRM_IOCTL_VIRTGPU_RESOURCE_INFO:
		ri = (struct drm_virtgpu_resource_info *)data;
		if ((bo = kwgpu_bo_lookup(f, ri->bo_handle)) == NULL)
			return (ENOENT);
		ri->res_handle = bo->res_id;
		ri->size = bo->size;
		ri->blob_mem = 0;
		kwgpu_bo_rele(bo);
		return (0);
	case DRM_IOCTL_VIRTGPU_MAP:
		map = (struct drm_virtgpu_map *)data;
		if ((bo = kwgpu_bo_lookup(f, map->handle)) == NULL)
			return (ENOENT);
		kwgpu_bo_rele(bo);
		map->offset = (uint64_t)map->handle << KWGPU_MAP_SHIFT;
		return (0);
	case DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST:
		return (kwgpu_transfer(f, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D,
		    (struct drm_virtgpu_3d_transfer_to_host *)data));
	case DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST:
		return (kwgpu_transfer(f, VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D,
		    (struct drm_virtgpu_3d_transfer_to_host *)data));
	case DRM_IOCTL_VIRTGPU_EXECBUFFER:
		return (kwgpu_execbuffer(f,
		    (struct drm_virtgpu_execbuffer *)data));
	case DRM_IOCTL_VIRTGPU_WAIT:
		return (kwgpu_wait(f, (struct drm_virtgpu_3d_wait *)data));
	}
	return (ENOTTY);
}

/*
 * mmap(2) at MAP's offset: the handle in the high half, the offset into
 * the buffer in the low. The mapping holds a reference to the buffer's
 * object, which outlives the buffer: its pages are unwired when the host
 * releases the buffer and freed with the object.
 */
static int
kwgpu_mmap_single(struct cdev *cdev, vm_ooffset_t *offset, vm_size_t size,
    vm_object_t *objp, int nprot)
{
	struct kwgpu_file *f;
	struct kwgpu_bo *bo;
	uint64_t handle, off;
	int error;

	if ((error = devfs_get_cdevpriv((void **)&f)) != 0)
		return (error);
	handle = *offset >> KWGPU_MAP_SHIFT;
	off = *offset & ((1ULL << KWGPU_MAP_SHIFT) - 1);
	if (handle == 0 || handle > KWGPU_HANDLE_MAX ||
	    (bo = kwgpu_bo_lookup(f, handle)) == NULL)
		return (EINVAL);
	if (size == 0 || size > bo->size || off > bo->size - size) {
		kwgpu_bo_rele(bo);
		return (EINVAL);
	}
	vm_object_reference(bo->obj);
	*objp = bo->obj;
	*offset = off;
	kwgpu_bo_rele(bo);
	return (0);
}

static int
kwgpu_sysctl_wired(SYSCTL_HANDLER_ARGS)
{
	struct kwgpu_softc *sc;
	uint64_t v;

	sc = arg1;
	mtx_lock(&sc->mtx);
	v = sc->wired;
	mtx_unlock(&sc->mtx);
	return (sysctl_handle_64(oidp, &v, 0, req));
}

static int
kwgpu_probe(device_t dev)
{
	return (VIRTIO_SIMPLE_PROBE(dev, kwgpu));
}

static int
kwgpu_attach(device_t dev)
{
	struct sysctl_oid_list *child;
	struct sysctl_ctx_list *ctx;
	struct kwgpu_softc *sc;
	struct vq_alloc_info vqi;
	uint64_t features;
	int error;

	/* One render node, with one identity (kwgpu_pci.c). */
	if (device_get_unit(dev) != 0) {
		device_printf(dev, "only kwgpu0 is supported\n");
		return (ENXIO);
	}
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
	sx_init(&sc->cap_sx, "kwgpu capsets");
	VQ_ALLOC_INFO_INIT(&vqi, 0, kwgpu_ctrlq_intr, sc, &sc->ctrlq,
	    "%s control", device_get_nameunit(dev));
	error = virtio_alloc_virtqueues(dev, 1, &vqi);
	if (error == 0)
		error = virtio_setup_intr(dev, INTR_TYPE_MISC);
	if (error != 0) {
		device_printf(dev, "cannot set the control queue up: %d\n",
		    error);
		sx_destroy(&sc->cap_sx);
		mtx_destroy(&sc->mtx);
		return (error);
	}
	virtqueue_enable_intr(sc->ctrlq);
	sc->ids = new_unrhdr(1, INT32_MAX, NULL);
	if (kwgpu_wired_max == 0)
		kwgpu_wired_max = ptoa((u_long)physmem) / 4;

	ctx = device_get_sysctl_ctx(dev);
	child = SYSCTL_CHILDREN(device_get_sysctl_tree(dev));
	SYSCTL_ADD_PROC(ctx, child, OID_AUTO, "wired",
	    CTLTYPE_U64 | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    kwgpu_sysctl_wired, "QU", "Bytes of buffers wired");
	SYSCTL_ADD_UINT(ctx, child, OID_AUTO, "buffers", CTLFLAG_RD,
	    &sc->nbos, 0, "Buffers");
	SYSCTL_ADD_UINT(ctx, child, OID_AUTO, "files", CTLFLAG_RD,
	    &sc->nfiles, 0, "Open files of the render node");

	sc->restore_tag = EVENTHANDLER_REGISTER(wasm_restore, kwgpu_restored,
	    sc, EVENTHANDLER_PRI_ANY);
	return (0);
}

/*
 * After DRIVER_OK: the capsets' information, then the node's PCI
 * identity, then the node, named as drm-kmod names a render node (libdrm
 * finds the node's sysctls from drm/N).
 */
static int
kwgpu_attach_completed(device_t dev)
{
	struct make_dev_args args;
	struct kwgpu_softc *sc;
	struct cdev *alias;
	int error;

	sc = device_get_softc(dev);
	sx_xlock(&sc->cap_sx);
	(void)kwgpu_capinfo_load(sc, true);
	sx_xunlock(&sc->cap_sx);

	make_dev_args_init(&args);
	args.mda_devsw = &kwgpu_cdevsw;
	args.mda_uid = UID_ROOT;
	args.mda_gid = GID_VIDEO;
	args.mda_mode = 0660;
	args.mda_si_drv1 = sc;
	kwgpu_pci_attach(dev);
	if ((error = make_dev_s(&args, &sc->cdev, "drm/%d",
	    KWGPU_RENDER_MINOR)) != 0) {
		device_printf(dev, "cannot create the render node: %d\n",
		    error);
		return (0);
	}
	if ((error = make_dev_alias_p(MAKEDEV_WAITOK, &alias, sc->cdev,
	    "dri/renderD%d", KWGPU_RENDER_MINOR)) != 0)
		device_printf(dev, "cannot link dri/renderD%d: %d\n",
		    KWGPU_RENDER_MINOR, error);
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
