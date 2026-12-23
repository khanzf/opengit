
MAN=
.if defined(NDEBUG)
# Debugging compiles in gcc because it works better with valgrind
CC=		gcc
CFLAGS+=	-DNDEBUG -g -Wall -Wunreachable-code -Werror -O0
.endif
CFLAGS+=	-Wall -I${.CURDIR}/..
# Currently statically linking against libogit.a library
LDADD+=		${.OBJDIR}/../lib/libogit.a
LDFLAGS+=	-lmd -lz -lfetch -lpthread

PROG=		ogit

SRCS=		ogit.c remote.c init.c hash-object.c update-index.c log.c \
		cat-file.c clone.c fetch.c index-pack.c merge.c pull.c \
		diff.c pager.c checkout.c branch.c upload-pack.c

# The same program, started by name to serve a repository
LINKS=		${BINDIR}/ogit ${BINDIR}/ogit-upload-pack

CLEANFILES+=	${PROG}.core

# These tests rely on Kyua/atf bits
.if .FreeBSD
HAS_TESTS=
# XXX TODO: MK_TESTS
SUBDIR.yes+=	tests
.endif

.include <bsd.prog.mk>

# Relink when the library changes
${PROG_FULL}: ${.OBJDIR}/../lib/libogit.a
