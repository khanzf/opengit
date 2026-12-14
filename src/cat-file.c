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


#include <netinet/in.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <dirent.h>
#include <limits.h>
#include <stdbool.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <getopt.h>
#include <fcntl.h>
#include <zlib.h>
#include "lib/zlib-handler.h"
#include "lib/buffering.h"
#include "lib/common.h"
#include "lib/loose.h"
#include "lib/pack.h"
#include "lib/ini.h"
#include "lib/ref.h"
#include "cat-file.h"

static struct option long_options[] =
{
	{NULL, 0, NULL, 0}
};

static int
cat_file_usage(int type)
{
	fprintf(stderr, "usage: ogit cat-file (-t [--allow-unknown-type] | -s [--allow-unknown-type] | -e | -p | <type> | --textconv | --filters) [--path=<path>] <object>\n");
	fprintf(stderr, "\n");
	exit(type);
}

/* Just print object type */
static void
cat_file_print_type_by_id(int object_type)
{
	if (object_type <= 0 || object_type >= 8) {
		fprintf(stderr, "Unknown type, exiting.\n");
		exit(128);
	}
	printf("%s\n", object_name[object_type]);
}

/* Handles loose object the callback, used by cat_file_get_content */
static unsigned char *
cat_loose_object_cb(unsigned char *buf, int size, int deflated_bytes, void *arg)
{
	struct loosearg *loosearg = arg;
	int hdr_offset;

	if (loosearg->step == 0) {
		loosearg->step++;
		hdr_offset = loose_get_headers(buf, size, arg);
		if (loosearg->type == OBJ_UNKNOWN) {
			fprintf(stderr, "fatal: loose object %s is corrupt\n",
			    loosearg->sha);
			exit(128);
		}
		switch(loosearg->cmd) {
		case CAT_FILE_TYPE:
			loose_get_headers(buf, size, loosearg);
			cat_file_print_type_by_id(loosearg->type);
			return (NULL);
		case CAT_FILE_SIZE:
			printf("%lu\n", loosearg->size);
			return (NULL);
		case CAT_FILE_PRINT:
			size -= hdr_offset;
			buf += hdr_offset;

			loosearg->decompressed_object.size = 0;
			loosearg->decompressed_object.data = NULL;
			loosearg->decompressed_object.deflated_size = 0;

			break;
		}
	}

	/*
	 * If the object is a OBJ_TREE, the data is stored in a buffer, not printed
	 * Further explanation is in the comment of cat_file_get_content.
	 */
	if (loosearg->type == OBJ_TREE)
		buffer_cb(buf, size, deflated_bytes, &loosearg->decompressed_object);
	else
		write(loosearg->fd, buf, size);
	return (buf);
}

static void
print_tree(char *mode, uint8_t type, char *sha, char *filename, void *args)
{
	char *quoted = common_quote_path(filename);

	/* Quoted as git prints it: a name may hold control characters */
	printf("%06d %s %s\t%s\n", atoi(mode), common_object_type_name(type),
	    sha, quoted);
	free(quoted);
}

/* Print out content of pack objects */
static void
print_content(int packfd, struct objectinfo *objectinfo, char *sha)
{
	if (objectinfo->ftype == OBJ_TREE) {
		ITERATE_TREE(sha, print_tree, NULL);
	}
	else if (!pack_is_delta(objectinfo->ptype)) {
		struct writer_args writer_args;
		writer_args.fd = STDOUT_FILENO;
		writer_args.sent = 0;
		lseek(packfd, objectinfo->offset + objectinfo->used, SEEK_SET);
		zlib_deflate_caller_sized(packfd, NULL, NULL, write_cb,
		    &writer_args, objectinfo->psize);
	}
	else {
		pack_delta_content(packfd, objectinfo, NULL);
		write(STDOUT_FILENO, objectinfo->data, objectinfo->isize);
		free(objectinfo->data);
		free(objectinfo->deltas);
	}
}

/* Print out the size of pack objects */
static void
print_size(int packfd, struct objectinfo *objectinfo)
{
	if (!pack_is_delta(objectinfo->ptype)) {
		struct decompressed_object decompressed_object;
		decompressed_object.size = 0;
		decompressed_object.data = NULL;
		decompressed_object.deflated_size = 0;
		lseek(packfd, objectinfo->offset + objectinfo->used, SEEK_SET);
		zlib_deflate_caller_sized(packfd, NULL, NULL, buffer_cb,
		    &decompressed_object, objectinfo->psize);
		printf("%lu\n", decompressed_object.size);
		free(decompressed_object.data);
	}
	else {
		pack_delta_content(packfd, objectinfo, NULL);
		printf("%lu\n", objectinfo->isize);
		free(objectinfo->data);
		free(objectinfo->deltas);
	}
}

/* Used by pack_content_handler to output packfile by flags */
static void
cat_file_pack_handler(int packfd, struct objectinfo *objectinfo, void *pargs)
{
	struct loosearg *loosearg = pargs;

	switch(loosearg->cmd) {
		case CAT_FILE_PRINT:
			print_content(packfd, objectinfo, loosearg->sha);
			break;
		case CAT_FILE_SIZE:
			print_size(packfd, objectinfo);
			break;
		case CAT_FILE_TYPE:
			cat_file_print_type_by_id(objectinfo->ftype);
			break;
	}
}

/*
 * This function will print out the object in the intended format.
 * While the CONTENT_HANDLER callback ordinarily is sufficient to process the content
 * here the cat_loose_object_cb handler only stores the object in its decompressed_object
 * member. Afterwards, the object is printed using iterate_tree (not ITERATE_TREE). This
 * is a special case to prevent unnecessarily double-reading a loose object's header.
 */
static void
cat_file_get_content(char *sha_str, uint8_t flags)
{
	struct loosearg loosearg;

	loosearg.fd = STDOUT_FILENO;
	loosearg.cmd = flags;
	loosearg.step = 0;
	loosearg.sent = 0;
	loosearg.sha = sha_str;
	/* Only set by the loose handler, a packed object leaves it unknown */
	loosearg.type = OBJ_UNKNOWN;
	loosearg.decompressed_object.data = NULL;
	loosearg.decompressed_object.size = 0;
	loosearg.decompressed_object.deflated_size = 0;

	CONTENT_HANDLER(sha_str, cat_loose_object_cb, cat_file_pack_handler, &loosearg);
	/* A loose tree printed with -p was buffered by cat_loose_object_cb */
	if (flags == CAT_FILE_PRINT && loosearg.type == OBJ_TREE) {
		iterate_tree(&loosearg.decompressed_object, print_tree, NULL);
	}
}

int
cat_file_main(int argc, char *argv[])
{
	int ret = 0;
	int ch;
	char *sha_str = NULL;
	char sha[HASH_SIZE + 1];
	uint8_t flags = 0;

	argc--; argv++;

	while((ch = getopt_long(argc, argv, "p:t:s:", long_options, NULL)) != -1)
		switch(ch) {
		case 'p':
			sha_str = optarg;
			flags = CAT_FILE_PRINT;
			break;
		case 't':
			sha_str = optarg;
			flags = CAT_FILE_TYPE;
			break;
		case 's':
			sha_str = optarg;
			flags = CAT_FILE_SIZE;
			break;
		default:
			printf("cat-file: Currently not implemented\n");
			cat_file_usage(EXIT_INVALID_COMMAND);
		}

	if (flags == 0)
		cat_file_usage(EXIT_INVALID_COMMAND);

	if (git_repository_path() != 0) {
		fprintf(stderr, "fatal: not a git repository (or any of the parent directories): .git\n");
		exit(128);
	}

	/* A full or short object ID, or a ref */
	if (!ref_resolve(sha_str, sha)) {
		fprintf(stderr, "fatal: Not a valid object name %s\n", sha_str);
		exit(128);
	}
	/* A full object ID is taken as is, so it may not exist */
	if (!ref_object_exists(sha)) {
		if (flags == CAT_FILE_PRINT)
			fprintf(stderr, "fatal: Not a valid object name %s\n",
			    sha_str);
		else
			fprintf(stderr, "fatal: ogit cat-file: could not get "
			    "object info\n");
		exit(128);
	}

	switch(flags) {
		case CAT_FILE_PRINT:
		case CAT_FILE_TYPE:
		case CAT_FILE_SIZE:
			cat_file_get_content(sha, flags);
	}

	return (ret);
}

