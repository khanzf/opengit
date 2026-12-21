/*-
 * Copyright (c) 2018 Farhan Khan. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */


#ifndef __COMMON_H__
#define __COMMON_H__

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>

#define EXIT_SUCCESS		0	/* Success */
#define EXIT_INVALID_COMMAND	129	/* Invalid command */

/* Largest object ogit holds in memory, since sizes come from the network */
#define OGIT_MAX_OBJECT_SIZE	(1UL << 30)

/* Portability */
#if defined(__FreeBSD__)
#include <sha.h>
#elif defined(__OpenBSD__)
#include <sha1.h>

#define SHA1_End(x, y)	SHA1End(x, y)
#define SHA1_Final(x, y) SHA1Final(x, y)
#define SHA1_Init(x)	SHA1Init(x)
#define SHA1_Update(x, y, z) SHA1Update(x, y, z)
#else
#error "Unsure what to do for inclusion of sha1 bits in this environment"
#endif

/* From Documentation/technical/pack-format.txt */
#define OBJ_NONE		0
#define OBJ_COMMIT		1
#define OBJ_TREE		2
#define OBJ_BLOB		3
#define OBJ_TAG			4
// Reserved			5
#define OBJ_OFS_DELTA		6
#define OBJ_REF_DELTA		7
#define OBJ_UNKNOWN		8 // OpenGit addition

#define HASH_SIZE	40	/* Hex digits in a SHA-1 */
#define HASH_BIN_SIZE	20	/* Bytes in a binary SHA-1 */

/*
 * Used to recover a full object in a single buffer
 * not processed incrementally
 */
struct decompressed_object {
	unsigned char	*data;
	unsigned long	size;
	unsigned long	deflated_size;
};

#define COMMITCONTENT_BLANK		0
#define COMMITCONTENT_TREE		1
#define COMMITCONTENT_PARENT		2
#define COMMITCONTENT_AUTHOR		3
#define COMMITCONTENT_COMMITTER		4
#define COMMITCONTENT_GPGSIG		5
#define COMMITCONTENT_MESSAGE		99

/* Data structure used to parse commit messages */
struct commitcontent {
	char		 *commitsha;
	char		  treesha[HASH_SIZE+1];

	char		 *author_name;
	char		 *author_email;
	time_t		  author_time;
	char		 *author_tz;

	char		 *committer_name;
	char		 *committer_email;
	time_t		  committer_time;
	char		 *committer_tz;

	char		**parent;
	int		  numparent;
	char		 *gpgsig;

	char		**message;
	int		  lines;
};

extern const char *object_name[];

#define SOURCE_PACK		0
#define SOURCE_LOOSE		1

/* Packs first, as most objects are there: a loose miss costs syscalls */
#define CONTENT_HANDLER(sha, loose_handler, pack_handler, args) do {	\
	if (pack_object_exists(sha) ||					\
	    loose_content_handler(sha, loose_handler, args))		\
		pack_content_handler(sha, pack_handler, args);		\
} while(0)

// XXX This may need to be migrated to a generic "object.h" or the like
#include "loose.h"
#include "pack.h"
#define ITERATE_TREE(treesha, tree_handler, args) do {					\
	struct decompressed_object decompressed_object = { NULL, 0, 0 };		\
	CONTENT_HANDLER(treesha, buffer_cb, pack_buffer_cb, &decompressed_object);	\
	iterate_tree(&decompressed_object, tree_handler, args);				\
} while(0)


#ifndef nitems
#define nitems(x)	(sizeof((x)) / sizeof((x)[0]))
#endif

#define BIT(nr)		(1 << (nr))

typedef void		tree_handler(char *, uint8_t, char *, char *, void *);

extern char		repodir[PATH_MAX];
extern char		dotgitpath[PATH_MAX];
int			git_repository_path();

void			iterate_tree(struct decompressed_object *decompressed_object, tree_handler tree_handler, void *args);
void			sha_bin_to_str(uint8_t *bin, char *str);
void			sha_str_to_bin_network(char *str, uint8_t *bin);
const char		*common_object_type_name(int type);
bool			common_sha_hex_valid(const char *str);
bool			common_sha_has_prefix(const unsigned char *sha,
			    const char *hex, size_t len);
bool			common_ref_name_valid(const char *name);
char			*common_quote_path(const char *name);
_Noreturn void		common_exit(int status);
const char		*common_strerror(int error);
void			parse_commitcontent(struct commitcontent *commitcontent, char *header,
			    long len);
void			free_commitcontent(struct commitcontent *commitcontent);

#endif
