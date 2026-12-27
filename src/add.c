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
 * ogit add: add file contents to the index, as git does. A stub for now.
 */

#include <sys/stat.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "lib/common.h"
#include "lib/index.h"
#include "lib/ini.h"
#include "lib/loose.h"
#include "lib/worktree.h"
#include "add.h"

static void
add_usage(FILE *fp)
{
	fprintf(fp, "usage: ogit add [<options>] [--] [<pathspec>...]\n");
}

static bool
add_symlink_at(const char *path, size_t len)
{
	char lead[PATH_MAX];
	struct stat st;
	size_t blocked;

	if (len >= sizeof(lead))
		return (false);
	strlcpy(lead, path, len + 1);
	return (worktree_lstat(lead, &st, &blocked) == WORKTREE_PRESENT &&
	    S_ISLNK(st.st_mode));
}

static void
add_check(const struct indextree *index, const char *arg, const char *path,
    bool dir_only)
{
	enum worktree_state state;
	struct stat st;
	struct dircleaf *old;
	size_t blocked;

	if (path[0] == '\0') {
		fprintf(stderr, "fatal: ogit add: adding directories is not "
		    "supported yet: '%s'\n", arg);
		exit(128);
	}
	old = index_find(index, path);
	if (old != NULL && INDEX_STAGE(old) != 0) {
		fprintf(stderr, "fatal: ogit add: resolving a conflict is not "
		    "supported yet: '%s'\n", arg);
		exit(128);
	}
	state = worktree_lstat(path, &st, &blocked);
	if (state == WORKTREE_BLOCKED && add_symlink_at(path, blocked)) {
		fprintf(stderr, "fatal: pathspec '%s' is beyond a symbolic "
		    "link\n", arg);
		exit(128);
	}
	if (state == WORKTREE_MISSING && old != NULL) {
		fprintf(stderr, "fatal: ogit add: staging a deleted file is "
		    "not supported yet: '%s'\n", arg);
		exit(128);
	}
	if (state != WORKTREE_PRESENT || (dir_only && !S_ISDIR(st.st_mode))) {
		fprintf(stderr, "fatal: pathspec '%s' did not match any "
		    "files\n", arg);
		exit(128);
	}
	if (S_ISDIR(st.st_mode)) {
		fprintf(stderr, "fatal: ogit add: adding directories is not "
		    "supported yet: '%s'\n", arg);
		exit(128);
	}
	if (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) {
		fprintf(stderr, "fatal: ogit add: unable to add '%s': not a "
		    "regular file or symlink\n", arg);
		exit(128);
	}
}

static void
add_one(struct indextree *index, const char *arg, const char *path)
{
	struct worktree_file wf;
	struct dircleaf *old, *leaf;
	const uint8_t *indexsha = NULL;
	uint8_t sha[HASH_BIN_SIZE];
	uint32_t mode;

	old = index_find(index, path);
	if (old != NULL)
		indexsha = old->sha;
	if (worktree_read(path, SIZE_MAX, indexsha, &wf) !=
	    WORKTREE_PRESENT) {
		fprintf(stderr, "fatal: pathspec '%s' did not match any "
		    "files\n", arg);
		exit(128);
	}

	if (S_ISLNK(wf.st.st_mode))
		mode = 0120000;
	else if (wf.st.st_mode & S_IXUSR)
		mode = 0100755;
	else
		mode = 0100644;

	loose_write(OBJ_BLOB, wf.data, wf.size, sha);

	index_remove_clashes(index, path);
	index_invalidate(index, path);
	leaf = index_add(index, path);
	memcpy(leaf->sha, sha, HASH_BIN_SIZE);
	leaf->mode = mode;
	index_set_stat(leaf, &wf.st);
	free(wf.data);
}

/* A path given to add */
struct add_arg {
	char	path[PATH_MAX];	/* From the top of the work tree */
	bool	dir_only;	/* Given with a trailing slash */
	bool	skip;		/* In a .git directory */
};

int
add_main(int argc, char *argv[])
{
	struct indextree index;
	struct add_arg *args;
	char prefix[PATH_MAX];
	int lockfd;

	argc--; argv++;

	if (argc == 2 && (strcmp(argv[1], "-h") == 0 ||
	    strcmp(argv[1], "--help") == 0)) {
		add_usage(stdout);
		return (0);
	}
	if (argc < 2) {
		fprintf(stderr, "Nothing specified, nothing added.\n"
		    "hint: Maybe you wanted to say 'git add .'?\n");
		return (0);
	}

	if (git_repository_path() != 0) {
		fprintf(stderr, "fatal: not a git repository (or any of the "
		    "parent directories): .git\n");
		return (128);
	}
	if (config_parser() != 0)
		return (128);
	if (!worktree_require())
		return (128);
	if (!worktree_prefix(prefix, sizeof(prefix))) {
		fprintf(stderr, "fatal: this operation must be run in a work "
		    "tree\n");
		return (128);
	}

	args = calloc(argc, sizeof(*args));
	if (args == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	for (int i = 1; i < argc; i++) {
		args[i].dir_only = worktree_path_parse(prefix, argv[i],
		    args[i].path, sizeof(args[i].path));
		/* As git, a path in a .git directory is passed over */
		args[i].skip = args[i].path[0] != '\0' &&
		    !worktree_name_valid(args[i].path);
	}

	lockfd = index_lock(true);
	if (lockfd == -1)
		return (128);
	index_load(&index);

	for (int i = 1; i < argc; i++)
		if (!args[i].skip)
			add_check(&index, argv[i], args[i].path,
			    args[i].dir_only);
	for (int i = 1; i < argc; i++)
		if (!args[i].skip)
			add_one(&index, argv[i], args[i].path);

	index_commit(&index, lockfd);
	index_free(&index);
	free(args);
	return (0);
}
