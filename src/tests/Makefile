# $FreeBSD$

ATF_TESTS_SH+=	ogit_test
TESTSDIR?=	/usr/local/tests/ogit/src

.include <bsd.test.mk>

beforeinstall:
	${INSTALL} -d -o ${BINOWN} -g ${BINGRP} -m 0755 \
	    ${DESTDIR}${TESTSDIR}
