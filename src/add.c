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
add_work_tree(void)
{
	for (struct section *s = sections; s != NULL; s = s->next) {
		if (s->type == CORE && s->bare == TRUE) {
			fprintf(stderr, "fatal: this operation must be run in "
			    "a work tree\n");
			return (false);
		}
	}
	return (true);
}

static bool
add_at_top(void)
{
	char cwd[PATH_MAX];

	if (getcwd(cwd, sizeof(cwd)) == NULL) {
		fprintf(stderr, "fatal: unable to get the current directory: "
		    "%s\n", strerror(errno));
		exit(128);
	}
	return (strcmp(cwd, worktree_root()) == 0);
}

static void
add_check(const struct indextree *index, const char *path)
{
	enum worktree_state state;
	struct stat st;
	struct dircleaf *old;
	size_t blocked;

	if (path[0] == '\0') {
		fprintf(stderr, "fatal: empty string is not a valid pathspec. "
		    "please use . instead if you meant to match all paths\n");
		exit(128);
	}
	if (strchr(path, '/') != NULL) {
		fprintf(stderr, "fatal: ogit add: only files in the current "
		    "directory are supported for now\n");
		exit(128);
	}
	old = index_find(index, path);
	if (old != NULL && INDEX_STAGE(old) != 0) {
		fprintf(stderr, "fatal: ogit add: resolving a conflict is not "
		    "supported yet: '%s'\n", path);
		exit(128);
	}
	state = worktree_lstat(path, &st, &blocked);
	if (state == WORKTREE_MISSING && old != NULL) {
		fprintf(stderr, "fatal: ogit add: staging a deleted file is "
		    "not supported yet: '%s'\n", path);
		exit(128);
	}
	if (state != WORKTREE_PRESENT) {
		fprintf(stderr, "fatal: pathspec '%s' did not match any "
		    "files\n", path);
		exit(128);
	}
	if (S_ISDIR(st.st_mode)) {
		fprintf(stderr, "fatal: ogit add: adding directories is not "
		    "supported yet: '%s'\n", path);
		exit(128);
	}
	if (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) {
		fprintf(stderr, "fatal: ogit add: unable to add '%s': not a "
		    "regular file or symlink\n", path);
		exit(128);
	}
}

static void
add_one(struct indextree *index, const char *path)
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
		    "files\n", path);
		exit(128);
	}

	if (S_ISLNK(wf.st.st_mode))
		mode = 0120000;
	else if (wf.st.st_mode & S_IXUSR)
		mode = 0100755;
	else
		mode = 0100644;

	loose_write(OBJ_BLOB, wf.data, wf.size, sha);

	leaf = index_add(index, path);
	memcpy(leaf->sha, sha, HASH_BIN_SIZE);
	leaf->mode = mode;
	index_set_stat(leaf, &wf.st);
	free(wf.data);
}

int
add_main(int argc, char *argv[])
{
	struct indextree index;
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
	if (!add_work_tree())
		return (128);
	if (!add_at_top()) {
		fprintf(stderr, "fatal: ogit add: only works at the top of "
		    "the work tree for now\n");
		return (128);
	}

	lockfd = index_lock(true);
	if (lockfd == -1)
		return (128);
	index_load(&index);

	for (int i = 1; i < argc; i++)
		add_check(&index, argv[i]);
	for (int i = 1; i < argc; i++)
		add_one(&index, argv[i]);

	if (index.treeleaf != NULL)
		index.treeleaf->entry_count = -1;

	index_commit(&index, lockfd);
	index_free(&index);
	return (0);
}
