/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * kwnet: an Ethernet interface whose frames are exchanged with the unkernel
 * host (js/core/net.ts: a user-mode TCP/IP stack with DHCP and DNS, whose
 * flows leave through host sockets or Wisp).
 *
 * The protocol is that of unkernel's Linux driver (drivers/net/kwnet.c).
 * A frame is handed to the host with wasm_driver_net_send(), which copies
 * it before returning. The host queues received frames and raises
 * WASM_IRQ_NET; wasm_driver_net_rx_len() gives the length of the next one
 * and wasm_driver_net_recv() copies it out and dequeues it. The interrupt
 * handler only schedules a task, which drains the queue into if_input().
 *
 * The host terminates the link itself, so it neither checks nor needs
 * checksums: the interface claims checksum offload in both directions.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/epoch.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mbuf.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/taskqueue.h>

#include <net/bpf.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_var.h>
#include <net/if_types.h>

#include <machine/wasm.h>

#define	__unkernel_import(name)						\
	__attribute__((import_module("unkernel"), import_name(#name)))

/* < 0 when the host has no network; otherwise fills in the MAC address. */
long	wasm_driver_net_init(uint8_t *mac)
	    __unkernel_import(wasm_driver_net_init);
/* Hands one frame to the host, which copies it before returning. */
long	wasm_driver_net_send(const void *buf, size_t len)
	    __unkernel_import(wasm_driver_net_send);
/* The length of the next received frame, 0 if none. */
long	wasm_driver_net_rx_len(void)
	    __unkernel_import(wasm_driver_net_rx_len);
/* Copies the next frame into buf (at most max bytes) and dequeues it. */
long	wasm_driver_net_recv(void *buf, size_t max)
	    __unkernel_import(wasm_driver_net_recv);

/* The largest frame: an MTU of ETHERMTU_JUMBO with a VLAN header. */
#define	KWNET_MAXFRAME	(ETHERMTU_JUMBO + ETHER_HDR_LEN + ETHER_VLAN_ENCAP_LEN)
CTASSERT(KWNET_MAXFRAME <= MJUM9BYTES);

#define	KWNET_CSUM	(CSUM_IP | CSUM_TCP | CSUM_UDP)
#define	KWNET_CSUM6	(CSUM_TCP_IPV6 | CSUM_UDP_IPV6)

struct kwnet_softc {
	device_t		dev;
	if_t			ifp;
	struct mtx		tx_mtx;		/* the bounce buffer */
	char			*bounce;	/* linearises chained frames */
	struct taskqueue	*tq;
	struct task		rx_task;
	uint8_t			mac[ETHER_ADDR_LEN];
};

static bool kwnet_attached;			/* the host has one network */

/* An mbuf for a received frame of len bytes, or NULL. */
static struct mbuf *
kwnet_rx_mbuf(long len)
{
	if (len <= MJUMPAGESIZE)
		return (m_get2(len, M_NOWAIT, MT_DATA, M_PKTHDR));
	return (m_getjcl(M_NOWAIT, MT_DATA, M_PKTHDR, MJUM9BYTES));
}

static void
kwnet_rx(void *arg, int pending __unused)
{
	struct epoch_tracker et;
	struct kwnet_softc *sc;
	struct mbuf *m;
	if_t ifp;
	long len;

	sc = arg;
	ifp = sc->ifp;
	NET_EPOCH_ENTER(et);
	while ((len = wasm_driver_net_rx_len()) > 0) {
		m = NULL;
		if (len <= KWNET_MAXFRAME && len >= ETHER_HDR_LEN &&
		    (if_getdrvflags(ifp) & IFF_DRV_RUNNING) != 0)
			m = kwnet_rx_mbuf(len);
		if (m == NULL) {
			wasm_driver_net_recv(NULL, 0);	/* drop it */
			if_inc_counter(ifp, IFCOUNTER_IQDROPS, 1);
			continue;
		}
		/* A frame of another length would leave stale bytes. */
		if (wasm_driver_net_recv(mtod(m, void *), len) != len) {
			m_freem(m);
			if_inc_counter(ifp, IFCOUNTER_IERRORS, 1);
			continue;
		}
		m->m_len = m->m_pkthdr.len = len;
		m->m_pkthdr.rcvif = ifp;
		if ((if_getcapenable(ifp) & IFCAP_RXCSUM) != 0) {
			m->m_pkthdr.csum_flags = CSUM_IP_CHECKED |
			    CSUM_IP_VALID | CSUM_DATA_VALID | CSUM_PSEUDO_HDR;
			m->m_pkthdr.csum_data = 0xffff;
		}
		if_inc_counter(ifp, IFCOUNTER_IPACKETS, 1);
		if_input(ifp, m);
	}
	NET_EPOCH_EXIT(et);
}

/* WASM_IRQ_NET: a filter, so leave the work to the task. */
static void
kwnet_intr(void *arg)
{
	struct kwnet_softc *sc;

	sc = arg;
	taskqueue_enqueue(sc->tq, &sc->rx_task);
}

static uint64_t
kwnet_hwassist(if_t ifp)
{
	uint64_t assist;

	assist = 0;
	if ((if_getcapenable(ifp) & IFCAP_TXCSUM) != 0)
		assist |= KWNET_CSUM;
	if ((if_getcapenable(ifp) & IFCAP_TXCSUM_IPV6) != 0)
		assist |= KWNET_CSUM6;
	return (assist);
}

static int
kwnet_transmit(if_t ifp, struct mbuf *m)
{
	struct kwnet_softc *sc;
	int len;

	sc = if_getsoftc(ifp);
	len = m->m_pkthdr.len;
	if ((if_getdrvflags(ifp) & IFF_DRV_RUNNING) == 0 ||
	    len > KWNET_MAXFRAME) {
		if_inc_counter(ifp, IFCOUNTER_OERRORS, 1);
		m_freem(m);
		return (ENOBUFS);
	}
	BPF_MTAP(ifp, m);
	if (m->m_next == NULL)
		wasm_driver_net_send(mtod(m, void *), len);
	else {
		mtx_lock(&sc->tx_mtx);
		m_copydata(m, 0, len, sc->bounce);
		wasm_driver_net_send(sc->bounce, len);
		mtx_unlock(&sc->tx_mtx);
	}
	if_inc_counter(ifp, IFCOUNTER_OPACKETS, 1);
	if_inc_counter(ifp, IFCOUNTER_OBYTES, len);
	m_freem(m);
	return (0);
}

static void
kwnet_qflush(if_t ifp __unused)
{
}

static void
kwnet_init(void *arg)
{
	struct kwnet_softc *sc;

	sc = arg;
	if_setdrvflagbits(sc->ifp, IFF_DRV_RUNNING, 0);
	/* Frames may have queued while the interface was down. */
	taskqueue_enqueue(sc->tq, &sc->rx_task);
}

static int
kwnet_ioctl(if_t ifp, u_long cmd, caddr_t data)
{
	struct ifreq *ifr;
	int mask;

	ifr = (struct ifreq *)data;
	switch (cmd) {
	case SIOCSIFFLAGS:
		if ((if_getflags(ifp) & IFF_UP) != 0) {
			if ((if_getdrvflags(ifp) & IFF_DRV_RUNNING) == 0)
				kwnet_init(if_getsoftc(ifp));
		} else
			if_setdrvflagbits(ifp, 0, IFF_DRV_RUNNING);
		return (0);
	case SIOCADDMULTI:
	case SIOCDELMULTI:
		return (0);		/* the host delivers every frame */
	case SIOCSIFMTU:
		if (ifr->ifr_mtu < ETHERMIN || ifr->ifr_mtu >
		    ((if_getcapenable(ifp) & IFCAP_JUMBO_MTU) != 0 ?
		    ETHERMTU_JUMBO : ETHERMTU))
			return (EINVAL);
		if_setmtu(ifp, ifr->ifr_mtu);
		return (0);
	case SIOCSIFCAP:
		mask = (ifr->ifr_reqcap ^ if_getcapenable(ifp)) &
		    if_getcapabilities(ifp);
		if_togglecapenable(ifp, mask);
		if_sethwassist(ifp, kwnet_hwassist(ifp));
		return (0);
	default:
		return (ether_ioctl(ifp, cmd, data));
	}
}

static void
kwnet_identify(driver_t *driver __unused, device_t parent)
{
	if (device_find_child(parent, "kwnet", 0) == NULL)
		BUS_ADD_CHILD(parent, 0, "kwnet", 0);
}

static int
kwnet_probe(device_t dev)
{
	device_set_desc(dev, "Host network interface");
	return (BUS_PROBE_DEFAULT);
}

static int
kwnet_attach(device_t dev)
{
	struct kwnet_softc *sc;
	if_t ifp;
	int error;

	sc = device_get_softc(dev);
	sc->dev = dev;
	if (kwnet_attached || wasm_driver_net_init(sc->mac) < 0)
		return (ENXIO);

	mtx_init(&sc->tx_mtx, "kwnet tx", NULL, MTX_DEF);
	sc->bounce = malloc(KWNET_MAXFRAME, M_DEVBUF, M_WAITOK);
	TASK_INIT(&sc->rx_task, 0, kwnet_rx, sc);
	sc->tq = taskqueue_create_fast("kwnet", M_WAITOK,
	    taskqueue_thread_enqueue, &sc->tq);
	taskqueue_start_threads(&sc->tq, 1, PI_NET, "kwnet taskq");

	ifp = sc->ifp = if_alloc(IFT_ETHER);
	if_setsoftc(ifp, sc);
	if_initname(ifp, device_get_name(dev), device_get_unit(dev));
	if_setflags(ifp, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST);
	if_setinitfn(ifp, kwnet_init);
	if_setioctlfn(ifp, kwnet_ioctl);
	if_settransmitfn(ifp, kwnet_transmit);
	if_setqflushfn(ifp, kwnet_qflush);
	if_setcapabilities(ifp, IFCAP_HWCSUM | IFCAP_HWCSUM_IPV6 |
	    IFCAP_VLAN_MTU | IFCAP_JUMBO_MTU | IFCAP_LINKSTATE);
	if_setcapenable(ifp, if_getcapabilities(ifp));
	if_sethwassist(ifp, kwnet_hwassist(ifp));

	/* Nothing is received before ether_ifattach() makes ifp visible. */
	error = wasm_intr_establish(WASM_IRQ_NET, kwnet_intr, sc);
	if (error != 0) {
		device_printf(dev, "no network interrupt\n");
		if_free(ifp);
		taskqueue_free(sc->tq);
		free(sc->bounce, M_DEVBUF);
		mtx_destroy(&sc->tx_mtx);
		return (error);
	}
	kwnet_attached = true;
	ether_ifattach(ifp, sc->mac);
	if_link_state_change(ifp, LINK_STATE_UP);
	return (0);
}

static device_method_t kwnet_methods[] = {
	DEVMETHOD(device_identify,	kwnet_identify),
	DEVMETHOD(device_probe,		kwnet_probe),
	DEVMETHOD(device_attach,	kwnet_attach),
	DEVMETHOD_END
};

static driver_t kwnet_driver = {
	"kwnet",
	kwnet_methods,
	sizeof(struct kwnet_softc)
};

DRIVER_MODULE(kwnet, nexus, kwnet_driver, NULL, NULL);
