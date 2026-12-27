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


#include <sys/mman.h>
#include <sys/stat.h>
#include <stdio.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <getopt.h>
#include <stdbool.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include "lib/common.h"
#include "lib/ini.h"
#include "lib/loose.h"
#include "hash-object.h"

static struct option long_options[] =
{
	{"stdin", no_argument, NULL, 1},
	{"stdin-paths", no_argument, NULL, 0},
	{"no-filters", no_argument, NULL, 0},
	{"literally", no_argument, NULL, 0},
	{"path", required_argument, NULL, 0},
	{NULL, 0, NULL, 0}
};

static int
hash_object_usage(int type)
{
	fprintf(stderr, "usage: ogit hash-object [-t <type>] [-w] [--path=<file> | --no-filters] [--stdin] [--] <file>...\n");
	fprintf(stderr, "   or: ogit hash-object  --stdin-paths\n");
	fprintf(stderr, "\n");
	fprintf(stderr, "    -t <type>\t\tobject type\n");
	fprintf(stderr, "    -w\t\t\twrite the object into the object database\n");
	fprintf(stderr, "    --stdin\t\tread the object from stdin\n");
	fprintf(stderr, "    --stdin-paths\tread file names from stdin\n");
	fprintf(stderr, "    --no-filters\tstore file as is without filters\n");
	fprintf(stderr, "    --literally\t\tjust hash any random garbage to create corrupt objects for debugging Git\n");
	fprintf(stderr, "    --path <file>\tprocess file as it were from this path\n");
	fprintf(stderr, "\n");
	return (0);
}

static int
hash_object_write(uint8_t flags, struct decompressed_object dobject, int objtype)
{
	uint8_t sha[HASH_BIN_SIZE];
	char hex[HASH_SIZE + 1];

	if (flags & CMD_HASH_OBJECT_WRITE)
		loose_write(objtype, dobject.data, dobject.size, sha);
	else
		loose_hash(objtype, dobject.data, dobject.size, sha);
	sha_bin_to_str(sha, hex);
	printf("%s\n", hex);
	return (0);
}

/* Hash the file at path, and write it with -w */
static int
hash_object_file(uint8_t flags, const char *path)
{
	struct decompressed_object dobject;
	struct stat sb;
	int fd, ret;

	fd = open(path, O_RDONLY);
	if (fd == -1) {
		fprintf(stderr, "Unable to open file %s, exiting.\n", path);
		exit(128);
	}

	if (fstat(fd, &sb) != 0) {
		fprintf(stderr, "Unable to fstat(2) %s, exiting.\n", path);
		exit(127);
	}
	dobject.size = sb.st_size;
	if (sb.st_size == 0) {
		/* mmap(2) of a zero-length file fails */
		dobject.data = NULL;
	} else {
		dobject.data = mmap(NULL, sb.st_size, PROT_READ,
		    MAP_PRIVATE, fd, 0);
		if (dobject.data == MAP_FAILED) {
			fprintf(stderr, "Unable to mmap(2) %s, exiting.\n",
			    path);
			exit(127);
		}
	}
	ret = hash_object_write(flags, dobject, OBJ_BLOB);
	if (dobject.data != NULL)
		munmap(dobject.data, sb.st_size);
	close(fd);
	return (ret);
}

int
hash_object_main(int argc, char *argv[])
{
	int ret = 0;
	int ch;
	int8_t flags = 0;

	argc--; argv++;

	while((ch = getopt_long(argc, argv, "wt:", long_options, NULL)) != -1)
		switch(ch) {
		case 'w':
			flags |= CMD_HASH_OBJECT_WRITE;
			break;
		case 1:
			flags |= CMD_HASH_OBJECT_STDIN;
			break;
		default:
			printf("Currently not implemented\n");
			hash_object_usage(0);
			return (-1);
		}
	argc -= optind;
	argv += optind;

	/* Only writing an object needs a repository */
	if (git_repository_path() != 0 && (flags & CMD_HASH_OBJECT_WRITE)) {
		fprintf(stderr, "fatal: not a git repository (or any of the parent directories): .git\n");
		exit(128);
	}

	if (flags & CMD_HASH_OBJECT_STDIN) {
		printf("stdin, currently unimplemented, exiting.\n");
		exit(EXIT_INVALID_COMMAND);
	}

	for (int i = 0; i < argc; i++)
		ret = hash_object_file(flags, argv[i]);

	return (ret);
}
