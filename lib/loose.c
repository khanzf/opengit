/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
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


#include <sys/stat.h>
#include <dirent.h>
#include <stdbool.h>
#include <stdio.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <zlib.h>

#include "zlib-handler.h"
#include "common.h"
#include "loose.h"
#include "pack.h"

/* Checks a loose object's size while it inflates */
struct loose_limit {
	const char		*sha;
	inflated_handler	*handler;
	void			*arg;
	unsigned long		 total;
	unsigned long		 expected;	/* header plus declared size */
	bool			 have_header;
	bool			 stopped;	/* the handler asked to stop */
};

static _Noreturn void
loose_corrupt(const char *sha)
{
	fprintf(stderr, "fatal: loose object %s is corrupt\n", sha);
	common_exit(128);
}

static unsigned char *
loose_limit_cb(unsigned char *buf, int size, int deflated_bytes, void *arg)
{
	struct loose_limit *ll = arg;
	unsigned char *ret;

	if (!ll->have_header) {
		struct loosearg loosearg;
		int hdrlen = loose_get_headers(buf, size, &loosearg);

		if (hdrlen == 0)
			loose_corrupt(ll->sha);
		if ((unsigned long)loosearg.size > OGIT_MAX_OBJECT_SIZE) {
			fprintf(stderr, "fatal: loose object %s is larger than "
			    "1 GiB, which ogit does not support\n", ll->sha);
			common_exit(128);
		}
		ll->expected = hdrlen + loosearg.size;
		ll->have_header = true;
	}
	if ((unsigned long)size > ll->expected - ll->total)
		loose_corrupt(ll->sha);
	ll->total += size;

	ret = ll->handler(buf, size, deflated_bytes, ll->arg);
	if (ret == NULL)
		ll->stopped = true;
	return (ret);
}

/*
 * Provides a generic way to parse loose content
 * This is used to parse data in multiple ways.
 * Similar to pack_content_handler
 */
int
loose_content_handler(char *sha, inflated_handler inflated_handler, void *iarg)
{
	struct loose_limit ll = {
		.sha = sha,
		.handler = inflated_handler,
		.arg = iarg
	};
	char objectpath[PATH_MAX];
	int objectfd, ret;

	/* The name becomes a path: only a real object name may */
	if (!common_sha_hex_valid(sha))
		return (1);
	snprintf(objectpath, sizeof(objectpath), "%s/objects/%c%c/%s", dotgitpath, sha[0], sha[1], sha+2);
	objectfd = open(objectpath, O_RDONLY);
	if (objectfd == -1)
		return (1);

	ret = deflate_caller(objectfd, NULL, NULL, loose_limit_cb, &ll);
	close(objectfd);
	/* Unless the handler stopped early, the whole object must be there */
	if (!ll.stopped && (ret != Z_OK || !ll.have_header ||
	    ll.total != ll.expected))
		loose_corrupt(sha);

	return (0);
}

/* Pass each loose object whose name starts with hex (len >= 2) to cb */
void
loose_find_prefix(const char *hex, size_t len,
    void (*cb)(const unsigned char *, void *), void *arg)
{
	char dir[PATH_MAX], name[HASH_SIZE + 1];
	unsigned char bin[HASH_BIN_SIZE];
	struct dirent *de;
	DIR *dirp;

	if (len < 2 || len > HASH_SIZE)
		return;
	snprintf(dir, sizeof(dir), "%s/objects/%.2s", dotgitpath, hex);
	dirp = opendir(dir);
	if (dirp == NULL)
		return;
	/* objects/xx/ holds the other 38 hexadecimal digits of each name */
	while ((de = readdir(dirp)) != NULL) {
		if (strlen(de->d_name) != HASH_SIZE - 2 ||
		    strspn(de->d_name, "0123456789abcdef") != HASH_SIZE - 2 ||
		    strncmp(de->d_name, hex + 2, len - 2) != 0)
			continue;
		memcpy(name, hex, 2);
		memcpy(name + 2, de->d_name, HASH_SIZE - 2);
		name[HASH_SIZE] = '\0';
		sha_str_to_bin_network(name, bin);
		cb(bin, arg);
	}
	closedir(dirp);
}

/* Whether sha, 40 lowercase hexadecimal digits, is a loose object */
bool
loose_object_exists(const char *sha)
{
	char path[PATH_MAX];
	struct stat sb;

	if (!common_sha_hex_valid(sha))
		return (false);
	snprintf(path, sizeof(path), "%s/objects/%.2s/%s", dotgitpath, sha,
	    sha + 2);
	return (lstat(path, &sb) == 0 && S_ISREG(sb.st_mode));
}

/*
 * Description: Recover lose object headers
 * A loose object starts with "<type> <size>\0". Returns the length of that
 * header, never more than size. Anything malformed is OBJ_UNKNOWN with a
 * length of 0.
 */
int
loose_get_headers(unsigned char *buf, int size, void *arg)
{
	struct loosearg *loosearg = arg;
	static const struct {
		const char	*name;
		int		 type;
	} types[] = {
		{ "commit", OBJ_COMMIT },
		{ "tree", OBJ_TREE },
		{ "blob", OBJ_BLOB },
		{ "tag", OBJ_TAG },
	};
	unsigned char *nul, *sp, *p;
	unsigned long objsize = 0;
	size_t namelen;

	loosearg->type = OBJ_UNKNOWN;
	loosearg->size = 0;
	if (buf == NULL || size <= 0)
		return (0);

	/* The header is short: look for its end in the first 32 bytes only */
	nul = memchr(buf, '\0', size < 32 ? size : 32);
	if (nul == NULL)
		return (0);
	sp = memchr(buf, ' ', nul - buf);
	if (sp == NULL || sp + 1 == nul)
		return (0);
	for (p = sp + 1; p < nul; p++) {
		if (*p < '0' || *p > '9' || objsize > (LONG_MAX - 9) / 10)
			return (0);
		objsize = (objsize * 10) + (*p - '0');
	}

	namelen = sp - buf;
	for (size_t i = 0; i < nitems(types); i++) {
		if (strlen(types[i].name) == namelen &&
		    memcmp(buf, types[i].name, namelen) == 0) {
			loosearg->type = types[i].type;
			loosearg->size = objsize;
			return (nul + 1 - buf);
		}
	}
	return (0);
}

/*
 * Description: Just gets the type of a loose object
 * Handler for loose_content_handler. The type is in the header at the
 * start: stop after the first chunk, as later ones are only content.
 */
unsigned char *
get_type_loose_cb(unsigned char *buf, int size, int __unused deflated_bytes, void *arg)
{
	uint8_t *type = arg;
	struct loosearg loosearg;

	loose_get_headers(buf, size, &loosearg);
	*type = loosearg.type;
	return (NULL);
}
