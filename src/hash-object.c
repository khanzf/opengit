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
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <getopt.h>
#include <stdbool.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <zlib.h>
#include "lib/zlib-handler.h"
#include "lib/common.h"
#include "lib/ini.h"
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

/* The temporary object, removed at exit unless renamed into place */
static char hash_object_tmp[PATH_MAX];

static void
hash_object_tmp_cleanup(void)
{
	if (hash_object_tmp[0] != '\0')
		unlink(hash_object_tmp);
	hash_object_tmp[0] = '\0';
}

/* May move this to lib/zlib-handler.[ch] */
static int
add_zlib_content(z_stream *strm, FILE *dest, int flush)
{
	int ret;
	unsigned have;
	Bytef out[CHUNK];

	do {
		strm->avail_out = CHUNK;
		strm->next_out = out;
		ret = deflate(strm, flush);
		assert(ret != Z_STREAM_ERROR);
		have = CHUNK - strm->avail_out;
		if (fwrite(out, 1, have, dest) != have || ferror(dest)) {
			fprintf(stderr, "fatal: unable to write %s: %s\n",
			    hash_object_tmp, strerror(errno));
			(void)deflateEnd(strm);
			exit(128);
		}

	} while(strm->avail_out == 0);
	return ret;
}

static int
hash_object_write(uint8_t flags, struct decompressed_object dobject, int objtype)
{
	int ret;
	int flush;
	int destfd;
	mode_t mask;
	static bool registered;
	size_t used = 0;
	size_t left;
	FILE *dest;
	char checksum[HEX_DIGEST_LENGTH];
	char tpath[PATH_MAX];
	char objpath[PATH_MAX];
	SHA1_CTX context;
	Bytef in[CHUNK];
	z_stream strm;

	strm.avail_in = snprintf((char*)in, CHUNK, "%s %ld", object_name[objtype], dobject.size) + 1;
	SHA1_Init(&context);
	SHA1_Update(&context, in, strm.avail_in);

	if (flags & CMD_HASH_OBJECT_WRITE) {
		strm.next_in = in;
		strlcpy(tpath, dotgitpath, PATH_MAX);
		strlcat(tpath, "/objects/tmp_obj_XXXXXX", PATH_MAX);

		strm.zalloc = Z_NULL;
		strm.zfree = Z_NULL;
		strm.opaque = Z_NULL;
		ret = deflateInit(&strm, Z_BEST_SPEED);
		if (ret != Z_OK) {
			fprintf(stderr, "Unable to initiate zlib object, exiting.\n");
			exit(ret);
		}

		destfd = mkstemp(tpath);
		if (destfd == -1) {
			fprintf(stderr, "Unable to temporary file %s, exiting.\n", tpath);
			exit(128);
		}
		strlcpy(hash_object_tmp, tpath, sizeof(hash_object_tmp));
		if (!registered) {
			atexit(hash_object_tmp_cleanup);
			registered = true;
		}

		/* Make it read-only less the umask, as git does */
		mask = umask(0);
		umask(mask);
		if (fchmod(destfd, 0444 & ~mask) != 0) {
			fprintf(stderr, "fatal: unable to set permissions on "
			    "%s: %s\n", tpath, strerror(errno));
			exit(128);
		}
		dest = fdopen(destfd, "w");
		if (dest == NULL) {
			fprintf(stderr, "Unable to fdopen() file, exiting.\n");
			exit(128);
		}
		add_zlib_content(&strm, dest, Z_NO_FLUSH);
	}

	do {
		left = dobject.size - used;
		strm.next_in = dobject.data + used;
		if (left > CHUNK) {
			strm.avail_in = CHUNK;
			flush = Z_NO_FLUSH;
		} else {
			strm.avail_in = left;
			flush = Z_FINISH;
		}
		SHA1_Update(&context, dobject.data + used, strm.avail_in);
		used += strm.avail_in;

		if (flags & CMD_HASH_OBJECT_WRITE)
			ret = add_zlib_content(&strm, dest, flush);
	} while (flush != Z_FINISH);

	SHA1_End(&context, checksum);

	if (flags & CMD_HASH_OBJECT_WRITE) {
		assert(ret == Z_STREAM_END);
		(void)deflateEnd(&strm);
		/* Sync the object to disk before it is renamed into place */
		if (fflush(dest) != 0 || fsync(fileno(dest)) != 0) {
			fprintf(stderr, "fatal: unable to write %s: %s\n",
			    tpath, strerror(errno));
			fclose(dest);
			exit(128);
		}
		/* Flush and close the object before it is renamed into place */
		if (fclose(dest) != 0) {
			fprintf(stderr, "Unable to write %s, exiting.\n", tpath);
			exit(127);
		}

		/* Build the object directory prefix */
		snprintf(objpath, PATH_MAX, "%s/objects/%c%c/", dotgitpath,
		    checksum[0], checksum[1]);
		if (mkdir(objpath, 0755) != 0 && errno != EEXIST) {
			fprintf(stderr, "fatal: unable to create directory "
			    "%s: %s\n", objpath, strerror(errno));
			exit(128);
		}

		/* Add the rest of the checksum path */
		strlcat(objpath+3, checksum+2, sizeof(objpath)-3);
		if (rename(tpath, objpath) != 0) {
			fprintf(stderr, "fatal: unable to write file %s: %s\n",
			    objpath, strerror(errno));
			exit(128);
		}
		hash_object_tmp[0] = '\0';
	}

	printf("%s\n", checksum);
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
