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
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "common.h"
#include "index.h"
#include "tree.h"

static void	index_calculate_tree_ext_size(struct treeleaf *treeleaf);
static void	index_write(struct indextree *indextree, int indexfd);

/* Write all of data or die */
static void
index_write_all(int fd, const void *data, size_t len)
{
	const char *cursor = data;
	size_t done = 0;
	ssize_t nwritten;

	while (done < len) {
		nwritten = write(fd, cursor + done, len - done);
		if (nwritten == -1 && errno == EINTR)
			continue;
		if (nwritten <= 0) {
			fprintf(stderr, "fatal: unable to write index file: %s\n",
			    nwritten == -1 ? strerror(errno) : "short write");
			exit(128);
		}
		done += nwritten;
	}
}

/* Index bytes waiting to be written, so each field is not a write(2) */
static unsigned char	index_wbuf[65536];
static size_t		index_wbuf_len;

static void
index_write_flush(int fd)
{
	index_write_all(fd, index_wbuf, index_wbuf_len);
	index_wbuf_len = 0;
}

/* Write and update the SHA Context */
static void
write_sha(SHA1_CTX *ctx, int fd, const void *data, size_t len)
{
	SHA1_Update(ctx, data, len);
	if (index_wbuf_len + len > sizeof(index_wbuf))
		index_write_flush(fd);
	if (len > sizeof(index_wbuf)) {
		index_write_all(fd, data, len);
		return;
	}
	memcpy(index_wbuf + index_wbuf_len, data, len);
	index_wbuf_len += len;
}

/* The TREE extension may be crafted: reads stay within [*offset, end) */
static _Noreturn void
index_tree_corrupt(void)
{
	fprintf(stderr, "fatal: index file corrupt (TREE)\n");
	exit(128);
}

/* Read a decimal count and the byte term. Only entry counts may be -1 */
static int
index_tree_count(const unsigned char *indexmap, off_t *offset, off_t end,
    char term, bool allow_minus_one)
{
	off_t pos = *offset;
	bool negative = false;
	long value = 0;

	if (pos < end && indexmap[pos] == '-') {
		negative = true;
		pos++;
	}
	if (pos >= end || indexmap[pos] < '0' || indexmap[pos] > '9')
		index_tree_corrupt();
	while (pos < end && indexmap[pos] >= '0' && indexmap[pos] <= '9') {
		value = (value * 10) + (indexmap[pos] - '0');
		if (value > INT_MAX)
			index_tree_corrupt();
		pos++;
	}
	if (pos >= end || indexmap[pos] != term)
		index_tree_corrupt();
	if (negative) {
		if (!allow_minus_one || value != 1)
			index_tree_corrupt();
		value = -1;
	}
	*offset = pos + 1;
	return ((int)value);
}

/*
 * Description: Captures the cache tree data
 * The data runs from *offset to end, starting right after the root entry's
 * empty path and its NUL. Each entry is "<entries> <subtrees>\n" and, unless
 * <entries> is -1 (an invalidated entry), a 20-byte sha. Each subtree entry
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
		index_tree_corrupt();					\
} while (0)

	/* Each subtree entry is at least 5 bytes, which bounds the count */
	max_trees = (end - *offset) / 5;

	treeleaf = malloc(sizeof(struct treeleaf));
	if (treeleaf == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}

	treeleaf->ext_size = ext_size;
	entry_count = index_tree_count(indexmap, offset, end, ' ', true);
	trees = index_tree_count(indexmap, offset, end, '\n', false);
	if (trees > max_trees)
		index_tree_corrupt();

	/* Assign values to treeleaf */
	treeleaf->entry_count = entry_count;
	treeleaf->local_tree_count = trees;

	if (entry_count >= 0) {
		TREE_NEED(HASH_BIN_SIZE);
		memcpy(treeleaf->sha, indexmap + *offset, HASH_BIN_SIZE);
		/* Skip past the SHA value */
		*offset = *offset + HASH_BIN_SIZE;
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
			index_tree_corrupt();
		/* A path that does not fit would be written back truncated */
		if (nul - (indexmap + *offset) >= PATH_MAX)
			index_tree_corrupt();
		memcpy(treeleaf->subtree[s].path, indexmap + *offset,
		    nul - (indexmap + *offset) + 1);
		*offset = nul - indexmap + 1;

		treeleaf->subtree[s].entries = index_tree_count(indexmap,
		    offset, end, ' ', true);
		treeleaf->subtree[s].sub_count = index_tree_count(indexmap,
		    offset, end, '\n', false);

		/* Is this the best approach? The size of the trees grows */
		if (treeleaf->subtree[s].sub_count > 0) {
			/* Both are at most max_trees: the sum cannot overflow */
			if ((long)trees + treeleaf->subtree[s].sub_count > max_trees)
				index_tree_corrupt();
			trees+=treeleaf->subtree[s].sub_count;
			grown = realloc(treeleaf->subtree, sizeof(struct subtree) * trees);
			if (grown == NULL) {
				fprintf(stderr, "Unable to allocate memory\n");
				exit(ENOMEM);
			}
			treeleaf->subtree = grown;
		}

		if (treeleaf->subtree[s].entries >= 0) {
			TREE_NEED(HASH_BIN_SIZE);
			memcpy(treeleaf->subtree[s].sha, indexmap + *offset, HASH_BIN_SIZE);
			*offset = *offset + HASH_BIN_SIZE;
		} else
			memset(treeleaf->subtree[s].sha, 0, HASH_BIN_SIZE);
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
		memcpy(dircleaf[i].sha, dircentry->sha, HASH_BIN_SIZE);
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
	if (indexsize < (off_t)sizeof(struct indexhdr) + HASH_BIN_SIZE) {
		fprintf(stderr, "fatal: index file smaller than expected\n");
		exit(128);
	}
	end = indexsize - HASH_BIN_SIZE;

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
			off_t pos = data + 1; /* Skip the root's empty path and NUL */

			if (extsize < 1 || indexmap[data] != '\0')
				index_tree_corrupt();

			indextree->treeleaf = tree_entry(indexmap, &pos,
			    data + extsize, extsize);
		} else if (sig[0] < 'A' || sig[0] > 'Z') {
			/* Extensions starting with A-Z are optional, others are not */
			char name[5];

			memcpy(name, sig, 4);
			name[4] = '\0';
			fprintf(stderr, "fatal: index uses %s extension, which "
			    "ogit does not understand\n",
			    common_quote_path(name));
			exit(128);
		}

		offset = data + extsize;
	}
}

/* The held index.lock, removed at exit unless committed */
static char index_lock_path[PATH_MAX];
/* The process that took the lock, the only one that may remove it */
static pid_t index_lock_owner = -1;

static void
index_lock_cleanup(void)
{
	/* A forked child exiting must not take its parent's lock away */
	if (getpid() != index_lock_owner)
		return;
	if (index_lock_path[0] != '\0')
		unlink(index_lock_path);
	index_lock_path[0] = '\0';
}

/*
 * Take .git/index.lock, as git does before it changes the index or the
 * work tree. Print git's error, as fatal or not, and return -1 if it is
 * held.
 */
int
index_lock(bool fatal)
{
	static bool registered;
	const char *level = fatal ? "fatal" : "error";
	char path[PATH_MAX];
	int fd;

	snprintf(path, sizeof(path), "%s/index.lock", dotgitpath);
	fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
	    0666);
	if (fd == -1) {
		if (errno == EEXIST)
			fprintf(stderr, "%s: Unable to create '%s': File "
			    "exists.\n\nAnother git process seems to be "
			    "running in this repository, or the lock file may "
			    "be stale\n", level, path);
		else
			fprintf(stderr, "%s: Unable to create '%s': %s\n",
			    level, path, strerror(errno));
		return (-1);
	}
	strlcpy(index_lock_path, path, sizeof(index_lock_path));
	index_lock_owner = getpid();
	if (!registered) {
		atexit(index_lock_cleanup);
		registered = true;
	}
	return (fd);
}

/* Give up the lock taken by index_lock, leaving the index as it was */
void
index_unlock(int fd)
{
	close(fd);
	index_lock_cleanup();
}

/* Write the index to the lock taken by index_lock, then put it in place */
void
index_commit(struct indextree *indextree, int fd)
{
	char path[PATH_MAX];

	index_write(indextree, fd);
	if (fsync(fd) != 0 || close(fd) != 0) {
		fprintf(stderr, "fatal: unable to write %s: %s\n",
		    index_lock_path, strerror(errno));
		exit(128);
	}
	snprintf(path, sizeof(path), "%s/index", dotgitpath);
	if (rename(index_lock_path, path) != 0) {
		fprintf(stderr, "fatal: unable to write %s: %s\n", path,
		    strerror(errno));
		exit(128);
	}
	index_lock_path[0] = '\0';
}

/*
 * Whether the stat data the index keeps says the file is unchanged. A file
 * changed in the same instant the index was written, at index_time, cannot
 * be trusted. Without index_time nothing can.
 */
bool
index_stat_clean(const struct dircleaf *leaf, const struct stat *st,
    const struct timespec *index_time)
{
	if (leaf->mtime_sec != (uint32_t)st->st_mtim.tv_sec ||
	    leaf->mtime_nsec != (uint32_t)st->st_mtim.tv_nsec ||
	    leaf->ctime_sec != (uint32_t)st->st_ctim.tv_sec ||
	    leaf->ctime_nsec != (uint32_t)st->st_ctim.tv_nsec ||
	    leaf->ino != (uint32_t)st->st_ino ||
	    leaf->uid != (uint32_t)st->st_uid ||
	    leaf->gid != (uint32_t)st->st_gid ||
	    leaf->size != (uint32_t)st->st_size)
		return (false);
	if (index_time == NULL)
		return (false);
	return (leaf->mtime_sec < (uint32_t)index_time->tv_sec ||
	    (leaf->mtime_sec == (uint32_t)index_time->tv_sec &&
	    leaf->mtime_nsec < (uint32_t)index_time->tv_nsec));
}

/*
 * Whether the stat data says the file is the one the entry was made from.
 * Times count to the second and dev not at all, as git is built by default.
 */
bool
index_stat_match(const struct dircleaf *leaf, const struct stat *st,
    bool filemode)
{
	if (leaf->mode == TREE_MODE_LINK ? !S_ISLNK(st->st_mode) :
	    !S_ISREG(st->st_mode))
		return (false);
	if (filemode && leaf->mode != TREE_MODE_LINK &&
	    ((st->st_mode & S_IXUSR) != 0) != (leaf->mode == TREE_MODE_EXEC))
		return (false);
	return (leaf->mtime_sec == (uint32_t)st->st_mtim.tv_sec &&
	    leaf->ctime_sec == (uint32_t)st->st_ctim.tv_sec &&
	    leaf->ino == (uint32_t)st->st_ino &&
	    leaf->uid == (uint32_t)st->st_uid &&
	    leaf->gid == (uint32_t)st->st_gid &&
	    leaf->size == (uint32_t)st->st_size);
}

/* Fill in an entry's stat data, as git keeps it to spot changed files */
void
index_set_stat(struct dircleaf *leaf, const struct stat *st)
{
	leaf->ctime_sec = st->st_ctim.tv_sec;
	leaf->ctime_nsec = st->st_ctim.tv_nsec;
	leaf->mtime_sec = st->st_mtim.tv_sec;
	leaf->mtime_nsec = st->st_mtim.tv_nsec;
	leaf->dev = st->st_dev;
	leaf->ino = st->st_ino;
	leaf->uid = st->st_uid;
	leaf->gid = st->st_gid;
	/* git keeps the low 32 bits, and no size for a submodule */
	leaf->size = (leaf->mode == 0160000) ? 0 : (uint32_t)st->st_size;
}

static void
index_order_corrupt(void)
{
	fprintf(stderr, "fatal: index file corrupt (order)\n");
	exit(128);
}

/* Read the index, or an empty one if there is none. Free with index_free */
void
index_load(struct indextree *indextree)
{
	char path[PATH_MAX];
	unsigned char *map = NULL;
	struct dircleaf *leaf;
	struct stat sb;
	int fd, cmp;

	memset(indextree, 0, sizeof(*indextree));
	indextree->version = INDEX_VERSION_2;
	snprintf(path, sizeof(path), "%s/index", dotgitpath);
	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd == -1 && errno == ENOENT)
		return;
	if (fd == -1 || fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode)) {
		fprintf(stderr, "fatal: unable to read %s: %s\n", path,
		    fd == -1 ? strerror(errno) : "not a regular file");
		exit(128);
	}
	if (sb.st_size > 0) {
		map = mmap(NULL, sb.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
		if (map == MAP_FAILED) {
			fprintf(stderr, "fatal: unable to map %s: %s\n", path,
			    strerror(errno));
			exit(128);
		}
	}
	close(fd);
	index_parse(indextree, map, sb.st_size);
	if (map != NULL)
		munmap(map, sb.st_size);

	/* Sorted by name, then stage, as index_find needs */
	if (indextree->entries < 0)
		index_order_corrupt();
	for (int i = 0; i < indextree->entries; i++) {
		leaf = &indextree->dircleaf[i];
		/* A name this long may have been cut short */
		if (strlen(leaf->name) >= PATH_MAX - 1)
			index_order_corrupt();
		if (i == 0)
			continue;
		cmp = strcmp(leaf[-1].name, leaf->name);
		if (cmp > 0 || (cmp == 0 &&
		    INDEX_STAGE(&leaf[-1]) >= INDEX_STAGE(leaf)))
			index_order_corrupt();
	}
}

void
index_free(struct indextree *indextree)
{
	free(indextree->dircleaf);
	if (indextree->treeleaf != NULL)
		free(indextree->treeleaf->subtree);
	free(indextree->treeleaf);
	indextree->dircleaf = NULL;
	indextree->treeleaf = NULL;
	indextree->entries = 0;
}

/* The first entry for path, at any stage, or NULL */
struct dircleaf *
index_find(const struct indextree *indextree, const char *path)
{
	int lo = 0, hi = indextree->entries, mid;

	while (lo < hi) {
		mid = lo + ((hi - lo) / 2);
		if (strcmp(indextree->dircleaf[mid].name, path) < 0)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo < indextree->entries &&
	    strcmp(indextree->dircleaf[lo].name, path) == 0)
		return (&indextree->dircleaf[lo]);
	return (NULL);
}

/* Whether any entry is unmerged, at a stage other than 0 */
bool
index_has_unmerged(const struct indextree *indextree)
{
	for (int i = 0; i < indextree->entries; i++)
		if (INDEX_STAGE(&indextree->dircleaf[i]) != 0)
			return (true);
	return (false);
}

/* Write one TREE entry as git does, or only measure it if ctx is NULL */
static size_t
index_tree_entry_out(SHA1_CTX *ctx, int fd, const char *path, int entries,
    int subtrees, const uint8_t *sha)
{
	char counts[32];
	int countslen;

	if (entries < -1 || subtrees < 0) {
		fprintf(stderr, "fatal: ogit: bad cache-tree counts for %s\n",
		    common_quote_path(path));
		exit(128);
	}
	countslen = snprintf(counts, sizeof(counts), "%d %d\n", entries,
	    subtrees);
	if (ctx != NULL) {
		write_sha(ctx, fd, path, strlen(path));
		write_sha(ctx, fd, "", 1);
		write_sha(ctx, fd, counts, countslen);
		if (entries >= 0)
			write_sha(ctx, fd, sha, HASH_BIN_SIZE);
	}
	return (strlen(path) + 1 + countslen +
	    (entries >= 0 ? HASH_BIN_SIZE : 0));
}

/*
 * Writes the tree cache portion of the index file
 * Requires a populated indextree and index file descriptor
 * ToFree; Nothing
 */
static void
write_tree(SHA1_CTX *indexctx, struct indextree *indextree, int indexfd)
{
	uint32_t size;
	struct treeleaf *treeleaf = indextree->treeleaf;

	/* Measured now: the tree data may have changed since it was read */
	index_calculate_tree_ext_size(treeleaf);
	write_sha(indexctx, indexfd, "TREE", 4);

	size = htonl(treeleaf->ext_size);
	write_sha(indexctx, indexfd, &size, 4);

	/* The root's path is empty */
	index_tree_entry_out(indexctx, indexfd, "", treeleaf->entry_count,
	    treeleaf->local_tree_count, treeleaf->sha);
	for (int s = 0; s < treeleaf->total_tree_count; s++)
		index_tree_entry_out(indexctx, indexfd,
		    treeleaf->subtree[s].path, treeleaf->subtree[s].entries,
		    treeleaf->subtree[s].sub_count, treeleaf->subtree[s].sha);
}

/*
 * Writes the index file
 * Requires a populated indextree and index file descriptor
 * ToFree: Nothing
 */
static void
index_write(struct indextree *indextree, int indexfd)
{
	struct dircleaf *dircleaf = indextree->dircleaf;
	SHA1_CTX indexctx;
	uint8_t sha[HASH_BIN_SIZE];
	uint32_t convert;
	char null = 0x00;
	int padding;
	uint32_t fourbyte;
	uint16_t twobyte;

	bool extended = false;
	size_t namelen;

	SHA1_Init(&indexctx);

	/* Version 3 only when an entry has extended flags, as git writes it */
	for (int i = 0; i < indextree->entries; i++)
		if (dircleaf[i].isextended)
			extended = true;
	indextree->version = extended ? 3 : INDEX_VERSION_2;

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

		/* Stored as git stores it: the hash's bytes, in order */
		write_sha(&indexctx, indexfd, dircleaf[i].sha, HASH_BIN_SIZE);
		/*
		 * Keep the assume-valid and stage bits, set the extended bit as
		 * the entry needs it. The low 12 bits hold the name length,
		 * capped at 0xfff.
		 */
		namelen = strlen(dircleaf[i].name);
		twobyte = (dircleaf[i].flags & 0xb000) |
		    (dircleaf[i].isextended ? DIRC_EXT_FLAG : 0) |
		    MIN(namelen, 0xfff);
		twobyte = htons(twobyte);
		write_sha(&indexctx, indexfd, &twobyte, 2);
		if (dircleaf[i].isextended) {
			twobyte = htons(dircleaf[i].flags2);
			write_sha(&indexctx, indexfd, &twobyte, 2);
		}

		write_sha(&indexctx, indexfd, &dircleaf[i].name, namelen);

		/* NUL-pad the entry to a multiple of 8 bytes, at least one NUL */
		padding = 8 - (((dircleaf[i].isextended ? DIRCEXTENTRYSIZE :
		    DIRCENTRYSIZE) - 8 + namelen) % 8);

		for(int z=0;z<padding;z++)
			write_sha(&indexctx, indexfd, &null, 1);
	}

	if (indextree->treeleaf)
		write_tree(&indexctx, indextree, indexfd);

	/* Write the trailing SHA */
	SHA1_Final((unsigned char *)sha, &indexctx);
	index_write_flush(indexfd);
	index_write_all(indexfd, sha, HASH_BIN_SIZE);
}

static _Noreturn void
index_path_too_long(const char *path)
{
	fprintf(stderr, "fatal: path too long: %s\n", common_quote_path(path));
	exit(128);
}

/*
 * Find out where file name should go in an indextree
 * Do a binary search until it finds the path
 */
static int
index_lower_bound(const struct indextree *indextree, const char *name)
{
	int lo = 0, hi = indextree->entries, mid;

	while (lo < hi) {
		mid = lo + ((hi - lo) / 2);
		if (strcmp(indextree->dircleaf[mid].name, name) < 0)
			lo = mid + 1;
		else
			hi = mid;
	}
	return (lo);
}

/* Used to find the location in the treeleaf with a given position offset */
static int
index_tree_skip(const struct treeleaf *treeleaf, int pos)
{
	int child, children;

	if (pos >= treeleaf->total_tree_count)
		return (treeleaf->total_tree_count);
	children = treeleaf->subtree[pos].sub_count;
	pos++;
	/* Skip each child subtree in turn */
	for (child = 0; child < children; child++) {
		if (pos >= treeleaf->total_tree_count)
			break;
		pos = index_tree_skip(treeleaf, pos);
	}
	return (pos);
}

/*
 * Marking the tree entry as -1 means that it is "invalid" per git's
 * documentation I think during the commit process this means those
 * values have to be rebuilt but I have not gotten there yet.
 */
void
index_invalidate(struct indextree *indextree, const char *path)
{
	struct treeleaf *treeleaf = indextree->treeleaf;
	const char *slash;
	size_t len;
	int s = 0, n;

	if (treeleaf == NULL)
		return;
	treeleaf->entry_count = INDEX_TREE_INVALID;
	n = treeleaf->local_tree_count;
	for (slash = strchr(path, '/'); slash != NULL;
	    slash = strchr(path, '/')) {
		len = slash - path;
		/* Look for the directory among the n subtrees from s */
		while (n > 0 && s < treeleaf->total_tree_count) {
			if (strlen(treeleaf->subtree[s].path) == len &&
			    strncmp(treeleaf->subtree[s].path, path, len) == 0)
				break;
			s = index_tree_skip(treeleaf, s);
			n--;
		}
		if (n == 0 || s >= treeleaf->total_tree_count)
			return;
		treeleaf->subtree[s].entries = INDEX_TREE_INVALID;
		n = treeleaf->subtree[s].sub_count;
		s++;
		path = slash + 1;
	}
}

/*
 * This prevents a pretty interesting situation.
 * Imagine if there was a path called "path/file.c" and then in the next commit
 * You created a file (not directory) called "path". This would create an impossible
 * situation where both path/file.c and path would exist, which makes no sense.
 */
static void
index_remove_path(struct indextree *indextree, const char *path, bool under)
{
	char key[PATH_MAX + 1];
	const char *name, *suffix;
	size_t keylen;
	bool match;
	int len, lo, hi;

	/* End with a slash to match only what is inside the directory */
	if (under)
		suffix = "/";
	else
		suffix = "";
	len = snprintf(key, sizeof(key), "%s%s", path, suffix);
	if ((size_t)len >= sizeof(key))
		return;
	keylen = strlen(key);
	lo = index_lower_bound(indextree, key);
	/* Find the end of the run of matching entries, which sort together */
	for (hi = lo; hi < indextree->entries; hi++) {
		name = indextree->dircleaf[hi].name;
		if (under)
			match = strncmp(name, key, keylen) == 0;
		else
			match = strcmp(name, key) == 0;
		if (!match)
			break;
		index_invalidate(indextree, name);
	}
	if (hi == lo)
		return;
	memmove(&indextree->dircleaf[lo], &indextree->dircleaf[hi],
	    (indextree->entries - hi) * sizeof(*indextree->dircleaf));
	indextree->entries -= (hi - lo);
}

/*
 * Remove the same path used for both a directory and filename.
 */
void
index_remove_clashes(struct indextree *indextree, const char *path)
{
	char dir[PATH_MAX];
	const char *slash;

	for (slash = strchr(path, '/'); slash != NULL;
	    slash = strchr(slash + 1, '/')) {
		if ((size_t)(slash - path) >= sizeof(dir))
			return;
		strlcpy(dir, path, (slash - path) + 1);
		index_remove_path(indextree, dir, false);
	}
	index_remove_path(indextree, path, true);
}

/*
 * Find path's entry in the index, adding one if it has none. Return it
 * cleared but for its name, for the caller to fill in
 */
struct dircleaf *
index_add(struct indextree *indextree, const char *path)
{
	struct dircleaf *grown, *leaf;
	int lo = 0, hi = indextree->entries, mid;

	/* Refuse a path too long for an entry's name */
	if (strlen(path) >= PATH_MAX)
		index_path_too_long(path);

	/*
	 * Start from the middle and keep halfing
	 * up or down until we find our path.
	 * Learned this in high school
	 */
	while (lo < hi) {
		mid = lo + ((hi - lo) / 2);
		if (strcmp(indextree->dircleaf[mid].name, path) < 0)
			lo = mid + 1;
		else
			hi = mid;
	}

	/* No entry for path yet, so make room for one at lo */
	if (lo == indextree->entries || strcmp(indextree->dircleaf[lo].name, path) != 0) {
		/* Grow the array by one entry */
		grown = reallocarray(indextree->dircleaf,
		    indextree->entries + 1, sizeof(*grown));
		if (grown == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			exit(ENOMEM);
		}
		indextree->dircleaf = grown;

		/* Move lo and the entries after it up one, to keep the order */
		memmove(&grown[lo + 1], &grown[lo], (indextree->entries - lo) * sizeof(*grown));
		indextree->entries++;
	}

	/* Clear the entry, whether new or old, and give it the name */
	leaf = &indextree->dircleaf[lo];
	memset(leaf, 0, sizeof(*leaf));
	strlcpy(leaf->name, path, sizeof(leaf->name));
	return (leaf);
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
		ret = lstat(indexpath->fullpath, &sb);
		if (ret == -1) {
			const char *why = strerror(errno);

			fprintf(stderr, "Unable to generate index file, %s: %s\n",
			    common_quote_path(indexpath->fullpath), why);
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
		/* Use the tree's mode: st_mode would add the umask */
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

		sha_str_to_bin_network(sha, curleaf->sha);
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
 * Calculates the size of the TREE extension: the root's entry (with an
 * empty path) and each subtree's, measured by index_tree_entry_out(), which
 * write_tree() then writes.
 */
static void
index_calculate_tree_ext_size(struct treeleaf *treeleaf)
{
	size_t size;

	size = index_tree_entry_out(NULL, -1, "", treeleaf->entry_count,
	    treeleaf->local_tree_count, treeleaf->sha);
	for (int r = 0; r < treeleaf->total_tree_count; r++)
		size += index_tree_entry_out(NULL, -1,
		    treeleaf->subtree[r].path, treeleaf->subtree[r].entries,
		    treeleaf->subtree[r].sub_count, treeleaf->subtree[r].sha);
	if (size > INT32_MAX) {
		fprintf(stderr, "fatal: ogit: cache-tree extension too large\n");
		exit(128);
	}
	treeleaf->ext_size = size;
}
