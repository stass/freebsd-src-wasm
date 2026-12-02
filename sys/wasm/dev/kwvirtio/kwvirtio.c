/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * kwvirtio: a virtio(4) transport to the device models of the unkernel
 * host, kwvirtio0, kwvirtio1, ..., one per host device, each the parent of
 * one virtio driver (kwgpu for virtio-gpu).
 *
 * The protocol is that of unkernel's Linux transport
 * (drivers/virtio/kwvirtio.c, host side js/core/virtio.ts). Wasm cannot
 * trap MMIO, so where virtio_mmio.c writes registers this transport calls
 * one of nine host imports: the device ID, its features and the accepted
 * ones, the config space, the status, a queue's largest size and its ring
 * addresses, the notification, and the interrupt status. None of them
 * suspends; the host copies config bytes during the call, and reads and
 * writes the rings and their buffers in kernel memory in place, during a
 * notification or later.
 *
 * The rings are virtqueue.c's split rings, VERSION_1 and nothing else
 * (indirect descriptors and EVENT_IDX are masked off, as the Linux
 * transport has them; no ACCESS_PLATFORM): their addresses
 * and every buffer's are physical, which on the direct map is the offset
 * into the kernel's linear memory that the host reads (busdma is the
 * identity, busdma_machdep.c).
 *
 * All devices share WASM_IRQ_VIRTIO. Its handler is a filter, so it only
 * schedules a task (on a fast taskqueue of its own, whose lock a filter
 * may take), which reads and clears each device's interrupt status
 * and runs the driver's config-change and queue handlers.
 *
 * Snapshots: the host saves and restores the transport's state (status,
 * features, each queue's rings and position), so a restored kernel goes
 * on with its queues as they were; the drivers drop what the old host
 * held on the wasm_restore event. The snapshot point waits until no queue
 * has a buffer in flight (kwvirtio_busy()), as it waits for kwblk. A host
 * that restores a snapshot without the device, or without a feature the
 * driver negotiated, leaves it gone (kwvirtio_restored()).
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/endian.h>
#include <sys/eventhandler.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/priority.h>
#include <sys/sbuf.h>
#include <sys/taskqueue.h>

#include <machine/wasm.h>

#include <dev/virtio/virtio.h>
#include <dev/virtio/virtio_config.h>
#include <dev/virtio/virtqueue.h>

#include <wasm/dev/kwvirtio/kwvirtio.h>

#include "virtio_bus_if.h"
#include "virtio_if.h"

#define	KWVIRTIO_MAX_DEVS	8

/* The largest queue virtio allows (and a ring's 16-bit indexes). */
#define	KWVIRTIO_QUEUE_MAX	32768

/* The ring alignment (only the legacy layout would use it). */
#define	KWVIRTIO_VRING_ALIGN	PAGE_SIZE

/* The interrupt status bits, as virtio-mmio's. */
#define	KWVIRTIO_INT_VRING	0x1
#define	KWVIRTIO_INT_CONFIG	0x2

#define	__unkernel_import(name)						\
	__attribute__((import_module("unkernel"), import_name(#name)))

/* Device index's virtio device ID; <= 0: there is no such device. */
int	wasm_driver_virtio_init(uint32_t index)
	    __unkernel_import(wasm_driver_virtio_init);
/* The device's feature bits. */
uint64_t wasm_driver_virtio_features(uint32_t dev)
	    __unkernel_import(wasm_driver_virtio_features);
/* The features the driver accepted; < 0: refused. */
int	wasm_driver_virtio_set_features(uint32_t dev, uint64_t features)
	    __unkernel_import(wasm_driver_virtio_set_features);
/*
 * Copy len bytes of the config space at offset to buf (write 0) or from
 * it (write 1). Multi-byte fields are little-endian. A device that is
 * gone leaves buf alone.
 */
void	wasm_driver_virtio_config(uint32_t dev, uint32_t offset, void *buf,
	    uint32_t len, uint32_t write)
	    __unkernel_import(wasm_driver_virtio_config);
/* The driver's status byte; 0 resets the device. */
void	wasm_driver_virtio_status(uint32_t dev, uint32_t status)
	    __unkernel_import(wasm_driver_virtio_status);
/* The largest size of queue index; 0: there is no such queue. */
uint32_t wasm_driver_virtio_queue_max(uint32_t dev, uint32_t index)
	    __unkernel_import(wasm_driver_virtio_queue_max);
/* Queue index is ready with num entries at these rings, or num 0: unused. */
int	wasm_driver_virtio_queue_set(uint32_t dev, uint32_t index,
	    uint32_t num, uint64_t desc, uint64_t avail, uint64_t used)
	    __unkernel_import(wasm_driver_virtio_queue_set);
/* Queue index has new available buffers. */
void	wasm_driver_virtio_notify(uint32_t dev, uint32_t index)
	    __unkernel_import(wasm_driver_virtio_notify);
/* The device's interrupt status (KWVIRTIO_INT_*), cleared by the call. */
uint32_t wasm_driver_virtio_interrupt(uint32_t dev)
	    __unkernel_import(wasm_driver_virtio_interrupt);

struct kwvirtio_vq {
	struct virtqueue	*vq;
	bool			 no_intr;
};

struct kwvirtio_softc {
	device_t		 dev;
	device_t		 child;
	struct virtio_feature_desc *child_feat_desc;
	uint32_t		 index;		/* the host's device number */
	uint32_t		 devid;		/* the virtio device ID */
	uint64_t		 features;	/* negotiated */
	uint8_t			 status;
	bool			 gone;		/* see kwvirtio_gone() */
	int			 nvqs;
	struct kwvirtio_vq	*vqs;
};

static struct kwvirtio_softc *kwvirtio_softcs[KWVIRTIO_MAX_DEVS];
static struct taskqueue *kwvirtio_tq;
static struct task kwvirtio_task;
static bool kwvirtio_have_intr;

static void	kwvirtio_set_status(device_t, uint8_t);

static void
kwvirtio_reset(struct kwvirtio_softc *sc)
{
	/* The host resets the device, its queues and interrupt status. */
	sc->status = VIRTIO_CONFIG_STATUS_RESET;
	wasm_driver_virtio_status(sc->index, 0);
}

static void
kwvirtio_free_virtqueues(struct kwvirtio_softc *sc)
{
	int idx;

	for (idx = 0; idx < sc->nvqs; idx++) {
		wasm_driver_virtio_queue_set(sc->index, idx, 0, 0, 0, 0);
		virtqueue_free(sc->vqs[idx].vq);
	}
	free(sc->vqs, M_DEVBUF);
	sc->vqs = NULL;
	sc->nvqs = 0;
}

/*
 * Whether a buffer is in flight on any queue (or answered and not taken
 * yet) of a device that is not gone. The snapshot point waits until none
 * is (park.c): the host refuses a snapshot while it owes an answer. It
 * runs at the point, where nothing else runs.
 */
static bool
kwvirtio_busy(void)
{
	struct kwvirtio_softc *sc;
	int i, idx;

	for (i = 0; i < KWVIRTIO_MAX_DEVS; i++) {
		if ((sc = kwvirtio_softcs[i]) == NULL || sc->gone)
			continue;
		for (idx = 0; idx < sc->nvqs; idx++)
			if (!virtqueue_empty(sc->vqs[idx].vq))
				return (true);
	}
	return (false);
}

/*
 * The wasm_restore event, before the drivers' handlers, where nothing else
 * runs: the host may be another one. A device it does not have, or has
 * without a feature the driver negotiated, is gone: the host's device is
 * reset (it drops the queues and writes them no more), notifications stop
 * and the busy rule skips it. No buffer is in flight (the snapshot point
 * waits for that), so the driver has nothing to take back.
 */
static void
kwvirtio_restored(void *arg __unused)
{
	struct kwvirtio_softc *sc;
	uint64_t lack;
	int i, id;

	for (i = 0; i < KWVIRTIO_MAX_DEVS; i++) {
		if ((sc = kwvirtio_softcs[i]) == NULL || sc->gone)
			continue;
		id = wasm_driver_virtio_init(sc->index);
		lack = 0;
		if (id == sc->devid) {
			lack = sc->features &
			    ~wasm_driver_virtio_features(sc->index);
			if (lack == 0)
				continue;
		}
		if (id <= 0)
			device_printf(sc->dev,
			    "gone after the restore: the host has no device\n");
		else if (id != sc->devid)
			device_printf(sc->dev,
			    "gone after the restore: the host has device %d\n",
			    id);
		else
			device_printf(sc->dev, "gone after the restore: "
			    "the host lacks features %#jx\n", (uintmax_t)lack);
		sc->gone = true;
		kwvirtio_reset(sc);
	}
}

/* Set only where nothing else runs (kwvirtio_restored()), so unlocked. */
bool
kwvirtio_gone(device_t child)
{
	struct kwvirtio_softc *sc;

	sc = device_get_softc(device_get_parent(child));
	return (sc->gone);
}

/* The task of WASM_IRQ_VIRTIO: each device's config change and queues. */
static void
kwvirtio_intr_task(void *arg __unused, int pending __unused)
{
	struct kwvirtio_softc *sc;
	uint32_t status;
	int i, idx;

	bus_topo_lock();
	for (i = 0; i < KWVIRTIO_MAX_DEVS; i++) {
		if ((sc = kwvirtio_softcs[i]) == NULL || sc->gone)
			continue;
		status = wasm_driver_virtio_interrupt(sc->index);
		if ((status & KWVIRTIO_INT_CONFIG) != 0 && sc->child != NULL &&
		    device_is_attached(sc->child))
			VIRTIO_CONFIG_CHANGE(sc->child);
		if ((status & KWVIRTIO_INT_VRING) == 0)
			continue;
		for (idx = 0; idx < sc->nvqs; idx++)
			if (!sc->vqs[idx].no_intr)
				virtqueue_intr(sc->vqs[idx].vq);
	}
	bus_topo_unlock();
}

/* WASM_IRQ_VIRTIO: a filter, so leave the work to the task. */
static void
kwvirtio_intr(void *arg __unused)
{
	taskqueue_enqueue(kwvirtio_tq, &kwvirtio_task);
}

static void
kwvirtio_identify(driver_t *driver __unused, device_t parent)
{
	int i;

	for (i = 0; i < KWVIRTIO_MAX_DEVS; i++) {
		if (wasm_driver_virtio_init(i) <= 0)
			break;
		if (device_find_child(parent, "kwvirtio", i) == NULL)
			BUS_ADD_CHILD(parent, 0, "kwvirtio", i);
	}
}

static int
kwvirtio_probe(device_t dev)
{
	device_set_desc(dev, "Host virtio device");
	return (BUS_PROBE_DEFAULT);
}

static void
kwvirtio_probe_and_attach_child(struct kwvirtio_softc *sc)
{
	device_t child;

	child = sc->child;
	if (sc->gone || child == NULL ||
	    device_get_state(child) != DS_NOTPRESENT)
		return;
	if (device_probe(child) != 0)
		return;

	kwvirtio_set_status(sc->dev, VIRTIO_CONFIG_STATUS_DRIVER);
	if (device_attach(child) != 0) {
		kwvirtio_set_status(sc->dev, VIRTIO_CONFIG_STATUS_FAILED);
		kwvirtio_reset(sc);
		kwvirtio_free_virtqueues(sc);
		/* Reset the status for a later attempt. */
		kwvirtio_set_status(sc->dev, VIRTIO_CONFIG_STATUS_ACK);
	} else {
		kwvirtio_set_status(sc->dev, VIRTIO_CONFIG_STATUS_DRIVER_OK);
		VIRTIO_ATTACH_COMPLETED(child);
	}
}

static int
kwvirtio_attach(device_t dev)
{
	struct kwvirtio_softc *sc;
	int id, unit;

	unit = device_get_unit(dev);
	if (unit < 0 || unit >= KWVIRTIO_MAX_DEVS)
		return (ENXIO);
	if (!kwvirtio_have_intr) {
		device_printf(dev, "no virtio interrupt\n");
		return (ENXIO);
	}
	if ((id = wasm_driver_virtio_init(unit)) <= 0)
		return (ENXIO);
	sc = device_get_softc(dev);
	sc->dev = dev;
	sc->index = unit;
	sc->devid = id;

	kwvirtio_reset(sc);
	kwvirtio_set_status(dev, VIRTIO_CONFIG_STATUS_ACK);
	sc->child = device_add_child(dev, NULL, DEVICE_UNIT_ANY);
	if (sc->child == NULL) {
		device_printf(dev, "cannot create the child device\n");
		kwvirtio_reset(sc);
		return (ENOMEM);
	}
	kwvirtio_softcs[unit] = sc;
	device_printf(dev, "virtio device %d (%s)\n", id,
	    virtio_device_name(id) != NULL ? virtio_device_name(id) : "?");
	kwvirtio_probe_and_attach_child(sc);
	return (0);
}

static void
kwvirtio_driver_added(device_t dev, driver_t *driver __unused)
{
	kwvirtio_probe_and_attach_child(device_get_softc(dev));
}

static void
kwvirtio_child_detached(device_t dev, device_t child __unused)
{
	struct kwvirtio_softc *sc;

	sc = device_get_softc(dev);
	kwvirtio_reset(sc);
	kwvirtio_free_virtqueues(sc);
}

static int
kwvirtio_read_ivar(device_t dev, device_t child, int index,
    uintptr_t *result)
{
	struct kwvirtio_softc *sc;

	sc = device_get_softc(dev);
	if (sc->child != child)
		return (ENOENT);
	switch (index) {
	case VIRTIO_IVAR_DEVTYPE:
	case VIRTIO_IVAR_SUBDEVICE:
		*result = sc->devid;
		break;
	case VIRTIO_IVAR_VENDOR:
	case VIRTIO_IVAR_DEVICE:
	case VIRTIO_IVAR_SUBVENDOR:
		*result = 0;
		break;
	case VIRTIO_IVAR_MODERN:
		*result = 1;
		break;
	default:
		return (ENOENT);
	}
	return (0);
}

static int
kwvirtio_write_ivar(device_t dev, device_t child, int index, uintptr_t value)
{
	struct kwvirtio_softc *sc;

	sc = device_get_softc(dev);
	if (sc->child != child || index != VIRTIO_IVAR_FEATURE_DESC)
		return (ENOENT);
	sc->child_feat_desc = (void *)value;
	return (0);
}

/*
 * The child's features, the host's and the ring's in common, VERSION_1
 * always. The first negotiation names them in the boot log.
 */
static uint64_t
kwvirtio_negotiate_features(device_t dev, uint64_t child_features)
{
	struct kwvirtio_softc *sc;
	uint64_t host_features, features;

	sc = device_get_softc(dev);
	host_features = wasm_driver_virtio_features(sc->index);
	features = host_features & (child_features | VIRTIO_F_VERSION_1);
	features = virtio_filter_transport_features(features) &
	    ~(VIRTIO_RING_F_INDIRECT_DESC | VIRTIO_RING_F_EVENT_IDX);
	if (!device_is_attached(sc->child)) {
		virtio_describe(dev, "host", host_features,
		    sc->child_feat_desc);
		virtio_describe(dev, "negotiated", features,
		    sc->child_feat_desc);
	}
	sc->features = features;
	return (features);
}

static int
kwvirtio_finalize_features(device_t dev)
{
	struct kwvirtio_softc *sc;

	sc = device_get_softc(dev);
	if ((sc->features & VIRTIO_F_VERSION_1) == 0) {
		device_printf(dev, "the host does not offer VERSION_1\n");
		return (ENOTSUP);
	}
	if (wasm_driver_virtio_set_features(sc->index, sc->features) < 0) {
		device_printf(dev, "the host refused features %#jx\n",
		    (uintmax_t)sc->features);
		return (ENOTSUP);
	}
	kwvirtio_set_status(dev, VIRTIO_CONFIG_S_FEATURES_OK);
	return (0);
}

static bool
kwvirtio_with_feature(device_t dev, uint64_t feature)
{
	struct kwvirtio_softc *sc;

	sc = device_get_softc(dev);
	return ((sc->features & feature) != 0);
}

static int
kwvirtio_set_virtqueue(struct kwvirtio_softc *sc, int idx,
    struct virtqueue *vq)
{
	return (wasm_driver_virtio_queue_set(sc->index, idx,
	    virtqueue_size(vq), virtqueue_desc_paddr(vq),
	    virtqueue_avail_paddr(vq), virtqueue_used_paddr(vq)) < 0 ?
	    EINVAL : 0);
}

static int
kwvirtio_alloc_virtqueues(device_t dev, int nvqs,
    struct vq_alloc_info *vq_info)
{
	struct kwvirtio_softc *sc;
	struct vq_alloc_info *info;
	struct virtqueue *vq;
	uint32_t size;
	int idx, error;

	sc = device_get_softc(dev);
	if (sc->nvqs != 0)
		return (EALREADY);
	if (nvqs <= 0)
		return (EINVAL);
	sc->vqs = mallocarray(nvqs, sizeof(struct kwvirtio_vq), M_DEVBUF,
	    M_NOWAIT | M_ZERO);
	if (sc->vqs == NULL)
		return (ENOMEM);

	error = 0;
	for (idx = 0; idx < nvqs; idx++) {
		info = &vq_info[idx];
		size = wasm_driver_virtio_queue_max(sc->index, idx);
		if (size > KWVIRTIO_QUEUE_MAX) {
			device_printf(dev, "queue %d: size %u too large\n",
			    idx, size);
			error = ENXIO;
			break;
		}
		error = virtqueue_alloc(dev, idx, size, 0,
		    KWVIRTIO_VRING_ALIGN, ~(vm_paddr_t)0, info, &vq);
		if (error != 0) {
			device_printf(dev, "cannot allocate queue %d: %d\n",
			    idx, error);
			break;
		}
		error = kwvirtio_set_virtqueue(sc, idx, vq);
		if (error != 0) {
			device_printf(dev, "the host refused queue %d\n", idx);
			virtqueue_free(vq);
			break;
		}
		sc->vqs[idx].vq = *info->vqai_vq = vq;
		sc->vqs[idx].no_intr = info->vqai_intr == NULL;
		sc->nvqs++;
	}
	if (error != 0)
		kwvirtio_free_virtqueues(sc);
	return (error);
}

/* WASM_IRQ_VIRTIO serves every device from the start. */
static int
kwvirtio_setup_intr(device_t dev __unused, enum intr_type type __unused)
{
	return (0);
}

static void
kwvirtio_stop(device_t dev)
{
	kwvirtio_reset(device_get_softc(dev));
}

static int
kwvirtio_reinit(device_t dev, uint64_t features)
{
	struct kwvirtio_softc *sc;
	int idx, error;

	sc = device_get_softc(dev);
	if (sc->status != VIRTIO_CONFIG_STATUS_RESET)
		kwvirtio_stop(dev);
	kwvirtio_set_status(dev, VIRTIO_CONFIG_STATUS_ACK);
	kwvirtio_set_status(dev, VIRTIO_CONFIG_STATUS_DRIVER);
	kwvirtio_negotiate_features(dev, features);
	if ((error = kwvirtio_finalize_features(dev)) != 0)
		return (error);
	for (idx = 0; idx < sc->nvqs; idx++) {
		error = virtqueue_reinit(sc->vqs[idx].vq,
		    wasm_driver_virtio_queue_max(sc->index, idx));
		if (error == 0)
			error = kwvirtio_set_virtqueue(sc, idx,
			    sc->vqs[idx].vq);
		if (error != 0)
			return (error);
	}
	return (0);
}

static void
kwvirtio_reinit_complete(device_t dev)
{
	kwvirtio_set_status(dev, VIRTIO_CONFIG_STATUS_DRIVER_OK);
}

static void
kwvirtio_notify_vq(device_t dev, uint16_t queue, bus_size_t offset __unused)
{
	struct kwvirtio_softc *sc;

	sc = device_get_softc(dev);
	if (!sc->gone)
		wasm_driver_virtio_notify(sc->index, queue);
}

static void
kwvirtio_set_status(device_t dev, uint8_t status)
{
	struct kwvirtio_softc *sc;

	sc = device_get_softc(dev);
	if (status == VIRTIO_CONFIG_STATUS_RESET) {
		kwvirtio_reset(sc);
		return;
	}
	sc->status |= status;
	wasm_driver_virtio_status(sc->index, sc->status);
}

/*
 * The host copies the bytes during the call. The buffer is cleared first:
 * a device the host no longer has leaves it alone, and reads as zeros.
 */
static void
kwvirtio_read_dev_config(device_t dev, bus_size_t offset, void *dst,
    int length)
{
	struct kwvirtio_softc *sc;
	uint64_t v;

	sc = device_get_softc(dev);
	if (length != 1 && length != 2 && length != 4 && length != 8)
		panic("%s: invalid length %d", __func__, length);
	v = 0;
	wasm_driver_virtio_config(sc->index, offset, &v, length, 0);
	switch (length) {
	case 1:
		*(uint8_t *)dst = v;
		break;
	case 2:
		*(uint16_t *)dst = le16toh((uint16_t)v);
		break;
	case 4:
		*(uint32_t *)dst = le32toh((uint32_t)v);
		break;
	case 8:
		*(uint64_t *)dst = le64toh(v);
		break;
	}
}

static void
kwvirtio_write_dev_config(device_t dev, bus_size_t offset, const void *src,
    int length)
{
	struct kwvirtio_softc *sc;
	uint64_t v;

	sc = device_get_softc(dev);
	switch (length) {
	case 1:
		v = *(const uint8_t *)src;
		break;
	case 2:
		v = htole16(*(const uint16_t *)src);
		break;
	case 4:
		v = htole32(*(const uint32_t *)src);
		break;
	case 8:
		v = htole64(*(const uint64_t *)src);
		break;
	default:
		panic("%s: invalid length %d", __func__, length);
	}
	wasm_driver_virtio_config(sc->index, offset, &v, length, 1);
}

static int
kwvirtio_modevent(module_t mod __unused, int type, void *data __unused)
{
	int error;

	switch (type) {
	case MOD_LOAD:
		TASK_INIT(&kwvirtio_task, 0, kwvirtio_intr_task, NULL);
		kwvirtio_tq = taskqueue_create_fast("kwvirtio", M_WAITOK,
		    taskqueue_thread_enqueue, &kwvirtio_tq);
		taskqueue_start_threads(&kwvirtio_tq, 1, PI_DISK,
		    "kwvirtio taskq");
		/* The attach refuses the devices if this fails. */
		error = wasm_intr_establish(WASM_IRQ_VIRTIO, kwvirtio_intr,
		    NULL);
		kwvirtio_have_intr = error == 0;
		wasm_virtio_busy = kwvirtio_busy;
		EVENTHANDLER_REGISTER(wasm_restore, kwvirtio_restored, NULL,
		    EVENTHANDLER_PRI_FIRST);
		return (error);
	case MOD_QUIESCE:
	case MOD_UNLOAD:
		return (EBUSY);
	default:
		return (0);
	}
}

static device_method_t kwvirtio_methods[] = {
	DEVMETHOD(device_identify,		kwvirtio_identify),
	DEVMETHOD(device_probe,			kwvirtio_probe),
	DEVMETHOD(device_attach,		kwvirtio_attach),

	DEVMETHOD(bus_driver_added,		kwvirtio_driver_added),
	DEVMETHOD(bus_child_detached,		kwvirtio_child_detached),
	DEVMETHOD(bus_child_pnpinfo,		virtio_child_pnpinfo),
	DEVMETHOD(bus_read_ivar,		kwvirtio_read_ivar),
	DEVMETHOD(bus_write_ivar,		kwvirtio_write_ivar),

	DEVMETHOD(virtio_bus_negotiate_features, kwvirtio_negotiate_features),
	DEVMETHOD(virtio_bus_finalize_features,	kwvirtio_finalize_features),
	DEVMETHOD(virtio_bus_with_feature,	kwvirtio_with_feature),
	DEVMETHOD(virtio_bus_alloc_virtqueues,	kwvirtio_alloc_virtqueues),
	DEVMETHOD(virtio_bus_setup_intr,	kwvirtio_setup_intr),
	DEVMETHOD(virtio_bus_stop,		kwvirtio_stop),
	DEVMETHOD(virtio_bus_reinit,		kwvirtio_reinit),
	DEVMETHOD(virtio_bus_reinit_complete,	kwvirtio_reinit_complete),
	DEVMETHOD(virtio_bus_notify_vq,		kwvirtio_notify_vq),
	DEVMETHOD(virtio_bus_read_device_config, kwvirtio_read_dev_config),
	DEVMETHOD(virtio_bus_write_device_config, kwvirtio_write_dev_config),

	DEVMETHOD_END
};

static driver_t kwvirtio_driver = {
	"kwvirtio",
	kwvirtio_methods,
	sizeof(struct kwvirtio_softc)
};

DRIVER_MODULE(kwvirtio, nexus, kwvirtio_driver, kwvirtio_modevent, NULL);
MODULE_VERSION(kwvirtio, 1);
MODULE_DEPEND(kwvirtio, virtio, 1, 1, 1);
