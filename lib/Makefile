
LIB=		ogit
SHLIB_MAJOR=	0
SHLIB_MINOR=	0
LIBDIR?=	/usr/local/lib
SRCS=		attr.c buffering.c common.c index.c ini.c loose.c pack.c \
		progress.c protocol.c \
		commit.c ref.c transport.c transport_http.c transport_ssh.c \
		diff.c diffstat.c tree.c twoway.c worktree.c \
		zlib-handler.c

.if defined(NDEBUG)
CFLAGS+=	-DNDEBUG -Wall -Wunreachable-code -Werror -fPIC
CC=		gcc
.endif
CFLAGS+=	-Wall -fPIC

# These tests rely on Kyua/atf bits
.if .FreeBSD
HAS_TESTS=
SUBDIR.yes+=	tests
.endif

.include <bsd.lib.mk>
