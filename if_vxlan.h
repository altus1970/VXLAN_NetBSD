#ifndef _NET_IF_VXLAN_H_
#define _NET_IF_VXLAN_H_

#include <sys/types.h>
#include <sys/ioccom.h>
#include <sys/socket.h>
#include <net/if.h>
#include <netinet/in.h>

#define VXLAN_PORT          4789
#define VXLAN_HDR_I_FLAG    0x08000000U /* Bit 4 of byte 0: valid VNI */
#define VXLAN_HDR_RESERVED  0xf7ffffffU /* All bits except I-bit (RFC 7348) */
#define VXLAN_VNI_MAX       0x00ffffffU /* 24-bit Virtual Network ID */
#define VXLAN_OVERHEAD_IPV4 (20 + 8 + 8 + 14)
#define VXLAN_OVERHEAD_IPV6 (40 + 8 + 8 + 14)

struct vxlanhdr {
uint32_t vx_flags; /* Network byte order: 0x08000000 when I-bit set */
uint32_t vx_vni;   /* Network byte order: upper 24 bits = VNI, low 8 = 0 */
} __packed;

struct vxlan_cfg {
sa_family_t vc_af;   /* AF_INET or AF_INET6 */
uint16_t    vc_port; /* Host byte order; 0 defaults to 4789 */
uint32_t    vc_vni;  /* 0 .. 0x00ffffff */
union vxlan_addr {
struct in_addr  v4;
struct in6_addr v6;
} vc_src, vc_dst;
};

struct vxlan_ifreq {
    char ifr_name[IFNAMSIZ];
    struct vxlan_cfg ifr_cfg;
};

#define SIOCSVXLANCFG _IOW('i', 240, struct vxlan_ifreq)
#define SIOCGVXLANCFG _IOWR('i', 241, struct vxlan_ifreq)

#endif
