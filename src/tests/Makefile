# $FreeBSD$

ATF_TESTS_SH+=	ogit_test

.include <bsd.test.mk>

beforeinstall:
	${INSTALL} -d -o ${BINOWN} -g ${BINGRP} -m 0755 \
	    ${DESTDIR}${TESTSDIR}
