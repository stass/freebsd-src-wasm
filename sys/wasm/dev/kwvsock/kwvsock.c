/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * kwvsock: AF_VSOCK stream sockets to the unkernel host (js/core/vsock.ts).
 * The guest is CID 3 and the host CID 2.
 *
 * The socket family and its single transport are this one file. Sockets
 * use ordinary socket buffers: what a program writes is appended to
 * so_snd and leaves as packets while the host's credit allows; what the
 * host sends is appended to so_rcv, and reading it returns credit.
 *
 * The wire is virtio-vsock's, without virtio: packets with a 44-byte
 * little-endian header cross through the wasm_driver_vsock_* imports, as
 * in unkernel's Linux driver (net/vmw_vsock/kwvsock.c). The host copies a
 * packet during wasm_driver_vsock_send(), or refuses it for now (-EAGAIN,
 * Linux's 11): the packet then waits first in a queue, with every packet
 * sent after it, until the next interrupt. The host queues packets for
 * the guest and raises WASM_IRQ_VSOCK; a task takes them. No import
 * sleeps.
 *
 * Flow control is virtio-vsock's credit: each side advertises its receive
 * buffer (buf_alloc) and how much of it its reader has consumed (fwd_cnt)
 * in every packet, and a sender keeps at most buf_alloc - (tx_cnt -
 * fwd_cnt) bytes in flight. A host that sends beyond the credit given,
 * or breaks the protocol otherwise, has the connection reset.
 *
 * Locking: kwvsock_mtx covers every pcb, the lists and the transmit
 * queue; it is taken before socket and socket buffer locks. A pcb that
 * has a connection (connecting, connected or closing) holds a reference
 * on its socket, so that the socket and the data in so_snd outlive
 * close(2) until the host has the data and the connection ends. The
 * reference is dropped by kwvsock_unlock(), after kwvsock_mtx is
 * released, since dropping the last one detaches the socket, which takes
 * the lock again. Wakeups and socket upcalls run with kwvsock_mtx held,
 * so an upcall must not send or receive on a vsock socket.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/callout.h>
#include <sys/domain.h>
#include <sys/endian.h>
#include <sys/eventhandler.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mbuf.h>
#include <sys/mutex.h>
#include <sys/priv.h>
#include <sys/protosw.h>
#include <sys/queue.h>
#include <sys/socket.h>
#include <sys/socketvar.h>
#include <sys/sysctl.h>
#include <sys/taskqueue.h>
#include <sys/vm_sockets.h>

#include <machine/wasm.h>

#define	__unkernel_import(name)						\
	__attribute__((import_module("unkernel"), import_name(#name)))

/* < 0: the host has no vsock device. rx_max: the largest packet taken. */
int	wasm_driver_vsock_init(uint32_t guest_cid, uint32_t rx_max)
	    __unkernel_import(wasm_driver_vsock_init);
/* Copies a packet (header and len bytes of data); 0, or -EAGAIN: not now. */
int	wasm_driver_vsock_send(const void *hdr, const void *data, uint32_t len)
	    __unkernel_import(wasm_driver_vsock_send);
/* The length of the next packet for the guest, header included; 0 if none. */
int	wasm_driver_vsock_rx_len(void)
	    __unkernel_import(wasm_driver_vsock_rx_len);
/* Dequeues the next packet, copying at most max bytes to buf (NULL: drop). */
int	wasm_driver_vsock_recv(void *buf, uint32_t max)
	    __unkernel_import(wasm_driver_vsock_recv);
/* After a restore: > 0 if the new host took the connection over. */
int	wasm_driver_vsock_keep(uint32_t guest_port, uint32_t host_port)
	    __unkernel_import(wasm_driver_vsock_keep);

#define	KWVSOCK_HOST_CID	VMADDR_CID_HOST
#define	KWVSOCK_GUEST_CID	3
#define	KWVSOCK_EAGAIN		11	/* the host's (Linux's) EAGAIN */

/* The packet header, struct virtio_vsock_hdr. */
struct kwvsock_hdr {
	uint64_t	src_cid;
	uint64_t	dst_cid;
	uint32_t	src_port;
	uint32_t	dst_port;
	uint32_t	len;		/* of the data after the header */
	uint16_t	type;
	uint16_t	op;
	uint32_t	flags;
	uint32_t	buf_alloc;
	uint32_t	fwd_cnt;
} __packed;
CTASSERT(sizeof(struct kwvsock_hdr) == 44);
CTASSERT(sizeof(struct sockaddr_vm) == sizeof(struct sockaddr));

#define	KWVSOCK_TYPE_STREAM		1
#define	KWVSOCK_OP_REQUEST		1
#define	KWVSOCK_OP_RESPONSE		2
#define	KWVSOCK_OP_RST			3
#define	KWVSOCK_OP_SHUTDOWN		4
#define	KWVSOCK_OP_RW			5
#define	KWVSOCK_OP_CREDIT_UPDATE	6
#define	KWVSOCK_OP_CREDIT_REQUEST	7
/* SHUTDOWN flags: the sender receives no more, sends no more. */
#define	KWVSOCK_SHUT_RCV		1
#define	KWVSOCK_SHUT_SEND		2
#define	KWVSOCK_SHUT_BOTH		(KWVSOCK_SHUT_RCV | KWVSOCK_SHUT_SEND)

/* Data per packet, both ways. */
#define	KWVSOCK_PAYLOAD_MAX	(64 * 1024)
#define	KWVSOCK_RX_MAX		\
	(sizeof(struct kwvsock_hdr) + KWVSOCK_PAYLOAD_MAX)
/* Socket buffers; the receive buffer is the credit given to the host. */
#define	KWVSOCK_SNDBUF		(256 * 1024)
#define	KWVSOCK_RCVBUF		(256 * 1024)
/* Packets waiting for the host to take them again. */
#define	KWVSOCK_TXQ_MAX		256
/* Ports for bind() to VMADDR_PORT_ANY and an unbound connect(). */
#define	KWVSOCK_EPHEMERAL_FIRST	49152u
/* Ports below this need privilege. */
#define	KWVSOCK_RESERVED_PORTS	1024u
/* No answer to a REQUEST; no progress of a closed connection. */
#define	KWVSOCK_CONNECT_TIMEOUT	(10 * hz)
#define	KWVSOCK_CLOSE_TIMEOUT	(8 * hz)

enum kwvsock_state {
	KWVSOCK_NEW,		/* no port */
	KWVSOCK_BOUND,		/* a port; on kwvsock_pcbs */
	KWVSOCK_LISTEN,		/* listening; on kwvsock_pcbs */
	KWVSOCK_CONNECTING,	/* REQUEST sent; on kwvsock_pcbs, so held */
	KWVSOCK_CONNECTED,	/* on kwvsock_pcbs, so held */
	KWVSOCK_CLOSING,	/* closed; on kwvsock_pcbs, so held */
	KWVSOCK_DEAD,		/* ended; on kwvsock_dead until released */
	KWVSOCK_CLOSED,		/* ended */
};

struct kwvsock_pcb {
	struct socket		*so;
	LIST_ENTRY(kwvsock_pcb)	link;		/* on kwvsock_pcbs or _dead */
	struct callout		timer;		/* connect or close timeout */
	enum kwvsock_state	state;
	bool			owns_port;	/* bound, not accepted */
	bool			credit_asked;	/* CREDIT_REQUEST sent */
	uint32_t		lcid;		/* 3 or VMADDR_CID_ANY */
	uint32_t		lport;
	uint32_t		rport;		/* the host's port */
	uint32_t		shut_want;	/* SHUTDOWN flags owed */
	uint32_t		shut_sent;	/* SHUTDOWN flags sent */
	uint32_t		peer_shut;	/* SHUTDOWN flags received */
	/* Receiving: the credit given. */
	uint32_t		buf_alloc;
	uint32_t		rx_cnt;		/* bytes received */
	uint32_t		fwd_sent;	/* fwd_cnt last sent */
	/* Sending: the host's credit. */
	uint32_t		peer_buf_alloc;
	uint32_t		peer_fwd_cnt;
	uint32_t		tx_cnt;		/* bytes sent */
};

/* A packet the host refused, waiting to be sent again. */
struct kwvsock_txpkt {
	STAILQ_ENTRY(kwvsock_txpkt) link;
	struct kwvsock_hdr	hdr;
	uint32_t		len;
	char			data[];
};

static MALLOC_DEFINE(M_KWVSOCK, "kwvsock", "AF_VSOCK sockets");

static struct mtx kwvsock_mtx;
MTX_SYSINIT(kwvsock, &kwvsock_mtx, "kwvsock", MTX_DEF);
static LIST_HEAD(, kwvsock_pcb) kwvsock_pcbs =
    LIST_HEAD_INITIALIZER(kwvsock_pcbs);
static LIST_HEAD(, kwvsock_pcb) kwvsock_dead =
    LIST_HEAD_INITIALIZER(kwvsock_dead);
static STAILQ_HEAD(, kwvsock_txpkt) kwvsock_txq =
    STAILQ_HEAD_INITIALIZER(kwvsock_txq);
static u_int kwvsock_txq_len;
static bool kwvsock_refused;		/* since the last pump of all */
static uint32_t kwvsock_next_port = KWVSOCK_EPHEMERAL_FIRST;
static char *kwvsock_rxbuf;		/* a received packet */
static char *kwvsock_txbuf;		/* data being sent */
static struct taskqueue *kwvsock_tq;
static struct task kwvsock_task;

static SYSCTL_NODE(_net, OID_AUTO, kwvsock, CTLFLAG_RD | CTLFLAG_MPSAFE, 0,
    "AF_VSOCK to the unkernel host");
static u_int kwvsock_rx_dropped;
SYSCTL_UINT(_net_kwvsock, OID_AUTO, rx_dropped, CTLFLAG_RD,
    &kwvsock_rx_dropped, 0, "Malformed packets from the host dropped");
static u_int kwvsock_tx_dropped;
SYSCTL_UINT(_net_kwvsock, OID_AUTO, tx_dropped, CTLFLAG_RD,
    &kwvsock_tx_dropped, 0, "Packets to the host dropped (queue full)");
static u_int kwvsock_violations;
SYSCTL_UINT(_net_kwvsock, OID_AUTO, violations, CTLFLAG_RD,
    &kwvsock_violations, 0, "Connections reset for a protocol violation");

static void	kwvsock_timeout(void *arg);

static inline struct kwvsock_pcb *
sotokwvsock(struct socket *so)
{
	return ((struct kwvsock_pcb *)so->so_pcb);
}

/*
 * Release kwvsock_mtx, then the socket references of the connections that
 * ended meanwhile.
 */
static void
kwvsock_unlock(void)
{
	struct kwvsock_pcb *pcb;
	struct socket *so;

	mtx_assert(&kwvsock_mtx, MA_OWNED);
	while ((pcb = LIST_FIRST(&kwvsock_dead)) != NULL) {
		LIST_REMOVE(pcb, link);
		pcb->state = KWVSOCK_CLOSED;
		so = pcb->so;
		mtx_unlock(&kwvsock_mtx);
		sorele(so);		/* the last one frees pcb */
		mtx_lock(&kwvsock_mtx);
	}
	mtx_unlock(&kwvsock_mtx);
}

static bool
kwvsock_has_conn(const struct kwvsock_pcb *pcb)
{
	return (pcb->state == KWVSOCK_CONNECTING ||
	    pcb->state == KWVSOCK_CONNECTED || pcb->state == KWVSOCK_CLOSING);
}

/* The connection from guest port lport to host port rport. */
static struct kwvsock_pcb *
kwvsock_lookup(uint32_t lport, uint32_t rport)
{
	struct kwvsock_pcb *pcb;

	LIST_FOREACH(pcb, &kwvsock_pcbs, link)
		if (kwvsock_has_conn(pcb) && pcb->lport == lport &&
		    pcb->rport == rport)
			return (pcb);
	return (NULL);
}

static struct kwvsock_pcb *
kwvsock_lookup_listen(uint32_t lport)
{
	struct kwvsock_pcb *pcb;

	LIST_FOREACH(pcb, &kwvsock_pcbs, link)
		if (pcb->state == KWVSOCK_LISTEN && pcb->lport == lport)
			return (pcb);
	return (NULL);
}

/*
 * Is port taken? Accepted connections share their listener's port without
 * owning it, so a server can bind it again while they last; a picked port
 * avoids them too.
 */
static bool
kwvsock_port_used(uint32_t port, bool owners_only)
{
	struct kwvsock_pcb *pcb;

	LIST_FOREACH(pcb, &kwvsock_pcbs, link)
		if (pcb->lport == port && (pcb->owns_port || !owners_only))
			return (true);
	return (false);
}

/* Give pcb (KWVSOCK_NEW) port, or a free one for VMADDR_PORT_ANY. */
static int
kwvsock_bind_port(struct kwvsock_pcb *pcb, uint32_t port)
{
	uint32_t tries;

	mtx_assert(&kwvsock_mtx, MA_OWNED);
	if (port == VMADDR_PORT_ANY) {
		for (tries = 0;; tries++) {
			if (tries == VMADDR_PORT_ANY - KWVSOCK_EPHEMERAL_FIRST)
				return (EADDRNOTAVAIL);
			port = kwvsock_next_port++;
			if (kwvsock_next_port == VMADDR_PORT_ANY)
				kwvsock_next_port = KWVSOCK_EPHEMERAL_FIRST;
			if (!kwvsock_port_used(port, false))
				break;
		}
	} else if (kwvsock_port_used(port, true))
		return (EADDRINUSE);
	pcb->lport = port;
	pcb->owns_port = true;
	pcb->state = KWVSOCK_BOUND;
	LIST_INSERT_HEAD(&kwvsock_pcbs, pcb, link);
	return (0);
}

/*
 * Transmit.
 */

/* Send a packet, or queue it behind those the host refused. */
static int
kwvsock_xmit(const struct kwvsock_hdr *hdr, const void *data, uint32_t len)
{
	struct kwvsock_txpkt *p;

	mtx_assert(&kwvsock_mtx, MA_OWNED);
	if (STAILQ_EMPTY(&kwvsock_txq) &&
	    wasm_driver_vsock_send(hdr, data, len) != -KWVSOCK_EAGAIN)
		return (0);
	kwvsock_refused = true;
	p = NULL;
	if (kwvsock_txq_len < KWVSOCK_TXQ_MAX)
		p = malloc(sizeof(*p) + len, M_KWVSOCK, M_NOWAIT);
	if (p == NULL) {
		kwvsock_tx_dropped++;
		return (ENOBUFS);
	}
	p->hdr = *hdr;
	p->len = len;
	if (len != 0)
		memcpy(p->data, data, len);
	STAILQ_INSERT_TAIL(&kwvsock_txq, p, link);
	kwvsock_txq_len++;
	return (0);
}

/* Send the queued packets the host takes now. */
static void
kwvsock_flush(void)
{
	struct kwvsock_txpkt *p;

	mtx_assert(&kwvsock_mtx, MA_OWNED);
	while ((p = STAILQ_FIRST(&kwvsock_txq)) != NULL) {
		if (wasm_driver_vsock_send(&p->hdr, p->data, p->len) ==
		    -KWVSOCK_EAGAIN)
			return;
		STAILQ_REMOVE_HEAD(&kwvsock_txq, link);
		kwvsock_txq_len--;
		free(p, M_KWVSOCK);
	}
}

static void
kwvsock_hdr_init(struct kwvsock_hdr *hdr, uint32_t lport, uint32_t rport,
    uint16_t op, uint32_t flags, uint32_t len, uint32_t buf_alloc,
    uint32_t fwd_cnt)
{
	*hdr = (struct kwvsock_hdr){
		.src_cid = htole64(KWVSOCK_GUEST_CID),
		.dst_cid = htole64(KWVSOCK_HOST_CID),
		.src_port = htole32(lport),
		.dst_port = htole32(rport),
		.len = htole32(len),
		.type = htole16(KWVSOCK_TYPE_STREAM),
		.op = htole16(op),
		.flags = htole32(flags),
		.buf_alloc = htole32(buf_alloc),
		.fwd_cnt = htole32(fwd_cnt),
	};
}

/* What the reader of a connection has consumed: received less unread. */
static uint32_t
kwvsock_fwd_cnt(struct kwvsock_pcb *pcb)
{
	struct socket *so;
	uint32_t unread;

	so = pcb->so;
	SOCK_RECVBUF_LOCK(so);
	unread = sbavail(&so->so_rcv);
	SOCK_RECVBUF_UNLOCK(so);
	return (pcb->rx_cnt - unread);
}

/* Send a packet on pcb's connection, with our credit. */
static int
kwvsock_send_op(struct kwvsock_pcb *pcb, uint16_t op, uint32_t flags,
    const void *data, uint32_t len)
{
	struct kwvsock_hdr hdr;
	uint32_t fwd_cnt;
	int error;

	fwd_cnt = kwvsock_fwd_cnt(pcb);
	kwvsock_hdr_init(&hdr, pcb->lport, pcb->rport, op, flags, len,
	    pcb->buf_alloc, fwd_cnt);
	error = kwvsock_xmit(&hdr, data, len);
	if (error == 0)
		pcb->fwd_sent = fwd_cnt;
	return (error);
}

/* RST in answer to a packet for no connection: no credit to tell. */
static void
kwvsock_send_rst(uint32_t lport, uint32_t rport)
{
	struct kwvsock_hdr hdr;

	kwvsock_hdr_init(&hdr, lport, rport, KWVSOCK_OP_RST, 0, 0, 0, 0);
	(void)kwvsock_xmit(&hdr, NULL, 0);
}

/* The host's credit: bytes it takes now. */
static uint32_t
kwvsock_credit(const struct kwvsock_pcb *pcb)
{
	uint32_t inflight;

	inflight = pcb->tx_cnt - pcb->peer_fwd_cnt;
	if (inflight >= pcb->peer_buf_alloc)
		return (0);
	return (pcb->peer_buf_alloc - inflight);
}

/*
 * Send what so_snd holds and the host's credit allows, then the SHUTDOWN
 * owed. Nothing new leaves while refused packets wait: kwvsock_task()
 * pumps every connection once they are out.
 */
static void
kwvsock_pump(struct kwvsock_pcb *pcb)
{
	struct socket *so;
	uint32_t n, unsent, want;
	bool progress;

	mtx_assert(&kwvsock_mtx, MA_OWNED);
	if (pcb->state != KWVSOCK_CONNECTED && pcb->state != KWVSOCK_CLOSING)
		return;
	so = pcb->so;
	progress = false;
	while (STAILQ_EMPTY(&kwvsock_txq) &&
	    (pcb->peer_shut & KWVSOCK_SHUT_RCV) == 0) {
		SOCK_SENDBUF_LOCK(so);
		n = min(sbavail(&so->so_snd), KWVSOCK_PAYLOAD_MAX);
		n = min(n, kwvsock_credit(pcb));
		if (n == 0) {
			unsent = sbavail(&so->so_snd);
			SOCK_SENDBUF_UNLOCK(so);
			/* Stalled: ask once; any packet may bring credit. */
			if (unsent != 0 && !pcb->credit_asked &&
			    kwvsock_send_op(pcb, KWVSOCK_OP_CREDIT_REQUEST, 0,
			    NULL, 0) == 0)
				pcb->credit_asked = true;
			break;
		}
		m_copydata(so->so_snd.sb_mb, 0, n, kwvsock_txbuf);
		SOCK_SENDBUF_UNLOCK(so);
		/*
		 * Data leaves so_snd only under kwvsock_mtx; writers append.
		 * So the first n bytes stay as copied.
		 */
		if (kwvsock_send_op(pcb, KWVSOCK_OP_RW, 0, kwvsock_txbuf,
		    n) != 0)
			return;
		pcb->tx_cnt += n;
		progress = true;
		SOCK_SENDBUF_LOCK(so);
		sbdrop_locked(&so->so_snd, n);
		sowwakeup_locked(so);
	}
	if (!STAILQ_EMPTY(&kwvsock_txq))
		return;
	/* A SHUTDOWN of the sending side follows the data. */
	want = pcb->shut_want & ~pcb->shut_sent;
	if ((want & KWVSOCK_SHUT_SEND) != 0 &&
	    (pcb->peer_shut & KWVSOCK_SHUT_RCV) == 0) {
		SOCK_SENDBUF_LOCK(so);
		if (sbavail(&so->so_snd) != 0)
			want &= ~KWVSOCK_SHUT_SEND;
		SOCK_SENDBUF_UNLOCK(so);
	}
	if (want != 0 && kwvsock_send_op(pcb, KWVSOCK_OP_SHUTDOWN,
	    pcb->shut_sent | want, NULL, 0) == 0) {
		pcb->shut_sent |= want;
		progress = true;
	}
	if (progress && pcb->state == KWVSOCK_CLOSING)
		callout_reset(&pcb->timer, KWVSOCK_CLOSE_TIMEOUT,
		    kwvsock_timeout, pcb);
}

/*
 * Connection state.
 */

/* The connection is over: disconnect the socket, and release it. */
static void
kwvsock_end(struct kwvsock_pcb *pcb, int error)
{
	struct socket *so;

	mtx_assert(&kwvsock_mtx, MA_OWNED);
	KASSERT(kwvsock_has_conn(pcb), ("kwvsock_end: state %d", pcb->state));
	so = pcb->so;
	callout_stop(&pcb->timer);
	LIST_REMOVE(pcb, link);
	pcb->state = KWVSOCK_DEAD;
	LIST_INSERT_HEAD(&kwvsock_dead, pcb, link);
	if (error != 0)
		so->so_error = error;
	soisdisconnected(so);
}

static void
kwvsock_reset(struct kwvsock_pcb *pcb, int error)
{
	(void)kwvsock_send_op(pcb, KWVSOCK_OP_RST, 0, NULL, 0);
	kwvsock_end(pcb, error);
}

/* The host broke the protocol on pcb's connection. */
static void
kwvsock_violation(struct kwvsock_pcb *pcb)
{
	kwvsock_violations++;
	kwvsock_reset(pcb, ECONNRESET);
}

/* The program closed pcb's socket, or disconnected it. */
static void
kwvsock_close_conn(struct kwvsock_pcb *pcb)
{
	struct socket *so;

	mtx_assert(&kwvsock_mtx, MA_OWNED);
	so = pcb->so;
	switch (pcb->state) {
	case KWVSOCK_CONNECTING:
		kwvsock_reset(pcb, ECONNABORTED);
		break;
	case KWVSOCK_CONNECTED:
		if ((so->so_options & SO_LINGER) != 0 && so->so_linger == 0) {
			kwvsock_reset(pcb, 0);
			break;
		}
		/* Send what was written, then SHUTDOWN; wait for RST. */
		pcb->state = KWVSOCK_CLOSING;
		pcb->shut_want = KWVSOCK_SHUT_BOTH;
		soisdisconnecting(so);
		SOCK_RECVBUF_LOCK(so);
		sbflush_locked(&so->so_rcv);
		SOCK_RECVBUF_UNLOCK(so);
		callout_reset(&pcb->timer, KWVSOCK_CLOSE_TIMEOUT,
		    kwvsock_timeout, pcb);
		kwvsock_pump(pcb);
		break;
	default:
		break;
	}
}

/* No RESPONSE to a REQUEST, or no progress of a closed connection. */
static void
kwvsock_timeout(void *arg)
{
	struct kwvsock_pcb *pcb;

	pcb = arg;
	mtx_assert(&kwvsock_mtx, MA_OWNED);
	if (pcb->state == KWVSOCK_CONNECTING)
		kwvsock_reset(pcb, ETIMEDOUT);
	else if (pcb->state == KWVSOCK_CLOSING)
		kwvsock_reset(pcb, 0);
	else
		return;
	/* The task releases the socket. */
	taskqueue_enqueue(kwvsock_tq, &kwvsock_task);
}

/*
 * Receive.
 */

/*
 * Append data to so_rcv: 0, EMSGSIZE beyond the credit given, or ENOBUFS.
 */
static int
kwvsock_rx_data(struct kwvsock_pcb *pcb, const char *data, uint32_t len)
{
	struct socket *so;
	struct mbuf *m, *n;
	uint32_t off;

	so = pcb->so;
	SOCK_RECVBUF_LOCK(so);
	if (sbavail(&so->so_rcv) + len > pcb->buf_alloc) {
		SOCK_RECVBUF_UNLOCK(so);
		return (EMSGSIZE);
	}
	/* Nobody reads (shutdown(2) SHUT_RD, close(2)): consumed at once. */
	if (len == 0 || (so->so_rcv.sb_state & SBS_CANTRCVMORE) != 0) {
		pcb->rx_cnt += len;
		SOCK_RECVBUF_UNLOCK(so);
		return (0);
	}
	m = m_getm2(NULL, len, M_NOWAIT, MT_DATA, 0);
	if (m == NULL) {
		SOCK_RECVBUF_UNLOCK(so);
		return (ENOBUFS);
	}
	for (n = m, off = 0; n != NULL; n = n->m_next) {
		n->m_len = min(M_SIZE(n), len - off);
		memcpy(mtod(n, char *), data + off, n->m_len);
		off += n->m_len;
	}
	sbappendstream_locked(&so->so_rcv, m, 0);
	pcb->rx_cnt += len;
	sorwakeup_locked(so);
	return (0);
}

/* A REQUEST to a listening port: a new socket for accept(2). */
static void
kwvsock_accept_req(struct kwvsock_pcb *lpcb, const struct kwvsock_hdr *hdr)
{
	struct kwvsock_pcb *pcb;
	struct socket *so;

	/*
	 * An accept filter would leave the socket incomplete, and a full
	 * incomplete queue is trimmed with soabort(), which takes
	 * kwvsock_mtx.
	 */
	if (lpcb->so->sol_accept_filter != NULL ||
	    (so = sonewconn(lpcb->so, SS_ISCONNECTED)) == NULL) {
		kwvsock_send_rst(hdr->dst_port, hdr->src_port);
		return;
	}
	pcb = sotokwvsock(so);
	pcb->lcid = KWVSOCK_GUEST_CID;
	pcb->lport = hdr->dst_port;
	pcb->rport = hdr->src_port;
	pcb->peer_buf_alloc = hdr->buf_alloc;
	pcb->peer_fwd_cnt = hdr->fwd_cnt;
	pcb->state = KWVSOCK_CONNECTED;
	soref(so);
	LIST_INSERT_HEAD(&kwvsock_pcbs, pcb, link);
	(void)kwvsock_send_op(pcb, KWVSOCK_OP_RESPONSE, 0, NULL, 0);
}

/* A packet (hdr decoded to host order) on pcb's connection. */
static void
kwvsock_input_conn(struct kwvsock_pcb *pcb, const struct kwvsock_hdr *hdr,
    const char *data)
{
	struct socket *so;
	uint32_t flags;
	int error;

	so = pcb->so;
	if (hdr->buf_alloc != pcb->peer_buf_alloc ||
	    hdr->fwd_cnt != pcb->peer_fwd_cnt)
		pcb->credit_asked = false;
	pcb->peer_buf_alloc = hdr->buf_alloc;
	pcb->peer_fwd_cnt = hdr->fwd_cnt;
	if (pcb->state == KWVSOCK_CONNECTING &&
	    hdr->op != KWVSOCK_OP_RESPONSE && hdr->op != KWVSOCK_OP_RST) {
		kwvsock_violation(pcb);
		return;
	}
	switch (hdr->op) {
	case KWVSOCK_OP_RESPONSE:
		if (pcb->state != KWVSOCK_CONNECTING) {
			kwvsock_violation(pcb);
			return;
		}
		callout_stop(&pcb->timer);
		pcb->state = KWVSOCK_CONNECTED;
		soisconnected(so);
		break;
	case KWVSOCK_OP_RW:
		if ((pcb->peer_shut & KWVSOCK_SHUT_SEND) != 0) {
			kwvsock_violation(pcb);
			return;
		}
		error = kwvsock_rx_data(pcb, data, hdr->len);
		if (error == EMSGSIZE) {
			kwvsock_violation(pcb);
			return;
		}
		if (error != 0) {
			/* The data is lost: the stream cannot go on. */
			kwvsock_reset(pcb, error);
			return;
		}
		break;
	case KWVSOCK_OP_SHUTDOWN:
		flags = hdr->flags & KWVSOCK_SHUT_BOTH & ~pcb->peer_shut;
		pcb->peer_shut |= flags;
		if ((flags & KWVSOCK_SHUT_SEND) != 0)
			socantrcvmore(so);
		if ((flags & KWVSOCK_SHUT_RCV) != 0) {
			SOCK_SENDBUF_LOCK(so);
			sbflush_locked(&so->so_snd);
			socantsendmore_locked(so);
		}
		/* The host is done both ways: answer with RST, as Linux. */
		if (pcb->peer_shut == KWVSOCK_SHUT_BOTH) {
			kwvsock_reset(pcb, 0);
			return;
		}
		break;
	case KWVSOCK_OP_RST:
		/* The answer to our SHUTDOWN, or a reset. */
		if (pcb->state == KWVSOCK_CONNECTING)
			kwvsock_end(pcb, ECONNREFUSED);
		else if (pcb->state == KWVSOCK_CLOSING ||
		    pcb->shut_sent == KWVSOCK_SHUT_BOTH ||
		    ((pcb->shut_sent & KWVSOCK_SHUT_SEND) != 0 &&
		    (pcb->peer_shut & KWVSOCK_SHUT_SEND) != 0))
			kwvsock_end(pcb, 0);
		else
			kwvsock_end(pcb, ECONNRESET);
		return;
	case KWVSOCK_OP_CREDIT_UPDATE:
		break;
	case KWVSOCK_OP_CREDIT_REQUEST:
		(void)kwvsock_send_op(pcb, KWVSOCK_OP_CREDIT_UPDATE, 0, NULL,
		    0);
		break;
	default:
		/* A REQUEST on a connection, or no op at all. */
		kwvsock_violation(pcb);
		return;
	}
	kwvsock_pump(pcb);
}

/* A packet from the host, of len bytes (at least a header). */
static void
kwvsock_input(const char *pkt, uint32_t len)
{
	struct kwvsock_hdr hdr;
	struct kwvsock_pcb *pcb;

	mtx_assert(&kwvsock_mtx, MA_OWNED);
	memcpy(&hdr, pkt, sizeof(hdr));
	hdr.src_cid = le64toh(hdr.src_cid);
	hdr.dst_cid = le64toh(hdr.dst_cid);
	hdr.src_port = le32toh(hdr.src_port);
	hdr.dst_port = le32toh(hdr.dst_port);
	hdr.len = le32toh(hdr.len);
	hdr.type = le16toh(hdr.type);
	hdr.op = le16toh(hdr.op);
	hdr.flags = le32toh(hdr.flags);
	hdr.buf_alloc = le32toh(hdr.buf_alloc);
	hdr.fwd_cnt = le32toh(hdr.fwd_cnt);
	if (hdr.src_cid != KWVSOCK_HOST_CID ||
	    hdr.dst_cid != KWVSOCK_GUEST_CID ||
	    hdr.len != len - sizeof(hdr)) {
		kwvsock_rx_dropped++;
		return;
	}
	if (hdr.type != KWVSOCK_TYPE_STREAM) {
		kwvsock_rx_dropped++;
		if (hdr.op != KWVSOCK_OP_RST)
			kwvsock_send_rst(hdr.dst_port, hdr.src_port);
		return;
	}
	pcb = kwvsock_lookup(hdr.dst_port, hdr.src_port);
	if (pcb != NULL)
		kwvsock_input_conn(pcb, &hdr, pkt + sizeof(hdr));
	else if (hdr.op == KWVSOCK_OP_REQUEST &&
	    (pcb = kwvsock_lookup_listen(hdr.dst_port)) != NULL)
		kwvsock_accept_req(pcb, &hdr);
	else if (hdr.op != KWVSOCK_OP_RST)
		kwvsock_send_rst(hdr.dst_port, hdr.src_port);
}

/*
 * The host took refused packets again, or queued packets for the guest;
 * or a timeout left a socket to release.
 */
static void
kwvsock_task_fn(void *arg __unused, int pending __unused)
{
	struct kwvsock_pcb *pcb;
	int len;

	mtx_lock(&kwvsock_mtx);
	kwvsock_flush();
	while ((len = wasm_driver_vsock_rx_len()) > 0) {
		if ((u_int)len < sizeof(struct kwvsock_hdr) ||
		    (u_int)len > KWVSOCK_RX_MAX) {
			(void)wasm_driver_vsock_recv(NULL, 0);
			kwvsock_rx_dropped++;
		} else if (wasm_driver_vsock_recv(kwvsock_rxbuf,
		    KWVSOCK_RX_MAX) != len)
			kwvsock_rx_dropped++;
		else
			kwvsock_input(kwvsock_rxbuf, len);
	}
	/* The host refused a packet: what waited behind it may go now. */
	if (kwvsock_refused && STAILQ_EMPTY(&kwvsock_txq)) {
		kwvsock_refused = false;
		LIST_FOREACH(pcb, &kwvsock_pcbs, link)
			kwvsock_pump(pcb);
	}
	kwvsock_unlock();
}

/* WASM_IRQ_VSOCK: leave the work to the task. */
static void
kwvsock_intr(void *arg __unused)
{
	taskqueue_enqueue(kwvsock_tq, &kwvsock_task);
}

/*
 * Socket operations.
 */

static int
kwvsock_check_addr(const struct sockaddr *nam)
{
	if (nam->sa_len != sizeof(struct sockaddr_vm))
		return (EINVAL);
	if (nam->sa_family != AF_VSOCK)
		return (EAFNOSUPPORT);
	return (0);
}

static int
kwvsock_attach(struct socket *so, int proto, struct thread *td __unused)
{
	struct kwvsock_pcb *pcb;
	int error;

	if (proto != 0)
		return (EPROTONOSUPPORT);
	if (so->so_snd.sb_hiwat == 0 || so->so_rcv.sb_hiwat == 0) {
		error = soreserve(so, KWVSOCK_SNDBUF, KWVSOCK_RCVBUF);
		if (error != 0)
			return (error);
	}
	/* sonewconn() calls this with kwvsock_mtx held: no sleeping. */
	pcb = malloc(sizeof(*pcb), M_KWVSOCK, M_NOWAIT | M_ZERO);
	if (pcb == NULL)
		return (ENOBUFS);
	pcb->so = so;
	pcb->state = KWVSOCK_NEW;
	pcb->lcid = VMADDR_CID_ANY;
	pcb->lport = VMADDR_PORT_ANY;
	pcb->buf_alloc = KWVSOCK_RCVBUF;
	callout_init_mtx(&pcb->timer, &kwvsock_mtx, 0);
	so->so_pcb = pcb;
	return (0);
}

static void
kwvsock_detach(struct socket *so)
{
	struct kwvsock_pcb *pcb;

	pcb = sotokwvsock(so);
	mtx_lock(&kwvsock_mtx);
	/*
	 * A connection holds the socket, and pr_close() (soclose() calls it
	 * first) takes the rest off kwvsock_pcbs; the timer is stopped.
	 */
	KASSERT(pcb->state == KWVSOCK_NEW || pcb->state == KWVSOCK_CLOSED,
	    ("kwvsock_detach: state %d", pcb->state));
	so->so_pcb = NULL;
	mtx_unlock(&kwvsock_mtx);
	free(pcb, M_KWVSOCK);
}

static int
kwvsock_bind(struct socket *so, struct sockaddr *nam, struct thread *td)
{
	struct sockaddr_vm *svm;
	struct kwvsock_pcb *pcb;
	int error;

	if ((error = kwvsock_check_addr(nam)) != 0)
		return (error);
	svm = (struct sockaddr_vm *)nam;
	if (svm->svm_cid != VMADDR_CID_ANY &&
	    svm->svm_cid != KWVSOCK_GUEST_CID)
		return (EADDRNOTAVAIL);
	if (svm->svm_port < KWVSOCK_RESERVED_PORTS &&
	    (error = priv_check(td, PRIV_NETINET_RESERVEDPORT)) != 0)
		return (error);
	pcb = sotokwvsock(so);
	mtx_lock(&kwvsock_mtx);
	if (pcb->state != KWVSOCK_NEW)
		error = EINVAL;
	else
		error = kwvsock_bind_port(pcb, svm->svm_port);
	if (error == 0)
		pcb->lcid = svm->svm_cid;
	kwvsock_unlock();
	return (error);
}

static int
kwvsock_listen(struct socket *so, int backlog, struct thread *td __unused)
{
	struct kwvsock_pcb *pcb;
	int error;

	pcb = sotokwvsock(so);
	mtx_lock(&kwvsock_mtx);
	if (pcb->state != KWVSOCK_BOUND && pcb->state != KWVSOCK_LISTEN) {
		kwvsock_unlock();
		return (EINVAL);
	}
	SOCK_LOCK(so);
	error = solisten_proto_check(so);
	if (error == 0) {
		solisten_proto(so, backlog);
		pcb->state = KWVSOCK_LISTEN;
	}
	SOCK_UNLOCK(so);
	kwvsock_unlock();
	return (error);
}

static int
kwvsock_connect(struct socket *so, struct sockaddr *nam,
    struct thread *td __unused)
{
	struct sockaddr_vm *svm;
	struct kwvsock_pcb *pcb;
	int error;

	if ((error = kwvsock_check_addr(nam)) != 0)
		return (error);
	svm = (struct sockaddr_vm *)nam;
	if (svm->svm_cid != KWVSOCK_HOST_CID)
		return (ENETUNREACH);
	if (svm->svm_port == VMADDR_PORT_ANY)
		return (EINVAL);
	pcb = sotokwvsock(so);
	mtx_lock(&kwvsock_mtx);
	switch (pcb->state) {
	case KWVSOCK_NEW:
		error = kwvsock_bind_port(pcb, VMADDR_PORT_ANY);
		break;
	case KWVSOCK_BOUND:
		if (kwvsock_lookup(pcb->lport, svm->svm_port) != NULL)
			error = EADDRINUSE;
		break;
	case KWVSOCK_CONNECTING:
		error = EALREADY;
		break;
	case KWVSOCK_CONNECTED:
		error = EISCONN;
		break;
	default:
		error = EINVAL;
		break;
	}
	if (error != 0) {
		kwvsock_unlock();
		return (error);
	}
	pcb->lcid = KWVSOCK_GUEST_CID;
	pcb->rport = svm->svm_port;
	pcb->state = KWVSOCK_CONNECTING;
	soref(so);
	soisconnecting(so);
	callout_reset(&pcb->timer, KWVSOCK_CONNECT_TIMEOUT, kwvsock_timeout,
	    pcb);
	if (kwvsock_send_op(pcb, KWVSOCK_OP_REQUEST, 0, NULL, 0) != 0)
		kwvsock_end(pcb, ENOBUFS);
	kwvsock_unlock();
	return (0);
}

static int
kwvsock_accept(struct socket *so, struct sockaddr *sa)
{
	struct kwvsock_pcb *pcb;

	pcb = sotokwvsock(so);
	mtx_lock(&kwvsock_mtx);
	*(struct sockaddr_vm *)sa = (struct sockaddr_vm){
		.svm_len = sizeof(struct sockaddr_vm),
		.svm_family = AF_VSOCK,
		.svm_port = pcb->rport,
		.svm_cid = KWVSOCK_HOST_CID,
	};
	mtx_unlock(&kwvsock_mtx);
	return (0);
}

static int
kwvsock_peeraddr(struct socket *so, struct sockaddr *sa)
{
	struct kwvsock_pcb *pcb;

	pcb = sotokwvsock(so);
	mtx_lock(&kwvsock_mtx);
	if (pcb->state != KWVSOCK_CONNECTED && pcb->state != KWVSOCK_CLOSING) {
		mtx_unlock(&kwvsock_mtx);
		return (ENOTCONN);
	}
	mtx_unlock(&kwvsock_mtx);
	return (kwvsock_accept(so, sa));
}

static int
kwvsock_sockaddr(struct socket *so, struct sockaddr *sa)
{
	struct kwvsock_pcb *pcb;

	pcb = sotokwvsock(so);
	mtx_lock(&kwvsock_mtx);
	*(struct sockaddr_vm *)sa = (struct sockaddr_vm){
		.svm_len = sizeof(struct sockaddr_vm),
		.svm_family = AF_VSOCK,
		.svm_port = pcb->lport,
		.svm_cid = pcb->lcid,
	};
	mtx_unlock(&kwvsock_mtx);
	return (0);
}

static int
kwvsock_send(struct socket *so, int flags, struct mbuf *m,
    struct sockaddr *nam __unused, struct mbuf *control,
    struct thread *td __unused)
{
	struct kwvsock_pcb *pcb;
	int error;

	if (control != NULL) {
		m_freem(control);
		m_freem(m);
		return (EINVAL);
	}
	/* sendfile(2) cannot get here (no pr_sendfile_wait), nor KTLS. */
	if ((flags & PRUS_NOTREADY) != 0)
		return (EOPNOTSUPP);	/* m is the caller's then */
	if ((flags & PRUS_OOB) != 0) {
		m_freem(m);
		return (EOPNOTSUPP);
	}
	pcb = sotokwvsock(so);
	error = 0;
	mtx_lock(&kwvsock_mtx);
	if (pcb->state != KWVSOCK_CONNECTED)
		error = ENOTCONN;
	else if ((pcb->shut_want & KWVSOCK_SHUT_SEND) != 0 ||
	    (pcb->peer_shut & KWVSOCK_SHUT_RCV) != 0)
		error = EPIPE;
	if (error != 0) {
		kwvsock_unlock();
		m_freem(m);
		return (error);
	}
	SOCK_SENDBUF_LOCK(so);
	sbappendstream_locked(&so->so_snd, m, 0);
	SOCK_SENDBUF_UNLOCK(so);
	kwvsock_pump(pcb);
	kwvsock_unlock();
	return (0);
}

/*
 * The reader took data: tell the host once its view of our free space
 * fell below half the buffer and there is more to tell.
 */
static int
kwvsock_rcvd(struct socket *so, int flags __unused)
{
	struct kwvsock_pcb *pcb;
	uint32_t fwd_cnt, seen_free;

	pcb = sotokwvsock(so);
	mtx_lock(&kwvsock_mtx);
	if (pcb->state == KWVSOCK_CONNECTED) {
		fwd_cnt = kwvsock_fwd_cnt(pcb);
		seen_free = pcb->buf_alloc - (pcb->rx_cnt - pcb->fwd_sent);
		if (fwd_cnt != pcb->fwd_sent && seen_free < pcb->buf_alloc / 2)
			(void)kwvsock_send_op(pcb, KWVSOCK_OP_CREDIT_UPDATE, 0,
			    NULL, 0);
	}
	kwvsock_unlock();
	return (0);
}

static int
kwvsock_shutdown(struct socket *so, enum shutdown_how how)
{
	struct kwvsock_pcb *pcb;

	SOCK_LOCK(so);
	if (SOLISTENING(so)) {
		if (how != SHUT_WR) {
			so->so_error = ECONNABORTED;
			solisten_wakeup(so);	/* unlocks so */
		} else
			SOCK_UNLOCK(so);
		return (ENOTCONN);
	}
	if ((so->so_state &
	    (SS_ISCONNECTED | SS_ISCONNECTING | SS_ISDISCONNECTING)) == 0) {
		SOCK_UNLOCK(so);
		return (ENOTCONN);
	}
	SOCK_UNLOCK(so);
	if (how != SHUT_WR)
		sorflush(so);
	if (how != SHUT_RD)
		socantsendmore(so);
	pcb = sotokwvsock(so);
	mtx_lock(&kwvsock_mtx);
	if (how != SHUT_WR)
		pcb->shut_want |= KWVSOCK_SHUT_RCV;
	if (how != SHUT_RD)
		pcb->shut_want |= KWVSOCK_SHUT_SEND;
	kwvsock_pump(pcb);
	kwvsock_unlock();
	wakeup(&so->so_timeo);
	return (0);
}

static int
kwvsock_disconnect(struct socket *so)
{
	mtx_lock(&kwvsock_mtx);
	kwvsock_close_conn(sotokwvsock(so));
	kwvsock_unlock();
	return (0);
}

static void
kwvsock_close(struct socket *so)
{
	struct kwvsock_pcb *pcb;

	pcb = sotokwvsock(so);
	mtx_lock(&kwvsock_mtx);
	switch (pcb->state) {
	case KWVSOCK_BOUND:
	case KWVSOCK_LISTEN:
		LIST_REMOVE(pcb, link);
		pcb->state = KWVSOCK_CLOSED;
		break;
	default:
		kwvsock_close_conn(pcb);
		break;
	}
	kwvsock_unlock();
}

/* A connection on the queue of a listening socket that is closing. */
static void
kwvsock_abort(struct socket *so)
{
	struct kwvsock_pcb *pcb;

	pcb = sotokwvsock(so);
	mtx_lock(&kwvsock_mtx);
	if (kwvsock_has_conn(pcb))
		kwvsock_reset(pcb, ECONNABORTED);
	kwvsock_unlock();
}

/*
 * After a restore of a snapshot (a wasm_restore event, before any user
 * thread runs): the connections were the old host's. Reset each one the
 * new host did not take over, with ECONNRESET and without a packet, since
 * the new host does not know it; kwtty keeps a detachable session through
 * the reset for an attach. Listeners stay. A queued packet of a reset
 * connection still goes to the new host, which answers it with a RST.
 */
static void
kwvsock_restored(void *arg __unused)
{
	struct kwvsock_pcb *pcb, *next;

	mtx_lock(&kwvsock_mtx);
	LIST_FOREACH_SAFE(pcb, &kwvsock_pcbs, link, next) {
		if (kwvsock_has_conn(pcb) &&
		    wasm_driver_vsock_keep(pcb->lport, pcb->rport) <= 0)
			kwvsock_end(pcb, ECONNRESET);
	}
	kwvsock_unlock();
	/* Send what waits in the queue: no interrupt of the old host comes. */
	taskqueue_enqueue(kwvsock_tq, &kwvsock_task);
}

/* The host has a vsock device: set up. Otherwise there is no AF_VSOCK. */
static int
kwvsock_dom_probe(void)
{
	if (wasm_driver_vsock_init(KWVSOCK_GUEST_CID, KWVSOCK_RX_MAX) < 0)
		return (ENXIO);
	kwvsock_rxbuf = malloc(KWVSOCK_RX_MAX, M_KWVSOCK, M_WAITOK);
	kwvsock_txbuf = malloc(KWVSOCK_PAYLOAD_MAX, M_KWVSOCK, M_WAITOK);
	TASK_INIT(&kwvsock_task, 0, kwvsock_task_fn, NULL);
	kwvsock_tq = taskqueue_create_fast("kwvsock", M_WAITOK,
	    taskqueue_thread_enqueue, &kwvsock_tq);
	taskqueue_start_threads(&kwvsock_tq, 1, PI_NET, "kwvsock taskq");
	if (wasm_intr_establish(WASM_IRQ_VSOCK, kwvsock_intr, NULL) != 0) {
		printf("kwvsock: no vsock interrupt\n");
		taskqueue_free(kwvsock_tq);
		free(kwvsock_txbuf, M_KWVSOCK);
		free(kwvsock_rxbuf, M_KWVSOCK);
		return (ENXIO);
	}
	EVENTHANDLER_REGISTER(wasm_restore, kwvsock_restored, NULL,
	    EVENTHANDLER_PRI_ANY);
	/* Take what the host queued before the interrupt had a handler. */
	taskqueue_enqueue(kwvsock_tq, &kwvsock_task);
	return (0);
}

static struct protosw kwvsock_protosw = {
	.pr_type =		SOCK_STREAM,
	.pr_flags =		PR_CONNREQUIRED | PR_WANTRCVD,
	.pr_attach =		kwvsock_attach,
	.pr_detach =		kwvsock_detach,
	.pr_bind =		kwvsock_bind,
	.pr_listen =		kwvsock_listen,
	.pr_accept =		kwvsock_accept,
	.pr_connect =		kwvsock_connect,
	.pr_peeraddr =		kwvsock_peeraddr,
	.pr_sockaddr =		kwvsock_sockaddr,
	.pr_send =		kwvsock_send,
	.pr_rcvd =		kwvsock_rcvd,
	.pr_shutdown =		kwvsock_shutdown,
	.pr_disconnect =	kwvsock_disconnect,
	.pr_close =		kwvsock_close,
	.pr_abort =		kwvsock_abort,
};

static struct domain kwvsock_domain = {
	.dom_family =		AF_VSOCK,
	.dom_name =		"vsock",
	.dom_probe =		kwvsock_dom_probe,
	.dom_nprotosw =		1,
	.dom_protosw =		{ &kwvsock_protosw },
};

DOMAIN_SET(kwvsock_);
