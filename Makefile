
SUBDIR=	lib src

# FreeBSD's own "make check" needs its source tree, so run kyua directly
check: .PHONY
	cd ${.CURDIR} && ${MAKE} all
	kyua test -k ${.CURDIR}/Kyuafile

.include <bsd.subdir.mk>
