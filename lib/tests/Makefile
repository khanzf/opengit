# Unit tests of libogit: one ATF C program per source file, <file>_test.c
ATF_TESTS_C+=

CFLAGS+=	-I${.CURDIR}/../..
# Static link against the library, as src/Makefile does
LDADD+=		${.OBJDIR}/../libogit.a
LDFLAGS+=	-lmd -lz -lfetch -lpthread

.include <bsd.test.mk>
