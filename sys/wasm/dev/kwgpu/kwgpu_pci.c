/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * The PCI identity a virtio-gpu has on a virtual machine, given to
 * kwgpu's render node (PLAN.md section 3.13, part G).  libdrm on FreeBSD
 * takes every DRM node for a PCI device, as drm-kmod's are: from the
 * node's devfs name drm/N it reads the node's bus address in drm-kmod's
 * hw.dri.M.busid (M is N less 128 for a render node), then asks /dev/pci
 * (PCIOCGETCONF, with a pattern naming that address) for the vendor,
 * device, subsystem and revision ids; Mesa's loader picks its driver
 * (virtio_gpu) from those ids.  There is no PCI bus here, so this answers
 * those two questions as a virtio-gpu at 0000:00:01.0 would:
 * hw.dri.0.busid, and a /dev/pci (root:wheel 0644, as pci(4)'s) whose
 * PCIOCGETCONF lists that one device with pci(4)'s semantics (patterns,
 * offset, generation, a short buffer).  Every other ioctl is ENOTTY:
 * there is no configuration space, BAR or VPD to read.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/conf.h>
#include <sys/fcntl.h>
#include <sys/kernel.h>
#include <sys/pciio.h>
#include <sys/proc.h>
#include <sys/sysctl.h>

#include <dev/pci/pcireg.h>

#include <wasm/dev/kwgpu/kwgpu_pci.h>

/* The address (0000:00:01.0), ids and class QEMU's virtio-gpu-pci has. */
#define	KWPCI_SLOT		1
#define	KWPCI_VENDOR		0x1af4		/* Red Hat (virtio) */
#define	KWPCI_DEVICE		0x1050		/* virtio 1.0 GPU */
#define	KWPCI_SUBDEVICE		0x1100		/* QEMU */
#define	KWPCI_REVID		0x01		/* virtio 1.0 */

/* pci(4) counts the devices it added; there is one. */
#define	KWPCI_GENERATION	1
/*
 * pci(4) bounds the patterns by its number of devices; with one device
 * that would refuse every pattern (libdrm sends one).  A few patterns
 * are plenty for one device.
 */
#define	KWPCI_MAXPATTERNS	16

/* The ioctl structures are arm64's, which user space passes. */
CTASSERT(sizeof(struct pci_conf_io) == 48);
CTASSERT(offsetof(struct pci_conf_io, matches) == 24);
CTASSERT(offsetof(struct pci_conf_io, offset) == 32);
CTASSERT(sizeof(struct pci_conf) == 128);
CTASSERT(offsetof(struct pci_conf, pd_unit) == 40);
CTASSERT(offsetof(struct pci_conf, pc_reported_len) == 56);
CTASSERT(offsetof(struct pci_conf, pc_secbus) == 64);
CTASSERT(sizeof(struct pci_match_conf) == 56);
CTASSERT(offsetof(struct pci_match_conf, pd_unit) == 32);
CTASSERT(offsetof(struct pci_match_conf, flags) == 48);

static d_open_t		kwpci_open;
static d_ioctl_t	kwpci_ioctl;

static struct cdevsw kwpci_cdevsw = {
	.d_version =	D_VERSION,
	.d_open =	kwpci_open,
	.d_ioctl =	kwpci_ioctl,
	.d_name =	"pci",
};

/* The one device and its bus id, filled at attach and read-only after. */
static struct pci_conf kwpci_conf;
static char kwpci_busid[sizeof("pci:0000:00:00.0")];

static int
kwpci_open(struct cdev *dev, int oflags, int devtype, struct thread *td)
{
	/* As pci(4): writing needs securelevel 0 or less. */
	if ((oflags & FWRITE) != 0)
		return (securelevel_gt(td->td_ucred, 0));
	return (0);
}

/* pci(4)'s pci_conf_match_native() for one pattern: true on a match. */
static bool
kwpci_match(const struct pci_match_conf *m, const struct pci_conf *pc)
{
	if (m->flags == PCI_GETCONF_NO_MATCH)
		return (false);
	if ((m->flags & PCI_GETCONF_MATCH_DOMAIN) != 0 &&
	    m->pc_sel.pc_domain != pc->pc_sel.pc_domain)
		return (false);
	if ((m->flags & PCI_GETCONF_MATCH_BUS) != 0 &&
	    m->pc_sel.pc_bus != pc->pc_sel.pc_bus)
		return (false);
	if ((m->flags & PCI_GETCONF_MATCH_DEV) != 0 &&
	    m->pc_sel.pc_dev != pc->pc_sel.pc_dev)
		return (false);
	if ((m->flags & PCI_GETCONF_MATCH_FUNC) != 0 &&
	    m->pc_sel.pc_func != pc->pc_sel.pc_func)
		return (false);
	if ((m->flags & PCI_GETCONF_MATCH_VENDOR) != 0 &&
	    m->pc_vendor != pc->pc_vendor)
		return (false);
	if ((m->flags & PCI_GETCONF_MATCH_DEVICE) != 0 &&
	    m->pc_device != pc->pc_device)
		return (false);
	if ((m->flags & PCI_GETCONF_MATCH_CLASS) != 0 &&
	    m->pc_class != pc->pc_class)
		return (false);
	if ((m->flags & PCI_GETCONF_MATCH_UNIT) != 0 &&
	    m->pd_unit != pc->pd_unit)
		return (false);
	if ((m->flags & PCI_GETCONF_MATCH_NAME) != 0 &&
	    strncmp(m->pd_name, pc->pd_name, sizeof(pc->pd_name)) != 0)
		return (false);
	return (true);
}

/*
 * PCIOCGETCONF over a list of one device, as pci(4)'s: cio is the
 * caller's structure, copied in and (on success) out by ioctl(2); the
 * patterns are read and the match written through its user pointers.
 * The patterns are read one at a time up to the first that matches, so a
 * bad pointer past it goes unnoticed (pci(4) reads them all first).
 */
static int
kwpci_getconf(struct pci_conf_io *cio)
{
	struct pci_match_conf pat;
	uint32_t i;
	bool match;
	int error;

	cio->num_matches = 0;
	if (cio->offset != 0 && cio->generation != KWPCI_GENERATION) {
		cio->status = PCI_GETCONF_LIST_CHANGED;
		return (0);
	}
	if (cio->offset >= 1) {
		cio->status = PCI_GETCONF_LAST_DEVICE;
		return (0);
	}
	if (cio->num_patterns > KWPCI_MAXPATTERNS ||
	    cio->pat_buf_len != cio->num_patterns * sizeof(pat)) {
		cio->status = PCI_GETCONF_ERROR;
		return (EINVAL);
	}
	match = cio->num_patterns == 0;
	for (i = 0; i < cio->num_patterns && !match; i++) {
		if (copyin(&cio->patterns[i], &pat, sizeof(pat)) != 0)
			return (EINVAL);	/* as pci(4) */
		match = kwpci_match(&pat, &kwpci_conf);
	}
	cio->generation = KWPCI_GENERATION;
	if (match) {
		if (cio->match_buf_len < sizeof(kwpci_conf)) {
			/* No room: the device is still to be read. */
			cio->offset = 0;
			cio->status = PCI_GETCONF_MORE_DEVS;
			return (0);
		}
		error = copyout(&kwpci_conf, cio->matches, sizeof(kwpci_conf));
		if (error != 0)
			return (error);
		cio->num_matches = 1;
	}
	cio->offset = 1;
	cio->status = PCI_GETCONF_LAST_DEVICE;
	return (0);
}

static int
kwpci_ioctl(struct cdev *dev, u_long cmd, caddr_t data, int fflag,
    struct thread *td)
{
	switch (cmd) {
	case PCIOCGETCONF:
		return (kwpci_getconf((struct pci_conf_io *)data));
	default:
		return (ENOTTY);
	}
}

/*
 * Give dev (kwgpu0, whose render node is drm/KWGPU_RENDER_MINOR) the
 * identity: hw.dri.N.busid and /dev/pci listing it.  Called once, before
 * the node exists, so that libdrm never sees the node without it.
 */
void
kwgpu_pci_attach(device_t dev)
{
	struct sysctl_ctx_list *ctx;
	struct sysctl_oid *dri, *node;
	struct make_dev_args args;
	struct cdev *cdev;
	char name[16];
	int error;

	kwpci_conf.pc_sel.pc_domain = 0;
	kwpci_conf.pc_sel.pc_bus = 0;
	kwpci_conf.pc_sel.pc_dev = KWPCI_SLOT;
	kwpci_conf.pc_sel.pc_func = 0;
	kwpci_conf.pc_hdr = PCIM_HDRTYPE_NORMAL;
	kwpci_conf.pc_subvendor = KWPCI_VENDOR;
	kwpci_conf.pc_subdevice = KWPCI_SUBDEVICE;
	kwpci_conf.pc_vendor = KWPCI_VENDOR;
	kwpci_conf.pc_device = KWPCI_DEVICE;
	kwpci_conf.pc_class = PCIC_DISPLAY;
	kwpci_conf.pc_subclass = PCIS_DISPLAY_OTHER;
	kwpci_conf.pc_progif = 0;
	kwpci_conf.pc_revid = KWPCI_REVID;
	strlcpy(kwpci_conf.pd_name, device_get_name(dev),
	    sizeof(kwpci_conf.pd_name));
	kwpci_conf.pd_unit = device_get_unit(dev);
	kwpci_conf.pc_reported_len = offsetof(struct pci_conf, pc_spare);
	snprintf(kwpci_busid, sizeof(kwpci_busid), "pci:%04x:%02x:%02x.%u",
	    kwpci_conf.pc_sel.pc_domain, kwpci_conf.pc_sel.pc_bus,
	    kwpci_conf.pc_sel.pc_dev, kwpci_conf.pc_sel.pc_func);

	ctx = device_get_sysctl_ctx(dev);
	dri = SYSCTL_ADD_NODE(ctx, SYSCTL_STATIC_CHILDREN(_hw), OID_AUTO,
	    "dri", CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, "DRI devices");
	snprintf(name, sizeof(name), "%d",
	    KWGPU_RENDER_MINOR - KWGPU_RENDER_BASE);
	node = SYSCTL_ADD_NODE(ctx, SYSCTL_CHILDREN(dri), OID_AUTO, name,
	    CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, "The render node");
	SYSCTL_ADD_CONST_STRING(ctx, SYSCTL_CHILDREN(node), OID_AUTO, "busid",
	    CTLFLAG_RD | CTLFLAG_MPSAFE, kwpci_busid, "Bus address");

	make_dev_args_init(&args);
	args.mda_devsw = &kwpci_cdevsw;
	args.mda_uid = UID_ROOT;
	args.mda_gid = GID_WHEEL;
	args.mda_mode = 0644;
	if ((error = make_dev_s(&args, &cdev, "pci")) != 0)
		device_printf(dev, "cannot create /dev/pci: %d\n", error);
}
