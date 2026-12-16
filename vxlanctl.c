#include <sys/ioctl.h>
#include <sys/socket.h>
#include <net/if.h>
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "if_vxlan.h"

static int
parse_ip(const char *s, sa_family_t *af, void *dst)
{
	if (inet_pton(AF_INET, s, dst) == 1) {
		*af = AF_INET;
		return 0;
	}
	if (inet_pton(AF_INET6, s, dst) == 1) {
		*af = AF_INET6;
		return 0;
	}
	return -1;
}

static int
parse_u32(const char *s, unsigned long min, unsigned long max, uint32_t *out)
{
	unsigned long val;
	char *end = NULL;

	if (s == NULL || !isdigit((unsigned char)s[0]))
		return -1;

	errno = 0;
	val = strtoul(s, &end, 10);
	if (errno != 0 || *end != '\0' || val < min || val > max)
		return -1;

	*out = (uint32_t)val;
	return 0;
}

int
main(int argc, char **argv)
{
	struct vxlan_ifreq req;
	sa_family_t src_af, dst_af;
	uint32_t vni, port = VXLAN_PORT;
	int fd;

	if (argc < 5 || argc > 6) {
		fprintf(stderr,
		    "usage: %s <ifname> <src_ip> <dst_ip> <vni> [port]\n",
		    argv[0]);
		return 1;
	}

	memset(&req, 0, sizeof(req));
	if (strlcpy(req.ifr_name, argv[1], sizeof(req.ifr_name)) >=
	    sizeof(req.ifr_name)) {
		fprintf(stderr, "interface name too long\n");
		return 1;
	}

	if (parse_ip(argv[2], &src_af, &req.ifr_cfg.vc_src) != 0 ||
	    parse_ip(argv[3], &dst_af, &req.ifr_cfg.vc_dst) != 0 ||
	    src_af != dst_af) {
		fprintf(stderr, "src and dst must both be valid IPv4 or IPv6\n");
		return 1;
	}
	req.ifr_cfg.vc_af = src_af;

	if (parse_u32(argv[4], 0, VXLAN_VNI_MAX, &vni) != 0) {
		fprintf(stderr, "vni must be 0..%u\n", VXLAN_VNI_MAX);
		return 1;
	}
	req.ifr_cfg.vc_vni = vni;

	if (argc == 6 && parse_u32(argv[5], 1, 65535, &port) != 0) {
		fprintf(stderr, "port must be 1..65535\n");
		return 1;
	}
	req.ifr_cfg.vc_port = (uint16_t)port;

	fd = socket(src_af, SOCK_DGRAM, 0);
	if (fd < 0) {
		perror("socket");
		return 1;
	}

	if (ioctl(fd, SIOCSVXLANCFG, &req) < 0) {
		perror("ioctl(SIOCSVXLANCFG)");
		close(fd);
		return 1;
	}

	close(fd);
	return 0;
}

