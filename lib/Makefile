
LIB=		ogit
SHLIB_MAJOR=	0
SHLIB_MINOR=	0
SRCS=		buffering.c common.c index.c ini.c loose.c pack.c protocol.c \
		zlib-handler.c

.if defined(NDEBUG)
CFLAGS+=	-DNDEBUG -Wall -Wunreachable-code -Werror -fPIC
CC=		gcc
.endif
CFLAGS+=	-Wall -fPIC

.include <bsd.lib.mk>
