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

#include <sys/param.h>
#include <netinet/in.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <errno.h>
#include <stdio.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <getopt.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <fetch.h>
#include <zlib.h>
#include "lib/zlib-handler.h"
#include "lib/buffering.h"
#include "lib/common.h"
#include "lib/ini.h"
#include "lib/pack.h"
#include "index-pack.h"
#include "clone.h"

static struct option long_options[] =
{
	{NULL, 0, NULL, 0}
};

/*
ssize_t
sha_write(int fd, const void *buf, size_t nbytes, SHA1_CTX *idxctx)
{
	SHA1_Update(idxctx, buf, nbytes);
	return write(fd, buf, nbytes);
}
*/

static void
index_pack_usage(int type)
{
	fprintf(stderr,
	    "usage: ogit index-pack [-o <index-file>] <pack-file>\n");
	exit(129);
}

/* name with its suffix "from" (which it must end in) replaced by "to" */
static char *
index_pack_rename_suffix(const char *name, const char *from, const char *to)
{
	size_t len = strlen(name), flen = strlen(from);
	char *out;

	if (len < flen || strcmp(name + len - flen, from) != 0)
		return (NULL);
	if (asprintf(&out, "%.*s%s", (int)(len - flen), name, to) == -1) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	return (out);
}

int
index_pack_main(int argc, char *argv[])
{
	struct packfileinfo packfileinfo;
	struct index_entry *index_entry;
	SHA1_CTX packctx, idxctx;
	char *idxpath = NULL, *revpath;
	int ch, packfd;

	argc--; argv++;

	opterr = 0;	/* git prints only its usage line */
	while ((ch = getopt_long(argc, argv, "o:", long_options, NULL)) != -1)
		switch (ch) {
		case 'o':
			idxpath = optarg;
			break;
		default:
			index_pack_usage(0);
		}
	/* argv[0] stays the command name */
	argc -= optind - 1;
	argv += optind - 1;

	if (argc != 2)
		index_pack_usage(0);

	/* The .idx and .rev go next to the pack unless -o names the .idx */
	if (idxpath != NULL) {
		revpath = index_pack_rename_suffix(idxpath, ".idx", ".rev");
		if (revpath == NULL) {
			fprintf(stderr, "fatal: packfile name '%s' does not end "
			    "with '.idx'\n", idxpath);
			exit(128);
		}
		idxpath = strdup(idxpath);
	} else {
		idxpath = index_pack_rename_suffix(argv[1], ".pack", ".idx");
		revpath = index_pack_rename_suffix(argv[1], ".pack", ".rev");
	}
	if (index_pack_rename_suffix(argv[1], ".pack", "") == NULL) {
		fprintf(stderr, "fatal: packfile name '%s' does not end with "
		    "'.pack'\n", argv[1]);
		exit(128);
	}
	if (idxpath == NULL || revpath == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}

	packfd = open(argv[1], O_RDONLY);
	if (packfd == -1) {
		fprintf(stderr, "fatal: could not open '%s' for reading: %s\n",
		    argv[1], strerror(errno));
		exit(128);
	}
	SHA1_Init(&packctx);
	SHA1_Init(&idxctx);
	index_entry = pack_index_objects(packfd, NULL, &packfileinfo, &packctx,
	    &idxctx, NULL);
	close(packfd);

	qsort(index_entry, packfileinfo.nobjects, sizeof(struct index_entry),
	    sortindexentry);
	pack_write_index_files(&packfileinfo, index_entry, &idxctx, idxpath,
	    revpath, false);
	free(index_entry);
	free(idxpath);
	free(revpath);

	/* The pack's checksum, which git names packs by */
	for (int x = 0; x < HASH_BIN_SIZE; x++)
		printf("%02x", packfileinfo.sha[x]);
	printf("\n");
	return (0);
}
