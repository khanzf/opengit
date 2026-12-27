/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Farhan Khan. All rights reserved.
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


/*
 * Look at the work tree. Paths come from trees and the index so no
 * symlink is followed anywhere in them: each directory is opened in turn.
 * Those leading to the last path stay open for the next, as git keeps the
 * directories it last checked.
 */

#include <sys/types.h>
#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <sha.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "attr.h"
#include "common.h"
#include "ini.h"
#include "ref.h"
#include "tree.h"
#include "worktree.h"

/* The blob of an empty file, which git never needs to have stored */
#define WORKTREE_EMPTY_BLOB	"e69de29bb2d1d6434b8b29ae775ad8c2e48c5391"

/* A text file this large is read twice rather than kept */
#define WORKTREE_TEXT_KEEP	((size_t)1024 * 1024)

/* A directory this deep is not removed */
#define WORKTREE_MAX_DEPTH	1024

/* The directories kept open, each thread its own */
static _Thread_local struct worktree_kept worktree_kept = {
	.depth = -1,
	.lent = -1
};

/* The directory whose emptied parts worktree_remove has yet to remove */
static char worktree_pending[PATH_MAX];

/* How worktree_open_dirs treats the directories leading to a path */
enum worktree_how {
	WORKTREE_EXISTING,	/* Only open them */
	WORKTREE_CREATE,	/* Make those that are missing */
	WORKTREE_REPLACE	/* Also replace a file or symlink in the way */
};

/* The work tree's root, dotgitpath without its "/.git" */
bool
worktree_bare(void)
{
	for (struct section *s = sections; s != NULL; s = s->next)
		if (s->type == CORE && s->bare == TRUE)
			return (true);
	return (false);
}

bool
worktree_require(void)
{
	if (!worktree_bare())
		return (true);
	fprintf(stderr, "fatal: this operation must be run in a work tree\n");
	return (false);
}

const char *
worktree_root(void)
{
	static _Thread_local char root[PATH_MAX];
	size_t len;

	strlcpy(root, dotgitpath, sizeof(root));
	len = strlen(root);
	while (len > 1 && root[len - 1] == '/')
		root[--len] = '\0';
	if (len >= 5 && strcmp(root + len - 5, "/.git") == 0)
		root[len - 5] = '\0';
	if (root[0] == '\0')
		strlcpy(root, "/", sizeof(root));
	return (root);
}

static void
worktree_fail(const char *path)
{
	fprintf(stderr, "fatal: unable to read %s: %s\n",
	    common_quote_path(path), common_strerror(errno));
	common_exit(128);
}

/* Close the kept directories deeper than depth, but not one lent out */
static void
worktree_kept_trim(int depth)
{
	int fd;

	while (worktree_kept.depth > depth) {
		fd = worktree_kept.fd[worktree_kept.depth--];
		if (fd == worktree_kept.lent)
			worktree_kept.orphaned = true;
		else
			close(fd);
	}
}

/* Give back a directory worktree_open_dirs gave, closing it if not kept */
static void
worktree_release(int fd)
{
	if (fd != worktree_kept.lent) {
		close(fd);
		return;
	}
	if (worktree_kept.orphaned)
		close(fd);
	worktree_kept.lent = -1;
	worktree_kept.orphaned = false;
}

/*
 * Keep the root open, again if it is another work tree's. Return false if
 * it cannot be opened, with soft, else exit.
 */
static bool
worktree_kept_root(bool soft)
{
	const char *root = worktree_root();

	if (worktree_kept.depth >= 0 && strcmp(worktree_kept.root, root) == 0)
		return (true);
	worktree_kept_trim(-1);
	worktree_kept.fd[0] = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (worktree_kept.fd[0] == -1) {
		if (soft)
			return (false);
		worktree_fail(root);
	}
	strlcpy(worktree_kept.root, root, sizeof(worktree_kept.root));
	worktree_kept.len[0] = 0;
	worktree_kept.depth = 0;
	return (true);
}

/* Close the directories this thread keeps, as one ends */
void
worktree_forget(void)
{
	worktree_kept_trim(-1);
}

/* Keep next open as the directory the first len bytes of path name */
static bool
worktree_kept_push(const char *path, size_t len, int next)
{
	int depth = worktree_kept.depth;

	if (depth >= WORKTREE_KEEP_DEPTH || len >= sizeof(worktree_kept.prefix))
		return (false);
	memcpy(worktree_kept.prefix + worktree_kept.len[depth],
	    path + worktree_kept.len[depth], len - worktree_kept.len[depth]);
	worktree_kept.len[depth + 1] = len;
	worktree_kept.fd[depth + 1] = next;
	worktree_kept.depth = depth + 1;
	return (true);
}

/*
 * Open the directory path is in, one real directory at a time, and point
 * *base at its last part. *blocked is the length of a leading part that is
 * a file or a symlink. how says what to change on the way. The directories
 * kept from the last path are used as far as path leads through them.
 * With soft, an error is not fatal: WORKTREE_ERROR says so, errno why.
 * Give *dirfd back with worktree_release, never close(2).
 */
static enum worktree_state
worktree_open_dirs(const char *path, enum worktree_how how, bool soft,
    int *dirfd, const char **base, size_t *blocked)
{
	char part[PATH_MAX];
	const char *p, *slash;
	size_t len;
	bool kept = true;
	int depth = 0, fd, next;

	if (!worktree_kept_root(soft))
		return (WORKTREE_ERROR);
	for (p = path; depth < worktree_kept.depth &&
	    (slash = strchr(p, '/')) != NULL; p = slash + 1) {
		len = slash + 1 - path;
		if (len != worktree_kept.len[depth + 1] ||
		    memcmp(path, worktree_kept.prefix, len) != 0)
			break;
		depth++;
	}
	worktree_kept_trim(depth);
	fd = worktree_kept.fd[depth];
	for (; (slash = strchr(p, '/')) != NULL; p = slash + 1) {
		if ((size_t)(slash - p) >= sizeof(part)) {
			if (!kept)
				close(fd);
			errno = ENAMETOOLONG;
			if (soft)
				return (WORKTREE_ERROR);
			worktree_fail(path);
		}
		memcpy(part, p, slash - p);
		part[slash - p] = '\0';
		next = openat(fd, part, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
		    O_CLOEXEC);
		if (next == -1 && errno == ENOENT && how != WORKTREE_EXISTING) {
			if (mkdirat(fd, part, 0777) != 0 && errno != EEXIST)
				worktree_fail(path);
			next = openat(fd, part, O_RDONLY | O_DIRECTORY |
			    O_NOFOLLOW | O_CLOEXEC);
		}
		/* Not a directory: unlinking removes a symlink, not its target */
		if (next == -1 && how == WORKTREE_REPLACE && (errno == ENOTDIR ||
		    errno == ELOOP || errno == EMLINK)) {
			if (unlinkat(fd, part, 0) != 0 ||
			    mkdirat(fd, part, 0777) != 0) {
				fprintf(stderr, "fatal: unable to create %s: "
				    "%s\n", common_quote_path(path),
				    common_strerror(errno));
				common_exit(128);
			}
			next = openat(fd, part, O_RDONLY | O_DIRECTORY |
			    O_NOFOLLOW | O_CLOEXEC);
		}
		if (next == -1) {
			if (!kept)
				close(fd);
			if (errno == ENOENT)
				return (WORKTREE_MISSING);
			if (errno == ENOTDIR || errno == ELOOP ||
			    errno == EMLINK) {
				*blocked = slash - path;
				return (WORKTREE_BLOCKED);
			}
			if (soft)
				return (WORKTREE_ERROR);
			worktree_fail(path);
		}
		if (!kept)
			close(fd);
		else
			kept = worktree_kept_push(path, slash + 1 - path, next);
		fd = next;
	}
	/* Lend a kept one, copied if one is lent already */
	if (kept && worktree_kept.lent == -1)
		worktree_kept.lent = fd;
	else if (kept && (fd = fcntl(fd, F_DUPFD_CLOEXEC, 0)) == -1) {
		if (soft)
			return (WORKTREE_ERROR);
		worktree_fail(path);
	}
	*dirfd = fd;
	*base = p;
	return (WORKTREE_PRESENT);
}

static enum worktree_state
worktree_open_parent(const char *path, int *dirfd, const char **base,
    size_t *blocked)
{
	return (worktree_open_dirs(path, WORKTREE_EXISTING, false, dirfd, base,
	    blocked));
}

/* lstat(2) path in the work tree, without following a symlink in it */
enum worktree_state
worktree_lstat(const char *path, struct stat *st, size_t *blocked)
{
	enum worktree_state state;
	const char *base;
	int fd;

	state = worktree_open_parent(path, &fd, &base, blocked);
	if (state != WORKTREE_PRESENT)
		return (state);
	if (fstatat(fd, base, st, AT_SYMLINK_NOFOLLOW) != 0) {
		if (errno != ENOENT)
			worktree_fail(path);
		state = WORKTREE_MISSING;
	}
	worktree_release(fd);
	return (state);
}

/*
 * lstat(2) path as worktree_lstat does, but an error is not fatal:
 * WORKTREE_ERROR says so, errno why. Safe in a thread.
 */
enum worktree_state
worktree_lstat_soft(const char *path, struct stat *st, size_t *blocked)
{
	enum worktree_state state;
	const char *base;
	int fd, saved;

	state = worktree_open_dirs(path, WORKTREE_EXISTING, true, &fd, &base,
	    blocked);
	if (state != WORKTREE_PRESENT)
		return (state);
	if (fstatat(fd, base, st, AT_SYMLINK_NOFOLLOW) != 0)
		state = errno == ENOENT ? WORKTREE_MISSING : WORKTREE_ERROR;
	saved = errno;
	worktree_release(fd);
	errno = saved;
	return (state);
}

/*
 * Whether path is in the work tree, its stat in st, looked at as
 * worktree_lstat does. Safe in a thread, as an error is not fatal: it
 * counts as not there.
 */
bool
worktree_lstat_try(const char *path, struct stat *st)
{
	size_t blocked;

	return (worktree_lstat_soft(path, st, &blocked) == WORKTREE_PRESENT);
}

static void
worktree_hash_start(SHA1_CTX *ctx, uintmax_t size)
{
	char hdr[32];
	int hdrlen;

	hdrlen = snprintf(hdr, sizeof(hdr), "blob %ju", size);
	SHA1_Init(ctx);
	SHA1_Update(ctx, hdr, hdrlen + 1);
}

/*
 * Read up to len bytes of fd into buf. Return how many. An error is fatal
 * unless failed is not NULL: it is set then, and 0 returned.
 */
static size_t
worktree_read_plain(int fd, char *buf, size_t len, const char *path,
    bool *failed)
{
	size_t total = 0;
	ssize_t nread;

	while (total < len) {
		nread = read(fd, buf + total, len - total);
		if (nread == -1 && errno == EINTR)
			continue;
		if (nread == -1 && failed != NULL) {
			*failed = true;
			return (0);
		}
		if (nread == -1)
			worktree_fail(path);
		if (nread == 0)
			break;
		total += nread;
	}
	return (total);
}

/*
 * Hash the regular file fd, size bytes long, as git stores it: with its line
 * endings converted as eol says. indexsha is the index's blob for it, or
 * NULL. Keep the stored content in *data if size is no more than limit, else
 * set it NULL. With warn, say if the line endings would change, as git
 * does. Return false if the file changed size while read, or if it could
 * not be read and failed is not NULL: it is set then.
 */
static bool
worktree_hash_text(int fd, uintmax_t size, enum attr_eol eol,
    const uint8_t *indexsha, size_t limit, bool warn, uint8_t *digest,
    char **data, size_t *datasize, const char *path, bool *failed)
{
	struct attr_stats stats;
	char chunk[65536], *buf;
	SHA1_CTX ctx;
	uintmax_t total = 0;
	size_t nread, len;
	bool convert, held = false;

	memset(&stats, 0, sizeof(stats));
	*data = NULL;
	*datasize = 0;
	if (size <= limit) {
		/* One byte more than the size shows a file that grew */
		buf = malloc(size + 1);
		if (buf == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			common_exit(ENOMEM);
		}
		if (worktree_read_plain(fd, buf, size + 1, path,
		    failed) != size || (failed != NULL && *failed)) {
			free(buf);
			return (false);
		}
		attr_stats_add(&stats, buf, size);
		attr_stats_end(&stats);
		if (warn)
			attr_warn(eol, &stats, indexsha, path);
		len = size;
		if (attr_clean_converts(eol, &stats, indexsha)) {
			len = attr_clean(buf, size, &held);
			if (held)
				buf[len++] = '\r';
		}
		worktree_hash_start(&ctx, (uintmax_t)len);
		SHA1_Update(&ctx, buf, len);
		SHA1_Final(digest, &ctx);
		*data = buf;
		*datasize = len;
		return (true);
	}

	/* Too big to keep: count what it holds, then hash it */
	while ((nread = worktree_read_plain(fd, chunk, sizeof(chunk),
	    path, failed)) > 0) {
		attr_stats_add(&stats, chunk, nread);
		total += nread;
	}
	attr_stats_end(&stats);
	if (total != size || (failed != NULL && *failed))
		return (false);
	if (warn)
		attr_warn(eol, &stats, indexsha, path);
	convert = attr_clean_converts(eol, &stats, indexsha);
	if (lseek(fd, 0, SEEK_SET) == -1) {
		if (failed == NULL)
			worktree_fail(path);
		*failed = true;
		return (false);
	}
	worktree_hash_start(&ctx, convert ? size - stats.crlf : size);
	total = 0;
	while ((nread = worktree_read_plain(fd, chunk, sizeof(chunk),
	    path, failed)) > 0) {
		total += nread;
		len = convert ? attr_clean(chunk, nread, &held) : nread;
		SHA1_Update(&ctx, chunk, len);
	}
	if (held)
		SHA1_Update(&ctx, "\r", 1);
	SHA1_Final(digest, &ctx);
	return (total == size && (failed == NULL || !*failed));
}

/*
 * Whether the regular file base in fd hashes to sha. With soft, one that
 * cannot be read does not, else that is fatal.
 */
static bool
worktree_file_matches(int dirfd, const char *base, const struct stat *st,
    const uint8_t *sha, const char *path, bool soft)
{
	unsigned char buf[65536], digest[HASH_BIN_SIZE];
	enum attr_eol eol;
	struct stat now;
	SHA1_CTX ctx;
	uintmax_t total = 0;
	ssize_t nread;
	char *data;
	size_t size;
	bool ok, failed = false;
	int fd;

	fd = openat(dirfd, base, O_RDONLY | O_NOFOLLOW | O_NONBLOCK |
	    O_CLOEXEC);
	if (fd == -1 && soft)
		return (false);
	if (fd == -1)
		worktree_fail(path);
	/* The file looked at must be the file read */
	if (fstat(fd, &now) != 0 || !S_ISREG(now.st_mode) ||
	    now.st_dev != st->st_dev || now.st_ino != st->st_ino) {
		close(fd);
		return (false);
	}
	/* Text is compared as git stores it */
	eol = attr_eol(path);
	if (eol != ATTR_EOL_NONE) {
		ok = worktree_hash_text(fd, now.st_size, eol, sha,
		    WORKTREE_TEXT_KEEP, false, digest, &data, &size, path,
		    soft ? &failed : NULL);
		free(data);
		close(fd);
		return (ok && memcmp(digest, sha, HASH_BIN_SIZE) == 0);
	}
	worktree_hash_start(&ctx, (uintmax_t)now.st_size);
	while ((nread = read(fd, buf, sizeof(buf))) > 0 ||
	    (nread == -1 && errno == EINTR)) {
		if (nread == -1)
			continue;
		SHA1_Update(&ctx, buf, nread);
		total += nread;
	}
	if (nread == -1 && !soft)
		worktree_fail(path);
	close(fd);
	if (nread == -1)
		return (false);
	SHA1_Final(digest, &ctx);
	/* A file that changed size while read is not what was hashed */
	return (total == (uintmax_t)now.st_size &&
	    memcmp(digest, sha, HASH_BIN_SIZE) == 0);
}

/*
 * Whether the symlink base in fd points where the blob sha says. With
 * soft, one that cannot be read does not, else that is fatal.
 */
static bool
worktree_link_matches(int dirfd, const char *base, const uint8_t *sha,
    const char *path, bool soft)
{
	char target[PATH_MAX + 1];
	unsigned char digest[HASH_BIN_SIZE];
	SHA1_CTX ctx;
	ssize_t len;

	len = readlinkat(dirfd, base, target, sizeof(target));
	if (len == -1 && soft)
		return (false);
	if (len == -1)
		worktree_fail(path);
	if ((size_t)len >= sizeof(target))
		return (false);
	worktree_hash_start(&ctx, (uintmax_t)len);
	SHA1_Update(&ctx, target, len);
	SHA1_Final(digest, &ctx);
	return (memcmp(digest, sha, HASH_BIN_SIZE) == 0);
}

/* Read up to len bytes of fd into buf, hashing them. Return how many */
static size_t
worktree_read_all(int fd, char *buf, size_t len, SHA1_CTX *ctx,
    const char *path)
{
	size_t total = 0;
	ssize_t nread;

	while (total < len) {
		nread = read(fd, buf + total, len - total);
		if (nread == -1 && errno == EINTR)
			continue;
		if (nread == -1)
			worktree_fail(path);
		if (nread == 0)
			break;
		SHA1_Update(ctx, buf + total, nread);
		total += nread;
	}
	return (total);
}

/* Read and hash the regular file base in dirfd, keeping it if small enough */
static void
worktree_read_file(int dirfd, const char *base, size_t limit,
    enum attr_eol eol, const uint8_t *indexsha, struct worktree_file *wf,
    const char *path)
{
	char chunk[65536];
	struct stat now;
	SHA1_CTX ctx;
	uintmax_t total = 0;
	size_t nread;
	int fd;

	fd = openat(dirfd, base, O_RDONLY | O_NOFOLLOW | O_NONBLOCK |
	    O_CLOEXEC);
	if (fd == -1)
		worktree_fail(path);
	/* The file looked at must be the file read */
	if (fstat(fd, &now) != 0 || !S_ISREG(now.st_mode) ||
	    now.st_dev != wf->st.st_dev || now.st_ino != wf->st.st_ino) {
		fprintf(stderr, "fatal: %s changed while being read\n",
		    common_quote_path(path));
		common_exit(128);
	}
	wf->st = now;
	wf->size = now.st_size;
	if (eol != ATTR_EOL_NONE) {
		if (!worktree_hash_text(fd, now.st_size, eol, indexsha, limit,
		    true, wf->sha, &wf->data, &wf->size, path, NULL)) {
			fprintf(stderr, "fatal: %s changed while being read\n",
			    common_quote_path(path));
			common_exit(128);
		}
		close(fd);
		return;
	}
	worktree_hash_start(&ctx, (uintmax_t)now.st_size);
	if ((uintmax_t)now.st_size <= limit) {
		/* One byte more than the size shows a file that grew */
		wf->data = malloc(wf->size + 1);
		if (wf->data == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			common_exit(ENOMEM);
		}
		total = worktree_read_all(fd, wf->data, wf->size + 1, &ctx,
		    path);
	} else {
		/* Too big to keep: only hash it */
		while ((nread = worktree_read_all(fd, chunk, sizeof(chunk),
		    &ctx,
		    path)) > 0)
			total += nread;
	}
	close(fd);
	if (total != (uintmax_t)now.st_size) {
		fprintf(stderr, "fatal: %s changed while being read\n",
		    common_quote_path(path));
		common_exit(128);
	}
	SHA1_Final(wf->sha, &ctx);
}

/*
 * Look at path in the work tree without following a symlink in it. For a
 * regular file or a symlink read its content, or its target, and hash it
 * as a blob, a regular file's line endings converted as eol says. Keep the
 * content in wf->data, for the caller to free, unless it is larger than
 * limit. Anything else leaves wf->data NULL.
 */
static enum worktree_state
worktree_read_any(const char *path, size_t limit, enum attr_eol eol,
    const uint8_t *indexsha, struct worktree_file *wf)
{
	char target[PATH_MAX + 1];
	enum worktree_state state;
	const char *base;
	SHA1_CTX ctx;
	size_t blocked;
	ssize_t len;
	int fd;

	memset(wf, 0, sizeof(*wf));
	state = worktree_open_parent(path, &fd, &base, &blocked);
	if (state != WORKTREE_PRESENT)
		return (state);
	if (fstatat(fd, base, &wf->st, AT_SYMLINK_NOFOLLOW) != 0) {
		if (errno != ENOENT)
			worktree_fail(path);
		worktree_release(fd);
		return (WORKTREE_MISSING);
	}
	if (S_ISREG(wf->st.st_mode))
		worktree_read_file(fd, base, limit, eol, indexsha, wf, path);
	else if (S_ISLNK(wf->st.st_mode)) {
		len = readlinkat(fd, base, target, sizeof(target));
		if (len == -1)
			worktree_fail(path);
		if ((size_t)len >= sizeof(target)) {
			errno = ENAMETOOLONG;
			worktree_fail(path);
		}
		worktree_hash_start(&ctx, (uintmax_t)len);
		SHA1_Update(&ctx, target, len);
		SHA1_Final(wf->sha, &ctx);
		wf->size = len;
		wf->data = malloc(len + 1);
		if (wf->data == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			common_exit(ENOMEM);
		}
		memcpy(wf->data, target, len);
	}
	worktree_release(fd);
	return (WORKTREE_PRESENT);
}

/*
 * Read path as git stores it, a text file's line endings converted as its
 * attributes say. indexsha is the index's blob for path, or NULL.
 */
enum worktree_state
worktree_read(const char *path, size_t limit, const uint8_t *indexsha,
    struct worktree_file *wf)
{
	return (worktree_read_any(path, limit, attr_eol(path), indexsha, wf));
}

/* Read path with its content exactly as the file has it */
enum worktree_state
worktree_read_raw(const char *path, size_t limit, struct worktree_file *wf)
{
	return (worktree_read_any(path, limit, ATTR_EOL_NONE, NULL, wf));
}

/*
 * Whether path is as the index has it, the blob sha with mode. A missing
 * file counts, as git lets a merge put it back, unless soft. A size other
 * than indexsize, the size the index saw unless 0, is a change without
 * reading the file, as in git, though a text file might store the same.
 * With soft, an error is not fatal: it is a change.
 */
static bool
worktree_matches_any(const char *path, unsigned mode, const uint8_t *sha,
    uint32_t indexsize, bool filemode, bool soft)
{
	enum worktree_state state;
	const char *base;
	struct stat st;
	size_t blocked;
	bool ok;
	int fd;

	state = worktree_open_dirs(path, WORKTREE_EXISTING, soft, &fd, &base,
	    &blocked);
	if (state == WORKTREE_MISSING)
		return (!soft);
	if (state == WORKTREE_BLOCKED || state == WORKTREE_ERROR)
		return (false);
	if (fstatat(fd, base, &st, AT_SYMLINK_NOFOLLOW) != 0) {
		if (errno != ENOENT && !soft)
			worktree_fail(path);
		worktree_release(fd);
		return (!soft);
	}
	if (mode == TREE_MODE_GITLINK)
		ok = true;
	else if (indexsize != 0 && (uint32_t)st.st_size != indexsize)
		ok = false;
	else if (mode == TREE_MODE_LINK)
		ok = S_ISLNK(st.st_mode) &&
		    worktree_link_matches(fd, base, sha, path, soft);
	else if (!S_ISREG(st.st_mode))
		ok = false;
	else if (filemode && ((st.st_mode & S_IXUSR) != 0) !=
	    (mode == TREE_MODE_EXEC))
		ok = false;
	else
		ok = worktree_file_matches(fd, base, &st, sha, path, soft);
	worktree_release(fd);
	return (ok);
}

/* Whether path is as the index has it, as worktree_matches_any says */
bool
worktree_matches(const char *path, unsigned mode, const uint8_t *sha,
    uint32_t indexsize, bool filemode)
{
	return (worktree_matches_any(path, mode, sha, indexsize, filemode,
	    false));
}

/*
 * Whether path is as the index has it, though a file that is missing or
 * cannot be read is a change, not fatal, as git has it once it has
 * started to change the work tree
 */
bool
worktree_matches_try(const char *path, unsigned mode, const uint8_t *sha,
    uint32_t indexsize, bool filemode)
{
	return (worktree_matches_any(path, mode, sha, indexsize, filemode,
	    true));
}

/* Look through the directory fd at path for an untracked file */
static bool
worktree_scan(int fd, char *path, size_t len, worktree_tracked *tracked,
    void *arg)
{
	struct dirent *de;
	struct stat st;
	DIR *dir;
	bool found = false;
	int sub, added;

	dir = fdopendir(fd);
	if (dir == NULL)
		worktree_fail(path);
	while (!found && (de = readdir(dir)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 ||
		    strcmp(de->d_name, "..") == 0)
			continue;
		added = snprintf(path + len, PATH_MAX - len, "/%s", de->d_name);
		if (added < 0 || (size_t)added >= PATH_MAX - len) {
			/* Too deep to be tracked */
			found = true;
			break;
		}
		if (fstatat(dirfd(dir), de->d_name, &st,
		    AT_SYMLINK_NOFOLLOW) != 0) {
			if (errno != ENOENT)
				worktree_fail(path);
		} else if (S_ISDIR(st.st_mode)) {
			sub = openat(dirfd(dir), de->d_name, O_RDONLY |
			    O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
			if (sub == -1)
				worktree_fail(path);
			found = worktree_scan(sub, path, len + added, tracked,
			    arg);
		} else
			found = !tracked(path, arg);
		path[len] = '\0';
	}
	closedir(dir);
	return (found);
}

/* Whether the directory path holds a file that tracked says is not */
bool
worktree_has_untracked(const char *path, worktree_tracked *tracked, void *arg)
{
	char buf[PATH_MAX];
	const char *base;
	size_t blocked;
	int fd, sub;

	if (worktree_open_parent(path, &fd, &base, &blocked) !=
	    WORKTREE_PRESENT)
		return (false);
	sub = openat(fd, base, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC);
	worktree_release(fd);
	if (sub == -1) {
		if (errno == ENOENT)
			return (false);
		worktree_fail(path);
	}
	strlcpy(buf, path, sizeof(buf));
	return (worktree_scan(sub, buf, strlen(buf), tracked, arg));
}

/*
 * Remove the pending directory and those above it that are left empty,
 * down to its first keep bytes
 */
static void
worktree_prune(size_t keep)
{
	const char *base;
	char *slash;
	size_t blocked;
	int fd, ret;

	while (strlen(worktree_pending) > keep) {
		if (worktree_open_parent(worktree_pending, &fd, &base,
		    &blocked) != WORKTREE_PRESENT)
			break;
		ret = unlinkat(fd, base, AT_REMOVEDIR);
		worktree_release(fd);
		if (ret != 0)
			break;
		slash = strrchr(worktree_pending, '/');
		if (slash == NULL) {
			worktree_pending[0] = '\0';
			break;
		}
		*slash = '\0';
	}
}

/*
 * Note that the directory path is in may be left empty. As git does, try
 * to remove one once the removals leave it: those of a directory come
 * together, in the order of their paths.
 */
static void
worktree_prune_later(const char *path)
{
	const char *slash;
	size_t len, keep = 0;
	bool pending_end, path_end;

	slash = strrchr(path, '/');
	len = slash != NULL ? (size_t)(slash - path) : 0;
	/* Keep the directories the pending one and this one share */
	for (size_t i = 0; i <= len; i++) {
		pending_end = worktree_pending[i] == '\0' ||
		    worktree_pending[i] == '/';
		path_end = i == len || path[i] == '/';
		if (pending_end && path_end)
			keep = i;
		if (worktree_pending[i] == '\0' || i == len ||
		    path[i] != worktree_pending[i])
			break;
	}
	worktree_prune(keep);
	if (len >= sizeof(worktree_pending)) {
		/* Too long to note: its directories stay */
		worktree_pending[0] = '\0';
		return;
	}
	memcpy(worktree_pending, path, len);
	worktree_pending[len] = '\0';
}

/* Remove the directories the removals so far left empty */
void
worktree_remove_done(void)
{
	worktree_prune(0);
	worktree_pending[0] = '\0';
}

/* Read attributes again once path, a .gitattributes, was written or removed */
static void
worktree_attr_changed(const char *path)
{
	const char *name = strrchr(path, '/');

	name = name != NULL ? name + 1 : path;
	if (strcmp(name, ".gitattributes") == 0)
		attr_reset();
}

/*
 * Remove what the index had at path with mode. A directory it leaves empty
 * is removed once the removals move on from it, or by worktree_remove_done.
 */
void
worktree_remove(const char *path, unsigned mode)
{
	const char *base;
	size_t blocked;
	int fd;

	if (worktree_open_parent(path, &fd, &base, &blocked) !=
	    WORKTREE_PRESENT)
		return;
	/* A submodule's directory goes only if it is empty */
	if (mode == TREE_MODE_GITLINK) {
		if (unlinkat(fd, base, AT_REMOVEDIR) != 0 && errno != ENOENT &&
		    errno != ENOTEMPTY && errno != EEXIST)
			worktree_fail(path);
	} else if (unlinkat(fd, base, 0) != 0 && errno != ENOENT) {
		fprintf(stderr, "fatal: unable to remove %s: %s\n",
		    common_quote_path(path), common_strerror(errno));
		common_exit(128);
	}
	worktree_release(fd);
	worktree_prune_later(path);
	worktree_attr_changed(path);
}

/* Write all of data to fd or exit */
static void
worktree_write_all(int fd, const char *data, size_t len, const char *path)
{
	ssize_t nwritten;

	while (len > 0) {
		nwritten = write(fd, data, len);
		if (nwritten == -1 && errno == EINTR)
			continue;
		if (nwritten <= 0) {
			fprintf(stderr, "fatal: unable to write %s: %s\n",
			    common_quote_path(path),
			    nwritten == -1 ? common_strerror(errno) :
			    "short write");
			common_exit(128);
		}
		data += nwritten;
		len -= nwritten;
	}
}

/*
 * Remove the directory name in dirfd and all in it, without following a
 * symlink. path names it for messages.
 */
static void
worktree_remove_tree(int dirfd, const char *name, const char *path,
    int depth)
{
	struct dirent *ent;
	struct stat st;
	bool removed;
	DIR *dirp;
	int fd;

	if (depth >= WORKTREE_MAX_DEPTH) {
		fprintf(stderr, "fatal: unable to remove %s: too deep\n",
		    common_quote_path(path));
		common_exit(128);
	}
	fd = openat(dirfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	    O_CLOEXEC);
	if (fd == -1 || (dirp = fdopendir(fd)) == NULL) {
		fprintf(stderr, "fatal: unable to remove %s: %s\n",
		    common_quote_path(path), common_strerror(errno));
		common_exit(128);
	}
	/* Removing while reading can skip names, so read until none are left */
	do {
		removed = false;
		rewinddir(dirp);
		while ((ent = readdir(dirp)) != NULL) {
			if (strcmp(ent->d_name, ".") == 0 ||
			    strcmp(ent->d_name, "..") == 0)
				continue;
			if (fstatat(fd, ent->d_name, &st,
			    AT_SYMLINK_NOFOLLOW) != 0) {
				if (errno == ENOENT)
					continue;
				fprintf(stderr, "fatal: unable to remove %s: "
				    "%s\n", common_quote_path(path),
				    common_strerror(errno));
				common_exit(128);
			}
			if (S_ISDIR(st.st_mode))
				worktree_remove_tree(fd, ent->d_name, path,
				    depth + 1);
			else if (unlinkat(fd, ent->d_name, 0) != 0 &&
			    errno != ENOENT) {
				fprintf(stderr, "fatal: unable to remove %s: "
				    "%s\n", common_quote_path(path),
				    common_strerror(errno));
				common_exit(128);
			}
			removed = true;
		}
	} while (removed);
	closedir(dirp);
	if (unlinkat(dirfd, name, AT_REMOVEDIR) != 0) {
		fprintf(stderr, "fatal: unable to remove %s: %s\n",
		    common_quote_path(path), common_strerror(errno));
		common_exit(128);
	}
}

/* Stat what was just made at base in dirfd */
static void
worktree_written(int dirfd, const char *base, struct stat *written,
    const char *path)
{
	if (fstatat(dirfd, base, written, AT_SYMLINK_NOFOLLOW) != 0) {
		fprintf(stderr, "fatal: unable to stat %s: %s\n",
		    common_quote_path(path), common_strerror(errno));
		common_exit(128);
	}
}

/*
 * Put the blob sha at path with mode, as git checks out a file: remove
 * what is there, then create the new one. Never follow a symlink. With
 * replace, a file or symlink where a directory belongs, and a directory
 * with all in it where path belongs, are removed too. Unless NULL, written
 * gets the stat of what was made, as git takes it without looking again.
 */
static void
worktree_put(const char *path, unsigned mode, const uint8_t *sha,
    bool replace, struct stat *written)
{
	char hex[HASH_SIZE + 1];
	const char *base;
	struct stat st;
	size_t blocked, size;
	char *content, *converted;
	enum attr_eol eol;
	int dirfd, fd;

	if (worktree_open_dirs(path, replace ? WORKTREE_REPLACE :
	    WORKTREE_CREATE, false, &dirfd, &base, &blocked) !=
	    WORKTREE_PRESENT) {
		fprintf(stderr, "fatal: unable to create %s: a leading path is "
		    "not a directory\n", common_quote_path(path));
		common_exit(128);
	}
	if (fstatat(dirfd, base, &st, AT_SYMLINK_NOFOLLOW) == 0) {
		if (replace && S_ISDIR(st.st_mode))
			worktree_remove_tree(dirfd, base, path, 0);
		else if (unlinkat(dirfd, base, S_ISDIR(st.st_mode) ?
		    AT_REMOVEDIR : 0) != 0) {
			fprintf(stderr, "fatal: unable to remove %s: %s\n",
			    common_quote_path(path), common_strerror(errno));
			common_exit(128);
		}
	} else if (errno != ENOENT)
		worktree_fail(path);

	/* A submodule is checked out as an empty directory, as git does */
	if (mode == TREE_MODE_GITLINK) {
		if (mkdirat(dirfd, base, 0777) != 0)
			worktree_fail(path);
		if (written != NULL)
			worktree_written(dirfd, base, written, path);
		worktree_release(dirfd);
		return;
	}

	sha_bin_to_str((uint8_t *)sha, hex);
	hex[HASH_SIZE] = '\0';
	if (strcmp(hex, WORKTREE_EMPTY_BLOB) == 0) {
		content = strdup("");
		size = 0;
		if (content == NULL) {
			fprintf(stderr, "fatal: out of memory\n");
			common_exit(128);
		}
	} else if (!ref_object_exists(hex) ||
	    ref_object_type(hex) != OBJ_BLOB) {
		fprintf(stderr, "fatal: unable to read blob %s for %s\n", hex,
		    common_quote_path(path));
		common_exit(128);
	} else
		content = ref_object_content(hex, &size);

	/* Text gets the line endings its attributes ask for */
	if (mode != TREE_MODE_LINK &&
	    (eol = attr_eol(path)) != ATTR_EOL_NONE) {
		struct attr_stats stats;

		memset(&stats, 0, sizeof(stats));
		attr_stats_add(&stats, content, size);
		attr_stats_end(&stats);
		if (attr_smudge_converts(eol, &stats)) {
			converted = attr_smudge(content, size, &size);
			free(content);
			content = converted;
		}
	}

	if (mode == TREE_MODE_LINK) {
		/* A symlink's blob holds its target */
		if (memchr(content, '\0', size) != NULL ||
		    symlinkat(content, dirfd, base) != 0) {
			fprintf(stderr, "fatal: unable to create symlink %s: "
			    "%s\n", common_quote_path(path),
			    memchr(content, '\0', size) != NULL ?
			    "target has a NUL" : common_strerror(errno));
			common_exit(128);
		}
		if (written != NULL)
			worktree_written(dirfd, base, written, path);
	} else {
		fd = openat(dirfd, base, O_WRONLY | O_CREAT | O_EXCL |
		    O_NOFOLLOW | O_CLOEXEC,
		    mode == TREE_MODE_EXEC ? 0777 : 0666);
		if (fd == -1) {
			fprintf(stderr, "fatal: unable to create %s: %s\n",
			    common_quote_path(path), common_strerror(errno));
			common_exit(128);
		}
		worktree_write_all(fd, content, size, path);
		if (written != NULL && fstat(fd, written) != 0) {
			fprintf(stderr, "fatal: unable to stat %s: %s\n",
			    common_quote_path(path), common_strerror(errno));
			common_exit(128);
		}
		if (close(fd) != 0) {
			fprintf(stderr, "fatal: unable to write %s: %s\n",
			    common_quote_path(path), common_strerror(errno));
			common_exit(128);
		}
	}
	free(content);
	worktree_release(dirfd);
	worktree_attr_changed(path);
}

/*
 * Write the blob at path, failing if something is in the way. Unless NULL,
 * written gets its stat.
 */
void
worktree_write(const char *path, unsigned mode, const uint8_t *sha,
    struct stat *written)
{
	worktree_put(path, mode, sha, false, written);
}

/*
 * Write the blob at path as git checkout does, replacing what is in the
 * way. Unless NULL, written gets its stat.
 */
void
worktree_checkout(const char *path, unsigned mode, const uint8_t *sha,
    struct stat *written)
{
	worktree_put(path, mode, sha, true, written);
}

/*
 * Where the current directory is below the top of the work tree, as
 * "dir/sub", or "" at the top. Return false outside the work tree.
 */
bool
worktree_prefix(char *prefix, size_t size)
{
	const char *root = worktree_root();
	const char *start;
	char cwd[PATH_MAX];
	size_t len;

	if (getcwd(cwd, sizeof(cwd)) == NULL) {
		fprintf(stderr, "fatal: unable to get the current directory: "
		    "%s\n", strerror(errno));
		exit(128);
	}
	if (strcmp(root, "/") == 0)
		len = 0;
	else
		len = strlen(root);
	if (strncmp(cwd, root, len) != 0 ||
	    (cwd[len] != '\0' && cwd[len] != '/'))
		return (false);
	start = cwd + len;
	if (*start == '/')
		start++;
	strlcpy(prefix, start, size);
	/* Inside .git is not in the work tree */
	if (strcmp(prefix, ".git") == 0 || strncmp(prefix, ".git/", 5) == 0)
		return (false);
	return (true);
}

/*
 * Resolve "." and ".." in path, which is under base, into out. Return false
 * if it goes above base or does not fit.
 */
static bool
worktree_normalize(const char *base, const char *path, char *out,
    size_t size)
{
	char joined[PATH_MAX * 2];
	const char *part, *slash;
	size_t len = 0, partlen;
	int written;

	written = snprintf(joined, sizeof(joined), "%s/%s", base, path);
	if ((size_t)written >= sizeof(joined))
		return (false);
	out[0] = '\0';
	for (part = joined; *part != '\0'; part = slash) {
		slash = strchr(part, '/');
		if (slash == NULL)
			slash = part + strlen(part);
		partlen = slash - part;
		if (*slash == '/')
			slash++;
		if (partlen == 0 || (partlen == 1 && part[0] == '.'))
			continue;
		if (partlen == 2 && part[0] == '.' && part[1] == '.') {
			if (len == 0)
				return (false);
			while (len > 0 && out[len - 1] != '/')
				len--;
			if (len > 0)
				len--;
			out[len] = '\0';
			continue;
		}
		if (len + (len > 0) + partlen >= size)
			return (false);
		if (len > 0)
			out[len++] = '/';
		strlcpy(out + len, part, partlen + 1);
		len += partlen;
	}
	return (true);
}

/* Make an absolute path relative to the work tree. Return false if outside */
static bool
worktree_from_root(const char *abspath, char *out, size_t size)
{
	const char *root = worktree_root();
	char norm[PATH_MAX], real[PATH_MAX], dir[PATH_MAX];
	const char *start;
	size_t len;
	int written;

	if (strcmp(root, "/") == 0)
		len = 0;
	else
		len = strlen(root);
	/* "/" has no parts, so this only resolves "." and ".." */
	if (!worktree_normalize("", abspath, norm + 1, sizeof(norm) - 1))
		return (false);
	norm[0] = '/';
	if (strncmp(norm, root, len) != 0 ||
	    (norm[len] != '\0' && norm[len] != '/')) {
		/* Through a symlink such as /home, its directory may be in */
		strlcpy(dir, norm, sizeof(dir));
		if (realpath(dirname(dir), real) == NULL)
			return (false);
		strlcpy(dir, norm, sizeof(dir));
		if (strcmp(real, "/") == 0)
			real[0] = '\0';
		written = snprintf(norm, sizeof(norm), "%s/%s", real,
		    basename(dir));
		if ((size_t)written >= sizeof(norm))
			return (false);
		if (strncmp(norm, root, len) != 0 ||
		    (norm[len] != '\0' && norm[len] != '/'))
			return (false);
	}
	start = norm + len;
	if (*start == '/')
		start++;
	strlcpy(out, start, size);
	return (true);
}

/*
 * Turn arg, given in the directory prefix, into a path from the top of the
 * work tree. Return whether it ends in '/'. Exit on a bad one.
 */
bool
worktree_path_parse(const char *prefix, const char *arg, char *out,
    size_t size)
{
	const char *path = arg;
	bool ok;

	if (arg[0] == '\0') {
		fprintf(stderr, "fatal: empty string is not a valid pathspec. "
		    "please use . instead if you meant to match all paths\n");
		exit(128);
	}
	/* ":/path" and ":(top)path" are from the top. Other magic is not */
	if (arg[0] == ':') {
		if (arg[1] == '/')
			path = arg + 2;
		else if (strncmp(arg, ":(top)", 6) == 0)
			path = arg + 6;
		else {
			fprintf(stderr, "fatal: pathspec magic is not "
			    "supported yet: '%s'\n", arg);
			exit(128);
		}
		prefix = "";
	}
	if (path[0] == '/')
		ok = worktree_from_root(path, out, size);
	else
		ok = worktree_normalize(prefix, path, out, size);
	if (!ok) {
		fprintf(stderr, "fatal: %s: '%s' is outside repository at "
		    "'%s'\n", arg, arg, worktree_root());
		exit(128);
	}
	/* "a.c/" names a directory, so no file, as in git */
	return (path[0] != '\0' && path[strlen(path) - 1] == '/');
}

/* Whether a name from the index is safe to write: no "..", ".git" or "" */
bool
worktree_name_valid(const char *name)
{
	char part[PATH_MAX];
	const char *slash;

	for (;;) {
		slash = strchr(name, '/');
		if (slash == NULL)
			return (tree_name_valid(name));
		if ((size_t)(slash - name) >= sizeof(part))
			return (false);
		strlcpy(part, name, (slash - name) + 1);
		if (!tree_name_valid(part))
			return (false);
		name = slash + 1;
	}
}
