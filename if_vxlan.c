#include <sys/param.h>
#include <sys/types.h>
#include <sys/endian.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/kmem.h>
#include <sys/lwp.h>
#include <sys/mbuf.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/protosw.h>
#include <sys/socket.h>
#include <sys/socketvar.h>
#include <sys/workqueue.h>
#include <sys/cprng.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_ether.h>
#include <netinet/in.h>

#include "if_vxlan.h"

struct vxlan_softc {
	struct ethercom   sc_ec;      /* Must be first! Contains ec_if */
	kmutex_t          sc_lock;    /* Protects config & socket pointer */
	sa_family_t       sc_af;      /* 0 until configured, then AF_INET/AF_INET6 */
	uint16_t          sc_port;
	uint32_t          sc_vni;
	union vxlan_addr  sc_src, sc_dst;
	struct socket    *sc_so;      /* In-kernel UDP socket */
	bool              sc_dying;   /* Set during destroy to stop upcalls */
	struct workqueue *sc_wq;
	struct work       sc_tx_wk;
	struct work       sc_rx_wk;
	MBUFQ_HEAD()      sc_txq;
	bool              sc_tx_queued;
	bool              sc_rx_queued;
};

static int  vxlan_clone_create(struct if_clone *, int);
static int  vxlan_clone_destroy(struct ifnet *);
static void vxlan_sock_close(struct vxlan_softc *);
static int  vxlan_sock_open(struct vxlan_softc *, const struct vxlan_cfg *);
static int  vxlan_ioctl(struct ifnet *, u_long, void *);
static int  vxlan_init(struct ifnet *);
static void vxlan_stop(struct ifnet *, int);
static int  vxlan_encap(struct vxlan_softc *, struct mbuf **);
static void vxlan_start(struct ifnet *);
static void vxlan_upcall(struct socket *, void *, int, int);
static void vxlan_work(struct work *, void *);

static struct if_clone vxlan_cloner =
    IF_CLONE_INITIALIZER("vxlan", vxlan_clone_create, vxlan_clone_destroy);

static void
vxlan_fill_sockaddr(struct sockaddr_storage *ss, sa_family_t af,
    const void *addr, uint16_t port)
{
	memset(ss, 0, sizeof(*ss));
	if (af == AF_INET) {
		struct sockaddr_in *sin = (struct sockaddr_in *)ss;
		sin->sin_len = sizeof(*sin);
		sin->sin_family = AF_INET;
		sin->sin_port = htons(port);
		memcpy(&sin->sin_addr, addr, sizeof(sin->sin_addr));
	} else {
		struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)ss;
		sin6->sin6_len = sizeof(*sin6);
		sin6->sin6_family = AF_INET6;
		sin6->sin6_port = htons(port);
		memcpy(&sin6->sin6_addr, addr, sizeof(sin6->sin6_addr));
	}
}

static bool
vxlan_peer_matches(const struct vxlan_softc *sc, const struct sockaddr *sa)
{
	if (sa == NULL || sa->sa_family != sc->sc_af)
		return false;

	if (sc->sc_af == AF_INET) {
		const struct sockaddr_in *sin = (const struct sockaddr_in *)sa;
		if (sin->sin_len < sizeof(*sin))
			return false;
		return memcmp(&sin->sin_addr, &sc->sc_dst.v4,
		    sizeof(sc->sc_dst.v4)) == 0;
	}
	if (sc->sc_af == AF_INET6) {
		const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)sa;
		if (sin6->sin6_len < sizeof(*sin6))
			return false;
		return IN6_ARE_ADDR_EQUAL(&sin6->sin6_addr, &sc->sc_dst.v6);
	}
	return false;
}

static void
vxlan_sock_close(struct vxlan_softc *sc)
{
	struct socket *so;

	mutex_enter(&sc->sc_lock);
	so = sc->sc_so;
	sc->sc_so = NULL;
	mutex_exit(&sc->sc_lock);

	if (so != NULL) {
		solock(so);
		so->so_upcall = NULL;
		so->so_upcallarg = NULL;
		so->so_rcv.sb_flags &= ~SB_UPCALL;
		sounlock(so);
		soclose(so);
	}
}

static int
vxlan_sock_open(struct vxlan_softc *sc, const struct vxlan_cfg *cfg)
{
	struct socket *so = NULL;
	struct sockaddr_storage ss;
	uint16_t port = (cfg->vc_port != 0) ? cfg->vc_port : VXLAN_PORT;
	int error;

	error = socreate(cfg->vc_af, &so, SOCK_DGRAM, IPPROTO_UDP, curlwp, NULL);
	if (error != 0)
		return error;

	vxlan_fill_sockaddr(&ss, cfg->vc_af, &cfg->vc_src, port);
	error = sobind(so, (struct sockaddr *)&ss, curlwp);
	if (error != 0) {
		soclose(so);
		return error;
	}

	solock(so);
	so->so_upcallarg = sc;
	so->so_upcall = vxlan_upcall;
	so->so_rcv.sb_flags |= SB_UPCALL;
	sounlock(so);

	vxlan_sock_close(sc);

	mutex_enter(&sc->sc_lock);
	sc->sc_af = cfg->vc_af;
	sc->sc_port = port;
	sc->sc_vni = cfg->vc_vni;
	sc->sc_src = cfg->vc_src;
	sc->sc_dst = cfg->vc_dst;
	sc->sc_so = so;
	sc->sc_ec.ec_if.if_mtu = ETHERMTU -
	    ((cfg->vc_af == AF_INET6) ? VXLAN_OVERHEAD_IPV6 : VXLAN_OVERHEAD_IPV4);
	mutex_exit(&sc->sc_lock);
	return 0;
}

static int
vxlan_clone_create(struct if_clone *ifc, int unit)
{
	struct vxlan_softc *sc;
	struct ifnet *ifp;
	uint8_t lla[ETHER_ADDR_LEN];

	cprng_fast(lla, sizeof(lla));
	lla[0] = (lla[0] & 0xfe) | 0x02; /* Unicast + locally administered */

	sc = kmem_zalloc(sizeof(*sc), KM_SLEEP);
	mutex_init(&sc->sc_lock, MUTEX_DEFAULT, IPL_NET);
	MBUFQ_INIT(&sc->sc_txq);
	workqueue_create(&sc->sc_wq, "vxlanwq", vxlan_work, sc,
	    PRI_SOFTNET, IPL_NET, WQ_MPSAFE);
	sc->sc_port = VXLAN_PORT;

	ifp = &sc->sc_ec.ec_if;
	if_initname(ifp, ifc->ifc_name, unit);
	ifp->if_softc = sc;
	ifp->if_flags = IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST;
	ifp->if_ioctl = vxlan_ioctl;
	ifp->if_start = vxlan_start;
	ifp->if_init = vxlan_init;
	ifp->if_stop = vxlan_stop;
	ifp->if_mtu = ETHERMTU - VXLAN_OVERHEAD_IPV4;
	IFQ_SET_READY(&ifp->if_snd);

	if_attach(ifp);
	ether_ifattach(ifp, lla);
	return 0;
}

static int
vxlan_clone_destroy(struct ifnet *ifp)
{
	struct vxlan_softc *sc = ifp->if_softc;

	mutex_enter(&sc->sc_lock);
	sc->sc_dying = true;
	mutex_exit(&sc->sc_lock);

	vxlan_sock_close(sc);
	if (sc->sc_wq != NULL) {
		workqueue_wait(sc->sc_wq, &sc->sc_tx_wk);
		workqueue_wait(sc->sc_wq, &sc->sc_rx_wk);
		workqueue_destroy(sc->sc_wq);
	}
	MBUFQ_DRAIN(&sc->sc_txq);
	ether_ifdetach(ifp);
	if_detach(ifp);
	mutex_destroy(&sc->sc_lock);
	kmem_free(sc, sizeof(*sc));
	return 0;
}

static int
vxlan_ioctl(struct ifnet *ifp, u_long cmd, void *data)
{
	struct vxlan_softc *sc = ifp->if_softc;
	struct vxlan_ifreq *vifr = (struct vxlan_ifreq *)data;
	struct vxlan_cfg *cfg = &vifr->ifr_cfg;
	int error = 0;

	switch (cmd) {
	case SIOCSVXLANCFG:
		error = kauth_authorize_network(kauth_cred_get(),
		    KAUTH_NETWORK_INTERFACE,
		    KAUTH_REQ_NETWORK_INTERFACE_SETPRIV, ifp, (void *)cmd, NULL);
		if (error != 0)
			return error;

		if (cfg->vc_af != AF_INET && cfg->vc_af != AF_INET6)
			return EAFNOSUPPORT;
		if (cfg->vc_vni > VXLAN_VNI_MAX)
			return EINVAL;
		if (cfg->vc_af == AF_INET &&
		    (cfg->vc_src.v4.s_addr == INADDR_ANY ||
		     cfg->vc_dst.v4.s_addr == INADDR_ANY))
			return EINVAL;
		if (cfg->vc_af == AF_INET6 &&
		    (IN6_IS_ADDR_UNSPECIFIED(&cfg->vc_src.v6) ||
		     IN6_IS_ADDR_UNSPECIFIED(&cfg->vc_dst.v6)))
			return EINVAL;

		return vxlan_sock_open(sc, cfg);

	case SIOCGVXLANCFG:
		memset(cfg, 0, sizeof(*cfg));
		mutex_enter(&sc->sc_lock);
		cfg->vc_af = sc->sc_af;
		cfg->vc_port = sc->sc_port;
		cfg->vc_vni = sc->sc_vni;
		cfg->vc_src = sc->sc_src;
		cfg->vc_dst = sc->sc_dst;
		mutex_exit(&sc->sc_lock);
		return 0;

	default:
		return ether_ioctl(ifp, cmd, data);
	}
}

static int
vxlan_encap(struct vxlan_softc *sc, struct mbuf **mp)
{
	struct vxlanhdr *vh;

	M_PREPEND(*mp, sizeof(*vh), M_DONTWAIT);
	if (*mp == NULL)
		return ENOBUFS;

	if ((*mp)->m_len < (int)sizeof(*vh)) {
		*mp = m_pullup(*mp, sizeof(*vh));
		if (*mp == NULL)
			return ENOBUFS;
	}

	vh = mtod(*mp, struct vxlanhdr *);
	vh->vx_flags = htobe32(VXLAN_HDR_I_FLAG);
	vh->vx_vni = htobe32((sc->sc_vni & VXLAN_VNI_MAX) << 8);
	return 0;
}

static int
vxlan_init(struct ifnet *ifp)
{
	ifp->if_flags |= IFF_RUNNING;
	return 0;
}

static void
vxlan_stop(struct ifnet *ifp, int disable)
{
	ifp->if_flags &= ~IFF_RUNNING;
}

static void
vxlan_start(struct ifnet *ifp)
{
	struct vxlan_softc *sc = ifp->if_softc;
	struct mbuf *m;

	for (;;) {
		IFQ_DEQUEUE(&ifp->if_snd, m);
		if (m == NULL)
			break;

		mutex_enter(&sc->sc_lock);
		if (sc->sc_dying || sc->sc_so == NULL ||
		    (ifp->if_flags & IFF_UP) == 0) {
			mutex_exit(&sc->sc_lock);
			m_freem(m);
			if_statinc(ifp, if_oerrors);
			continue;
		}
		MBUFQ_ENQUEUE(&sc->sc_txq, m);
		if (!sc->sc_tx_queued) {
			sc->sc_tx_queued = true;
			workqueue_enqueue(sc->sc_wq, &sc->sc_tx_wk, NULL);
		}
		mutex_exit(&sc->sc_lock);
	}
}

static void
vxlan_upcall(struct socket *so, void *arg, int events, int waitflag)
{
	struct vxlan_softc *sc = arg;

	mutex_enter(&sc->sc_lock);
	if (!sc->sc_dying && !sc->sc_rx_queued && sc->sc_wq != NULL) {
		sc->sc_rx_queued = true;
		workqueue_enqueue(sc->sc_wq, &sc->sc_rx_wk, NULL);
	}
	mutex_exit(&sc->sc_lock);
}

static void
vxlan_work(struct work *wk, void *arg)
{
	struct vxlan_softc *sc = arg;
	struct ifnet *ifp = &sc->sc_ec.ec_if;

	if (wk == &sc->sc_tx_wk) {
		for (;;) {
			struct sockaddr_storage dst_ss;
			struct socket *so;
			struct mbuf *m;

			mutex_enter(&sc->sc_lock);
			MBUFQ_DEQUEUE(&sc->sc_txq, m);
			if (m == NULL || sc->sc_dying || sc->sc_so == NULL) {
				sc->sc_tx_queued = false;
				mutex_exit(&sc->sc_lock);
				m_freem(m);
				break;
			}
			so = sc->sc_so;
			vxlan_fill_sockaddr(&dst_ss, sc->sc_af,
			    &sc->sc_dst, sc->sc_port);
			if (vxlan_encap(sc, &m) != 0) {
				mutex_exit(&sc->sc_lock);
				if_statinc(ifp, if_oerrors);
				continue;
			}
			mutex_exit(&sc->sc_lock);

			if (sosend(so, (struct sockaddr *)&dst_ss, NULL, m,
			    NULL, MSG_DONTWAIT, curlwp) != 0)
				if_statinc(ifp, if_oerrors);
			else
				if_statinc(ifp, if_opackets);
		}
		return;
	}

	mutex_enter(&sc->sc_lock);
	sc->sc_rx_queued = false;
	mutex_exit(&sc->sc_lock);

	for (;;) {
		struct mbuf *from = NULL, *m = NULL;
		struct uio uio;
		struct socket *so;
		struct vxlanhdr *vh;
		uint32_t flags, vni_word;
		int rcvflags = MSG_DONTWAIT;

		mutex_enter(&sc->sc_lock);
		so = sc->sc_so;
		if (sc->sc_dying || so == NULL) {
			mutex_exit(&sc->sc_lock);
			break;
		}
		mutex_exit(&sc->sc_lock);

		memset(&uio, 0, sizeof(uio));
		uio.uio_resid = 1000000000;
		if (soreceive(so, &from, &uio, &m, NULL, &rcvflags) != 0 ||
		    m == NULL) {
			m_freem(from);
			m_freem(m);
			break;
		}

		mutex_enter(&sc->sc_lock);
		if (sc->sc_dying || (ifp->if_flags & IFF_UP) == 0 ||
		    from == NULL ||
		    !vxlan_peer_matches(sc, mtod(from, struct sockaddr *))) {
			mutex_exit(&sc->sc_lock);
			m_freem(from);
			m_freem(m);
			if_statinc(ifp, if_ierrors);
			continue;
		}
		m_freem(from);

		if (m->m_pkthdr.len < (int)(sizeof(*vh) + ETHER_HDR_LEN) ||
		    (m = m_pullup(m, sizeof(*vh))) == NULL) {
			mutex_exit(&sc->sc_lock);
			m_freem(m);
			if_statinc(ifp, if_ierrors);
			continue;
		}
		vh = mtod(m, struct vxlanhdr *);
		flags = be32toh(vh->vx_flags);
		vni_word = be32toh(vh->vx_vni);
		if ((flags & VXLAN_HDR_I_FLAG) == 0 ||
		    (flags & VXLAN_HDR_RESERVED) != 0 ||
		    (vni_word & 0x000000ffU) != 0 ||
		    (vni_word >> 8) != sc->sc_vni) {
			mutex_exit(&sc->sc_lock);
			m_freem(m);
			if_statinc(ifp, if_ierrors);
			continue;
		}
		mutex_exit(&sc->sc_lock);

		m_adj(m, sizeof(*vh));
		m->m_flags &= ~(M_BCAST | M_MCAST | M_PROMISC);
		m_set_rcvif(m, ifp);
		if_percpuq_enqueue(ifp->if_percpuq, m);
	}
}

void
vxlanattach(int count)
{
	/* Cloning driver: interfaces are created on demand. */
}

MODULE(MODULE_CLASS_DRIVER, if_vxlan, NULL);

static int
if_vxlan_modcmd(modcmd_t cmd, void *arg)
{
	switch (cmd) {
	case MODULE_CMD_INIT:
		if_clone_attach(&vxlan_cloner);
		return 0;
	case MODULE_CMD_FINI:
		if_clone_detach(&vxlan_cloner);
		return 0;
	default:
		return ENOTTY;
	}
}

