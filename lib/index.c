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
#include <sys/stat.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <errno.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "common.h"
#include "index.h"

/* Write and update the SHA Context */
void
write_sha(SHA1_CTX *ctx, int fd, void *data, int len)
{
	write(fd, data, len);
	SHA1_Update(ctx, data, len);
}

/*
 * Everything in the TREE extension comes from the index file, which may be
 * damaged or crafted: every read below stays within [*offset, end).
 */
static _Noreturn void
tree_corrupt(void)
{
	fprintf(stderr, "fatal: index file corrupt (TREE)\n");
	exit(128);
}

/*
 * Reads a decimal count followed by the byte term, as git writes them,
 * and moves *offset past both. Only an entry count may be -1.
 */
static int
tree_count(const unsigned char *indexmap, off_t *offset, off_t end,
    char term, bool allow_minus_one)
{
	off_t p = *offset;
	bool negative = false;
	long value = 0;

	if (p < end && indexmap[p] == '-') {
		negative = true;
		p++;
	}
	if (p >= end || indexmap[p] < '0' || indexmap[p] > '9')
		tree_corrupt();
	while (p < end && indexmap[p] >= '0' && indexmap[p] <= '9') {
		value = value * 10 + (indexmap[p] - '0');
		if (value > INT_MAX)
			tree_corrupt();
		p++;
	}
	if (p >= end || indexmap[p] != term)
		tree_corrupt();
	if (negative) {
		if (!allow_minus_one || value != 1)
			tree_corrupt();
		value = -1;
	}
	*offset = p + 1;
	return ((int)value);
}

/*
 * Description: Captures the cache tree data
 * The data runs from *offset to end, starting right after the root entry's
 * empty path and its NUL. Each entry is "<entries> <subtrees>\n" and, unless
 * <entries> is -1 (an invalidated entry), a 20-byte sha; each subtree entry
 * is preceded by its path and a NUL.
 * ToFree: Requires treeleaf->subtree to be freed
 */
static struct treeleaf *
tree_entry(unsigned char *indexmap, off_t *offset, off_t end, int ext_size)
{
	struct treeleaf *treeleaf;
	unsigned char *nul;
	struct subtree *grown;
	long max_trees;
	int entry_count, trees;
	int s;

#define TREE_NEED(n) do {						\
	if (*offset + (off_t)(n) > end)					\
		tree_corrupt();						\
} while (0)

	/*
	 * The smallest subtree entry, "\0" "0 0\n", is 5 bytes: there cannot
	 * be more subtrees than that allows. This bounds every allocation
	 * below by the size of the extension and keeps the counts from
	 * overflowing.
	 */
	max_trees = (end - *offset) / 5;

	treeleaf = malloc(sizeof(struct treeleaf));
	if (treeleaf == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}

	treeleaf->ext_size = ext_size;
	entry_count = tree_count(indexmap, offset, end, ' ', true);
	trees = tree_count(indexmap, offset, end, '\n', false);
	if (trees > max_trees)
		tree_corrupt();

	/* Assign values to treeleaf */
	treeleaf->entry_count = entry_count;
	treeleaf->local_tree_count = trees;

	if (entry_count >= 0) {
		TREE_NEED(HASH_SIZE/2);
		memcpy(treeleaf->sha, indexmap + *offset, HASH_SIZE/2);
		/* Skip past the SHA value */
		*offset = *offset + HASH_SIZE/2;
	} else
		memset(treeleaf->sha, 0, sizeof(treeleaf->sha));

	/*
	 * This part captures the number of subtree data
	 * The treecache is catured as treeleaf->local_tree_count. However,
	 * the number of entries in the index file can be more due to the cache
	 * also listing subtrees of the trees. Therefore, the number is, very
	 * unfortunately, realloc()'ed in the loop.
	 */
	treeleaf->subtree = malloc(sizeof(struct subtree) * (trees > 0 ? trees : 1));
	if (treeleaf->subtree == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	for(s=0;s<trees;s++){
		TREE_NEED(1);
		nul = memchr(indexmap + *offset, '\0', end - *offset);
		if (nul == NULL)
			tree_corrupt();
		/* A path that does not fit would be written back truncated */
		if (nul - (indexmap + *offset) >= PATH_MAX)
			tree_corrupt();
		memcpy(treeleaf->subtree[s].path, indexmap + *offset,
		    nul - (indexmap + *offset) + 1);
		*offset = nul - indexmap + 1;

		treeleaf->subtree[s].entries = tree_count(indexmap, offset, end,
		    ' ', true);
		treeleaf->subtree[s].sub_count = tree_count(indexmap, offset,
		    end, '\n', false);

		/* Is this the best approach? The size of the trees grows */
		if (treeleaf->subtree[s].sub_count > 0) {
			/* Both are at most max_trees: the sum cannot overflow */
			if ((long)trees + treeleaf->subtree[s].sub_count > max_trees)
				tree_corrupt();
			trees+=treeleaf->subtree[s].sub_count;
			grown = realloc(treeleaf->subtree, sizeof(struct subtree) * trees);
			if (grown == NULL) {
				fprintf(stderr, "Unable to allocate memory\n");
				exit(ENOMEM);
			}
			treeleaf->subtree = grown;
		}

		if (treeleaf->subtree[s].entries >= 0) {
			TREE_NEED(HASH_SIZE/2);
			memcpy(treeleaf->subtree[s].sha, indexmap + *offset, HASH_SIZE/2);
			*offset = *offset + HASH_SIZE/2;
		} else
			memset(treeleaf->subtree[s].sha, 0, HASH_SIZE/2);
	}
#undef TREE_NEED

	/* Assign the total number of subtrees in the cache */
	treeleaf->total_tree_count = trees;

	return (treeleaf);
}

/*
 * Reads the index entries, which start at *offset and must end before end.
 * Must free: dircleaf
 */
static struct dircleaf *
read_dirc(unsigned char *indexmap, off_t *offset, off_t end, int entries)
{
	struct dircleaf *dircleaf;
	struct dircentry *dircentry;
	struct dircextentry *dircextentry;
	const char *name;
	size_t namelen, entsize;

	dircleaf = calloc(entries > 0 ? entries : 1, sizeof(struct dircleaf));
	if (dircleaf == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}

	for(int i=0;i<entries;i++) {
		if (*offset + DIRCENTRYSIZE - 8 > end)
			goto corrupt;
		dircentry = (struct dircentry *)((char *)indexmap + *offset);
		if (ntohs(dircentry->flags) & DIRC_EXT_FLAG) {
			dircextentry = (struct dircextentry *)((char *)indexmap + *offset);
			name = dircextentry->name;
			entsize = DIRCEXTENTRYSIZE;
			dircleaf[i].isextended = true;
			dircleaf[i].flags2 = ntohs(dircextentry->flags2);
		}
		else {
			name = dircentry->name;
			entsize = DIRCENTRYSIZE;
			dircleaf[i].isextended = false;
		}
		/* The name is NUL-padded to a multiple of 8 bytes */
		if (name >= (const char *)indexmap + end)
			goto corrupt;
		namelen = strnlen(name, (const char *)indexmap + end - name);
		entsize = (entsize + namelen) & ~0x7;
		if (*offset + (off_t)entsize > end)
			goto corrupt;
		strlcpy(dircleaf[i].name, name, MIN(namelen + 1, PATH_MAX));
		*offset += entsize;

		dircleaf[i].ctime_sec = ntohl(dircentry->ctime_sec);
		dircleaf[i].ctime_nsec = ntohl(dircentry->ctime_nsec);
		dircleaf[i].mtime_sec = ntohl(dircentry->mtime_sec);
		dircleaf[i].mtime_nsec = ntohl(dircentry->mtime_nsec);
		dircleaf[i].dev = ntohl(dircentry->dev);
		dircleaf[i].ino = ntohl(dircentry->ino);
		dircleaf[i].mode = ntohl(dircentry->mode);
		dircleaf[i].uid = ntohl(dircentry->uid);
		dircleaf[i].gid = ntohl(dircentry->gid);
		dircleaf[i].size = ntohl(dircentry->size);
		memcpy(dircleaf[i].sha, dircentry->sha, 20);
		dircleaf[i].flags = ntohs(dircentry->flags);
	}

	return (dircleaf);

corrupt:
	fprintf(stderr, "fatal: index file corrupt (entries)\n");
	exit(128);
}

/*
 * Description: Reads and index file and stores the result in the
 * struct indextree.
 * Arguments: 1. indextree must be pre-allocated
 *            2. indexmap is a buffer to the index file, typically an
 *               mmap(2) of the file
 *            3. indexsize is the size of the index file
 */
void
index_parse(struct indextree *indextree, unsigned char *indexmap, off_t indexsize)
{
	struct indexhdr *indexhdr;
	off_t offset = 0;
	off_t end, data;
	uint32_t extsize;

	/* Header, and the trailing checksum of the index */
	if (indexsize < (off_t)sizeof(struct indexhdr) + HASH_SIZE/2) {
		fprintf(stderr, "fatal: index file smaller than expected\n");
		exit(128);
	}
	end = indexsize - HASH_SIZE/2;

	indexhdr = (struct indexhdr *)((char *)indexmap + offset);
	if (memcmp(indexhdr->sig, "DIRC", 4)) {
		fprintf(stderr, "fatal: index file has a bad signature\n");
		exit(128);
	}
	indextree->version = ntohl(indexhdr->version);
	indextree->entries = ntohl(indexhdr->entries);
	if (indextree->version != 2 && indextree->version != 3) {
		fprintf(stderr, "fatal: index file version %d is not supported\n",
		    indextree->version);
		exit(128);
	}

	offset += sizeof(struct indexhdr);
	indextree->dircleaf = read_dirc(indexmap, &offset, end, indextree->entries);
	indextree->treeleaf = NULL;

	/* Extensions: 4-byte signature, 4-byte size, then the data */
	while (offset + 8 <= end) {
		const char *sig = (const char *)indexmap + offset;

		memcpy(&extsize, indexmap + offset + 4, 4);
		extsize = ntohl(extsize);
		data = offset + 8;
		if (extsize > (uint32_t)(end - data)) {
			fprintf(stderr, "fatal: index file corrupt (extension size)\n");
			exit(128);
		}

		if (!memcmp(sig, "TREE", 4)) {
			off_t t = data + 1; /* Skip the root's empty path and NUL */

			if (extsize < 1 || indexmap[data] != '\0')
				tree_corrupt();

			indextree->treeleaf = tree_entry(indexmap, &t,
			    data + extsize, extsize);
		} else if (sig[0] < 'A' || sig[0] > 'Z') {
			/* Extensions starting with A-Z are optional, others are not */
			fprintf(stderr, "fatal: index uses %.4s extension, which "
			    "ogit does not understand\n", sig);
			exit(128);
		}

		offset = data + extsize;
	}
}

/*
 * Writes the tree cache portion of the index file
 * Requires a populated indextree and index file descriptor
 * ToFree; Nothing
 */
static void
write_tree(SHA1_CTX *indexctx, struct indextree *indextree, int indexfd)
{
	int x;
	char tmp[100];
	struct treeleaf *treeleaf = indextree->treeleaf;

	write_sha(indexctx, indexfd, "TREE", 4);

	x = htonl(treeleaf->ext_size);
	write_sha(indexctx, indexfd, &x, 4);

	write_sha(indexctx, indexfd, "\x00", 1);
	x = snprintf(tmp, 100, "%u %u\n", treeleaf->entry_count, treeleaf->local_tree_count);
	write_sha(indexctx, indexfd, tmp, x);

	write_sha(indexctx, indexfd, treeleaf->sha, HASH_SIZE/2);

	for(int s = 0;s<treeleaf->total_tree_count;s++) {
		/* Write the path directly, it may be longer than tmp */
		write_sha(indexctx, indexfd, treeleaf->subtree[s].path,
		    strlen(treeleaf->subtree[s].path));
		write_sha(indexctx, indexfd, "\x00", 1);
		x = snprintf(tmp, 100, "%u %u\n", treeleaf->subtree[s].entries, treeleaf->subtree[s].sub_count);
		write_sha(indexctx, indexfd, tmp, x);
		write_sha(indexctx, indexfd, treeleaf->subtree[s].sha, HASH_SIZE/2);
	}
}

/*
 * Writes the index file
 * Requires a populated indextree and index file descriptor
 * ToFree: Nothing
 */
void
index_write(struct indextree *indextree, int indexfd)
{
	struct dircleaf *dircleaf = indextree->dircleaf;
	SHA1_CTX indexctx;
	uint8_t sha[20];
	uint32_t convert;
	char null = 0x00;
	int padding;
	uint32_t fourbyte;
	uint16_t twobyte;
	uint8_t onebyte;

	SHA1_Init(&indexctx);

	/* DIRC signature */
	write_sha(&indexctx, indexfd, "DIRC", 4);
	/* Write version */
	convert = htonl(indextree->version);
	write_sha(&indexctx, indexfd, &convert, 4);
	/* Write version */
	convert = htonl(indextree->entries);
	write_sha(&indexctx, indexfd, &convert, 4);

	for(int i=0;i<indextree->entries;i++) {
		fourbyte = htonl(dircleaf[i].ctime_sec);
		write_sha(&indexctx, indexfd, &fourbyte, 4);

		fourbyte = htonl(dircleaf[i].ctime_nsec);
		write_sha(&indexctx, indexfd, &fourbyte, 4);

		fourbyte = htonl(dircleaf[i].mtime_sec);
		write_sha(&indexctx, indexfd, &fourbyte, 4);

		fourbyte = htonl(dircleaf[i].mtime_nsec);
		write_sha(&indexctx, indexfd, &fourbyte, 4);

		fourbyte = htonl(dircleaf[i].dev);
		write_sha(&indexctx, indexfd, &fourbyte, 4);

		fourbyte = htonl(dircleaf[i].ino);
		write_sha(&indexctx, indexfd, &fourbyte, 4);

		fourbyte = htonl(dircleaf[i].mode);
		write_sha(&indexctx, indexfd, &fourbyte, 4);

		fourbyte = htonl(dircleaf[i].uid);
		write_sha(&indexctx, indexfd, &fourbyte, 4);

		fourbyte = htonl(dircleaf[i].gid);
		write_sha(&indexctx, indexfd, &fourbyte, 4);

		fourbyte = htonl(dircleaf[i].size);
		write_sha(&indexctx, indexfd, &fourbyte, 4);

		for(int v=0;v<HASH_SIZE/2;v++){
			onebyte = (dircleaf[i].sha[v] << 4) | (dircleaf[i].sha[v] >> 4);
			write_sha(&indexctx, indexfd, &onebyte, 1);
		}
		/* The low 12 bits of the flags hold the name length, capped at 0xfff */
		twobyte = MIN(strlen(dircleaf[i].name), 0xfff);
		twobyte = htons(twobyte);
		write_sha(&indexctx, indexfd, &twobyte, 2);

		write_sha(&indexctx, indexfd, &dircleaf[i].name, strlen(dircleaf[i].name));

		/*
		 * This determines how much null character padding to add after the filename
		 * Another possible function:
		 * padding = 8 - ((strlen(dircleaf[i].name) + 6) % 8);
		 */
		padding = (0x7 & ~(strlen(dircleaf[i].name) - 2)) + 1;

		for(int z=0;z<padding;z++)
			write_sha(&indexctx, indexfd, &null, 1);
	}

	if (indextree->treeleaf)
		write_tree(&indexctx, indextree, indexfd);

	/* Write the trailing SHA */
	SHA1_Final((unsigned char *)sha, &indexctx);
	write(indexfd, sha, HASH_SIZE/2);
}

static _Noreturn void
index_path_too_long(const char *path)
{
	fprintf(stderr, "fatal: path too long: %s\n", path);
	exit(128);
}

void
index_generate_indextree(char *mode, uint8_t type, char *sha, char *filename, void *arg)
{
	struct indexpath *indexpath = arg;
	struct indextree *indextree = indexpath->indextree;
	char *path = indexpath->path;
	char *fn = path + strlen(path);
	/* path points into fullpath, a PATH_MAX buffer: only this much is left */
	size_t room = PATH_MAX - (path - indexpath->fullpath);

	if (type == OBJ_TREE) {
		if (strlcat(path, filename, room) >= room ||
		    strlcat(path, "/", room) >= room)
			index_path_too_long(indexpath->fullpath);
		ITERATE_TREE(sha, index_generate_indextree, indexpath);
	}
	else {
		struct dircleaf *curleaf;
		struct stat sb;
		int ret;
		struct dircleaf *grown;

		if (strlcat(path, filename, room) >= room)
			index_path_too_long(indexpath->fullpath);
		/* lstat(2): a symlink's own stat data goes in the index */
		ret = lstat(indexpath->fullpath, &sb);
		if (ret == -1) {
			fprintf(stderr, "Unable to generate index file, %s: %s\n",
			    indexpath->fullpath, strerror(errno));
			exit(128);
		}
		grown = realloc(indextree->dircleaf, sizeof(struct dircleaf) * (indextree->entries+1));
		if (grown == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			exit(ENOMEM);
		}
		indextree->dircleaf = grown;
		curleaf = &indextree->dircleaf[indextree->entries];
		curleaf->isextended = 0;
		curleaf->ctime_sec	= sb.st_ctime;
		curleaf->ctime_nsec 	= sb.st_ctim.tv_nsec;
		curleaf->mtime_sec	= sb.st_mtime;
		curleaf->mtime_nsec	= sb.st_mtim.tv_nsec;
		curleaf->dev		= sb.st_dev;
		curleaf->ino		= sb.st_ino;
		/*
		 * Git only accepts 100644, 100755, 120000 and 160000 here, which
		 * is exactly the mode recorded in the tree. st_mode would carry
		 * the umask and the directory bits of a submodule.
		 */
		curleaf->mode		= strtol(mode, NULL, 8);
		/* A submodule's entry is a directory, git stores no size for it */
		if (curleaf->mode == 0160000)
			sb.st_size = 0;
		curleaf->uid		= sb.st_uid;
		curleaf->gid		= sb.st_gid;
		curleaf->size		= sb.st_size;
		/* SHA assigner would go here */
		curleaf->flags		= 0x0000;
		curleaf->flags2		= 0x0000;

		sha_str_to_bin(sha, curleaf->sha);
		strlcpy(curleaf->name, path, PATH_MAX);

		indextree->entries++;
	}
	*fn = '\0';
}

/*
 * This function recursively iterates through a TREE to produce the data
 * necessary to write the index.
 * ToFree after function: treeleaf->subtree
 */
void
index_generate_treedata(char *mode, uint8_t type, char *sha, char *filename, void *arg)
{
	struct indexpath *indexpath = arg;
	struct indextree *indextree = indexpath->indextree;
	struct treeleaf *treeleaf = indextree->treeleaf;
	struct subtree *next_tree;

	if (type == OBJ_TREE) {
		int local_position, next_position;

		local_position = indexpath->current_position;
		struct subtree *grown;

		treeleaf->total_tree_count++;
		grown = realloc(treeleaf->subtree,
		    sizeof(struct subtree)*(treeleaf->total_tree_count));
		if (grown == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			exit(ENOMEM);
		}
		treeleaf->subtree = grown;
		next_tree=&treeleaf->subtree[treeleaf->total_tree_count-1];
		next_tree->entries=0;
		next_tree->sub_count=0;
		sha_str_to_bin_network(sha, next_tree->sha);
		strlcpy(next_tree->path, filename, PATH_MAX);

		indexpath->current_position = next_position = treeleaf->total_tree_count;
		/* Position 0 is the root, counted in local_tree_count below */
		if (local_position > 0)
			treeleaf->subtree[local_position-1].sub_count++;
		ITERATE_TREE(sha, index_generate_treedata, indexpath);
		indexpath->current_position = local_position;

		if (local_position > 0)
			treeleaf->subtree[local_position-1].entries += treeleaf->subtree[next_position-1].entries;
		else
			treeleaf->local_tree_count++;
	}
	else {
		treeleaf->entry_count++;
		if (indexpath->current_position > 0) {
			next_tree = &treeleaf->subtree[indexpath->current_position-1];
			next_tree->entries++;
		}
	}
}

/*
 * Calculate the size of the tree extension
 * The TREE header size is calculated with two parts.
 * 1. The main tree part:
 *    - The initial NULL char (1 byte)
 *    - The length of the entry_count in ASCII (variable size)
 *    - The space character (1 byte)
 *    - The length of the total_tree_count in ASCII (variable size)
 *    - The newline char (1 byte)
 *    - The SHA in bin format (20 bytes)
 * 2. The subtree sections:
 *    - The size of the tree name (variable size)
 *    - The closing NULL character (1 byte)
 *    - The size of the entries in ASCII (variable size)
 *    - The space character (1 byte)
 *    - The size of the subtrees in ASCII (variable size)
 *    - The newline char (1 byte)
 *    - The SHA in bin format (20 bytes)
 * I slightly rearranged these additions out of order, but the sum is the same
 * */
void
index_calculate_tree_ext_size(struct treeleaf *treeleaf)
{
	treeleaf->ext_size += count_digits(treeleaf->entry_count) + count_digits(treeleaf->total_tree_count);
	treeleaf->ext_size += EXT_SIZE_FIXED;

	for(int r=0;r<treeleaf->total_tree_count;r++) {
		treeleaf->ext_size += strlen(treeleaf->subtree[r].path);
		treeleaf->ext_size += count_digits(treeleaf->subtree[r].entries);
		treeleaf->ext_size += count_digits(treeleaf->subtree[r].sub_count);
		treeleaf->ext_size += EXT_SIZE_FIXED;
	}
}
