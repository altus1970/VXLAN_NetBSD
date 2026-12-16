KMOD=	if_vxlan
SRCS=	if_vxlan.c

CPPFLAGS+=	-I${.CURDIR}

vxlanctl: vxlanctl.c if_vxlan.h
	${CC} -O2 -Wall -Wextra -o vxlanctl vxlanctl.c

.include <bsd.kmodule.mk>
