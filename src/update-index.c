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
#include "lib/common.h"
#include "lib/index.h"
#include "lib/ini.h"

static struct option long_options[] =
{
	{"add", no_argument, NULL, 0},
	{"cacheinfo", required_argument, NULL, 1},
	{NULL, 0, NULL, 0}
};

int
update_index_usage(int type)
{
	fprintf(stderr, "usage: ogit update-index [<options>] [--] [<file>...]\n");
	return (0);
}

static int
update_index_open_index(FILE **indexptr)
{
	char indexpath[PATH_MAX];

	snprintf(indexpath, sizeof(indexpath), "%s/index", dotgitpath);
	printf("File: %s\n", indexpath);

	/* The index is only read here, and "rw" is not a valid fopen(3) mode */
	*indexptr = fopen(indexpath, "r");
	if (*indexptr == NULL) {
		fprintf(stderr, "Unable to open %s: %s\n", indexpath,
		    strerror(errno));
		exit(128);
	}

	return (0);
}

static int
update_index_parse(FILE **indexptr)
{
	struct indextree indextree;
	unsigned char *indexmap;
	struct stat sb;

	if (fstat(fileno(*indexptr), &sb) != 0 || sb.st_size == 0) {
		fprintf(stderr, "Unable to read index file\n");
		exit(1);
	}

	indexmap = mmap(NULL, sb.st_size, PROT_READ, MAP_PRIVATE, fileno(*indexptr), 0);
	if (indexmap == MAP_FAILED) {
		fprintf(stderr, "mmap failed on index file\n");
		exit(1);
	}

	index_parse(&indextree, indexmap, sb.st_size);
	munmap(indexmap, sb.st_size);
	return (0);
}

int
update_index_main(int argc, char *argv[])
{
	int ret = 0;
	int ch;

	argc--; argv++;

	while((ch = getopt_long(argc, argv, ":", long_options, NULL)) != -1)
		switch(ch) {
		case 0:
			printf("0\n");
			break;
		case 1:
			printf("1\n");
			break;
		default:
			printf("Currently not implemented\n");
			return (-1);
		}

	if (git_repository_path() != 0) {
		fprintf(stderr, "fatal: not a git repository (or any of the parent directories): .git\n");
		exit(128);
	}
	config_parser();

	FILE *indexptr;

	update_index_open_index(&indexptr);
	update_index_parse(&indexptr);
	fclose(indexptr);

	return (ret);
}

