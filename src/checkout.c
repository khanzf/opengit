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
 * ogit checkout: restore files in the work tree, or switch branches, as git
 * does. One file at a time can be restored from the index so far.
 */

#include <sys/stat.h>
#include <errno.h>
#include <getopt.h>
#include <libgen.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "lib/common.h"
#include "lib/commit.h"
#include "lib/index.h"
#include "lib/ini.h"
#include "lib/ref.h"
#include "lib/tree.h"
#include "lib/worktree.h"
#include "checkout.h"

#define CHECKOUT_MAX_PEEL	32

/* What the arguments ask for */
struct checkout_args {
	bool	  has_rev;		/* Else paths come from the index */
	char	  rev[HASH_SIZE + 1];	/* A commit, or a tree for paths */
	const char *name;		/* The revision as given */
	char	**paths;
	int	  npaths;
	bool	  dashdash;		/* Given "--", so git counts nothing */
};

static struct option long_options[] =
{
	{NULL, 0, NULL, 0}
};

static void
checkout_usage(FILE *fp)
{
	fprintf(fp, "usage: ogit checkout [<options>] <branch>\n"
	    "   or: ogit checkout [<options>] [<branch>] -- <file>...\n");
}

/* Follow tags in sha to what they point at. Return its type, -1 if none */
static int
checkout_peel(char *sha)
{
	char target[HASH_SIZE + 1];

	for (int i = 0; i < CHECKOUT_MAX_PEEL; i++) {
		if (!commit_peel_tag(sha, target))
			break;
		strlcpy(sha, target, HASH_SIZE + 1);
	}
	return (ref_object_exists(sha) ? ref_object_type(sha) : -1);
}

/* Resolve name to a commit or tree in sha. Return false if it is neither */
static bool
checkout_resolve(const char *name, char *sha)
{
	int type;

	if (!ref_resolve(name, sha))
		return (false);
	type = checkout_peel(sha);
	return (type == OBJ_COMMIT || type == OBJ_TREE);
}

/*
 * Where the current directory is below the top of the work tree, as
 * "dir/sub", or "" at the top. Return false outside the work tree.
 */
static bool
checkout_prefix(char *prefix, size_t size)
{
	const char *root = worktree_root();
	char cwd[PATH_MAX];
	size_t len;

	if (getcwd(cwd, sizeof(cwd)) == NULL) {
		fprintf(stderr, "fatal: unable to get the current directory: "
		    "%s\n", strerror(errno));
		exit(128);
	}
	len = strcmp(root, "/") == 0 ? 0 : strlen(root);
	if (strncmp(cwd, root, len) != 0 ||
	    (cwd[len] != '\0' && cwd[len] != '/'))
		return (false);
	strlcpy(prefix, cwd[len] == '/' ? cwd + len + 1 : cwd + len, size);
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
checkout_normalize(const char *base, const char *path, char *out,
    size_t size)
{
	char joined[PATH_MAX * 2];
	const char *part, *slash;
	size_t len = 0, partlen;

	if ((size_t)snprintf(joined, sizeof(joined), "%s/%s", base, path) >=
	    sizeof(joined))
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
		memcpy(out + len, part, partlen);
		len += partlen;
		out[len] = '\0';
	}
	return (true);
}

/* Make an absolute path relative to the work tree. Return false if outside */
static bool
checkout_from_root(const char *abspath, char *out, size_t size)
{
	const char *root = worktree_root();
	char norm[PATH_MAX], real[PATH_MAX], dir[PATH_MAX];
	size_t len = strcmp(root, "/") == 0 ? 0 : strlen(root);

	/* "/" has no parts, so this only resolves "." and ".." */
	if (!checkout_normalize("", abspath, norm + 1, sizeof(norm) - 1))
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
		if ((size_t)snprintf(norm, sizeof(norm), "%s/%s", real,
		    basename(dir)) >= sizeof(norm))
			return (false);
		if (strncmp(norm, root, len) != 0 ||
		    (norm[len] != '\0' && norm[len] != '/'))
			return (false);
	}
	strlcpy(out, norm[len] == '/' ? norm + len + 1 : norm + len, size);
	return (true);
}

/*
 * Turn arg, given in the directory prefix, into a path from the top of the
 * work tree. Return whether it ends in '/'. Exit on a bad one.
 */
static bool
checkout_path_parse(const char *prefix, const char *arg, char *out,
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
		ok = checkout_from_root(path, out, size);
	else
		ok = checkout_normalize(prefix, path, out, size);
	if (!ok) {
		fprintf(stderr, "fatal: %s: '%s' is outside repository at "
		    "'%s'\n", arg, arg, worktree_root());
		exit(128);
	}
	/* "a.c/" names a directory, so no file, as in git */
	return (path[0] != '\0' && path[strlen(path) - 1] == '/');
}

/* Whether a name from the index is safe to write: no "..", ".git" or "" */
static bool
checkout_name_valid(const char *name)
{
	char part[PATH_MAX];
	const char *slash;

	for (;;) {
		slash = strchr(name, '/');
		if (slash == NULL)
			return (tree_name_valid(name));
		if ((size_t)(slash - name) >= sizeof(part))
			return (false);
		memcpy(part, name, slash - name);
		part[slash - name] = '\0';
		if (!tree_name_valid(part))
			return (false);
		name = slash + 1;
	}
}

/* Whether two stats are of the same file, unchanged in between */
static bool
checkout_same_stat(const struct stat *before, const struct stat *after)
{
	return (before->st_ino == after->st_ino &&
	    before->st_size == after->st_size &&
	    before->st_mode == after->st_mode &&
	    before->st_mtim.tv_sec == after->st_mtim.tv_sec &&
	    before->st_mtim.tv_nsec == after->st_mtim.tv_nsec &&
	    before->st_ctim.tv_sec == after->st_ctim.tv_sec &&
	    before->st_ctim.tv_nsec == after->st_ctim.tv_nsec);
}

/*
 * Whether the stat data says the file is the one the entry was made from.
 * Times count to the second and dev not at all, as git is built by default.
 */
static bool
checkout_stat_match(const struct dircleaf *leaf, const struct stat *st,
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

/*
 * Whether the work tree already has what the entry says, as git decides:
 * by stat data, and by content only when the file changed in the second the
 * index was written. With refresh, a file whose stat data differs is also
 * compared, and its data refreshed if it is the same, as git does for the
 * entries it does not write.
 */
static bool
checkout_up_to_date(struct dircleaf *leaf, const struct timespec *index_time,
    bool filemode, bool refresh)
{
	struct stat st, again;
	size_t blocked;

	if (worktree_lstat(leaf->name, &st, &blocked) != WORKTREE_PRESENT)
		return (false);
	if (leaf->mode == TREE_MODE_GITLINK)
		return (S_ISDIR(st.st_mode));
	if (checkout_stat_match(leaf, &st, filemode)) {
		/* Racy: changed in the second the index was written */
		if (index_time != NULL &&
		    leaf->mtime_sec < (uint32_t)index_time->tv_sec)
			return (true);
	} else if (!refresh)
		return (false);
	if (!worktree_matches(leaf->name, leaf->mode, leaf->sha, filemode))
		return (false);
	/* Changed while being compared: write it again */
	if (worktree_lstat(leaf->name, &again, &blocked) != WORKTREE_PRESENT ||
	    !checkout_same_stat(&st, &again))
		return (false);
	index_set_stat(leaf, &again);
	return (true);
}

/* Whether the entry is one git leaves out of a checkout */
static bool
checkout_skipped(const struct dircleaf *leaf)
{
	return (leaf->isextended && (leaf->flags2 & DIRC_SKIP_WORKTREE));
}

static bool
checkout_intent(const struct dircleaf *leaf)
{
	return (leaf->isextended && (leaf->flags2 & DIRC_INTENT_TO_ADD));
}

/*
 * Pick the index entries for path, one unless it is unmerged. Print git's
 * error and return its exit status if there are none or it is unmerged.
 */
static int
checkout_select(const struct indextree *index, const char *path,
    const char *arg, bool dir_only, bool *selected)
{
	const struct dircleaf *leaf;
	size_t len = strlen(path);
	bool found = false, dir = false;
	int ret = 0;

	for (int i = 0; i < index->entries; i++) {
		leaf = &index->dircleaf[i];
		if (checkout_skipped(leaf))
			continue;
		if (!dir_only && strcmp(leaf->name, path) == 0)
			selected[i] = found = true;
		else if (len == 0 || (strncmp(leaf->name, path, len) == 0 &&
		    leaf->name[len] == '/'))
			dir = true;
	}
	if (!found && dir) {
		fprintf(stderr, "fatal: only a single file can be checked out "
		    "for now, not a directory: '%s'\n", arg);
		return (128);
	}
	if (!found) {
		fprintf(stderr, "error: pathspec '%s' did not match any "
		    "file(s) known to git\n", arg);
		return (1);
	}

	for (int i = 0; i < index->entries; i++) {
		leaf = &index->dircleaf[i];
		if (!selected[i])
			continue;
		if (INDEX_STAGE(leaf) != 0 && (i == 0 ||
		    strcmp(leaf[-1].name, leaf->name) != 0)) {
			fprintf(stderr, "error: path '%s' is unmerged\n",
			    leaf->name);
			ret = 1;
		}
		if (!checkout_name_valid(leaf->name)) {
			fprintf(stderr, "error: invalid path '%s'\n",
			    leaf->name);
			return (128);
		}
	}
	return (ret);
}

/* Write the selected entries that differ, and count them in *nupdated */
static void
checkout_write(struct indextree *index, const bool *selected,
    const struct timespec *index_time, bool filemode, int *nupdated)
{
	struct dircleaf *leaf;
	struct stat st;
	size_t blocked;

	for (int i = 0; i < index->entries; i++) {
		leaf = &index->dircleaf[i];
		if (!selected[i])
			continue;
		/* git writes an intent-to-add file as it is, leaving its stat */
		if (!checkout_intent(leaf) &&
		    checkout_up_to_date(leaf, index_time, filemode, false))
			continue;
		worktree_checkout(leaf->name, leaf->mode, leaf->sha);
		(*nupdated)++;
		if (!checkout_intent(leaf) && leaf->mode != TREE_MODE_GITLINK &&
		    worktree_lstat(leaf->name, &st, &blocked) ==
		    WORKTREE_PRESENT)
			index_set_stat(leaf, &st);
	}
}

/* Refresh the stat data of the other entries whose content is unchanged */
static void
checkout_refresh(struct indextree *index, const bool *selected,
    const struct timespec *index_time, bool filemode)
{
	struct dircleaf *leaf;

	for (int i = 0; i < index->entries; i++) {
		leaf = &index->dircleaf[i];
		if (selected[i] || INDEX_STAGE(leaf) != 0 ||
		    checkout_skipped(leaf) || checkout_intent(leaf) ||
		    leaf->mode == TREE_MODE_GITLINK)
			continue;
		checkout_up_to_date(leaf, index_time, filemode, true);
	}
}

/*
 * Copy one file from the index, or later from a revision into the index
 * too, to the work tree
 */
static int
checkout_paths(const struct checkout_args *args)
{
	struct indextree index;
	struct timespec index_time, *itime = NULL;
	char prefix[PATH_MAX], path[PATH_MAX], indexpath[PATH_MAX];
	struct stat st;
	bool *selected, dir_only, filemode = true;
	int lockfd, nupdated = 0, ret;

	if (args->has_rev) {
		/* TODO: read the revision's tree into the index too */
		fprintf(stderr, "fatal: checking out paths from a commit is "
		    "not implemented yet\n");
		return (128);
	}
	for (struct section *s = sections; s != NULL; s = s->next) {
		if (s->type == CORE && s->bare == TRUE) {
			fprintf(stderr, "fatal: this operation must be run in "
			    "a work tree\n");
			return (128);
		}
		if (s->type == CORE && s->filemode == FALSE)
			filemode = false;
	}
	if (!checkout_prefix(prefix, sizeof(prefix))) {
		fprintf(stderr, "fatal: this operation must be run in a work "
		    "tree\n");
		return (128);
	}

	if (args->npaths > 1) {
		fprintf(stderr, "fatal: only a single file can be checked out "
		    "for now\n");
		return (128);
	}
	dir_only = checkout_path_parse(prefix, args->paths[0], path,
	    sizeof(path));

	/* Held from reading the index until the new one is in place */
	lockfd = index_lock(true);
	if (lockfd == -1)
		return (128);
	snprintf(indexpath, sizeof(indexpath), "%s/index", dotgitpath);
	if (stat(indexpath, &st) == 0) {
		index_time = st.st_mtim;
		itime = &index_time;
	}
	index_load(&index);
	selected = calloc(index.entries > 0 ? index.entries : 1,
	    sizeof(*selected));
	if (selected == NULL) {
		fprintf(stderr, "fatal: out of memory\n");
		exit(128);
	}

	ret = checkout_select(&index, path, args->paths[0], dir_only,
	    selected);
	if (ret == 0) {
		checkout_write(&index, selected, itime, filemode, &nupdated);
		checkout_refresh(&index, selected, itime, filemode);
		index_commit(&index, lockfd);
		if (!args->dashdash)
			fprintf(stderr, "Updated %d path%s from the index\n",
			    nupdated, nupdated == 1 ? "" : "s");
	} else
		index_unlock(lockfd);

	free(selected);
	index_free(&index);
	return (ret);
}

/* Switch the work tree, index and HEAD to the branch or commit */
static int
checkout_switch(const struct checkout_args *args)
{
	/* TODO: two-way switch as merge does, then point HEAD */
	(void)args;
	fprintf(stderr, "fatal: switching branches is not implemented yet\n");
	return (128);
}

/*
 * Sort the arguments into a revision and paths, as git does. Before "--"
 * there may be one revision, and after it only paths. Without "--", a first
 * argument that is a revision is one, and the rest are paths.
 */
static int
checkout_parse(char **before, int nbefore, char **after, int nafter,
    bool dashdash, struct checkout_args *args)
{
	struct stat st;

	memset(args, 0, sizeof(*args));
	if (dashdash) {
		if (nbefore > 1) {
			fprintf(stderr, "fatal: only one reference expected, "
			    "%d given.\n", nbefore);
			return (128);
		}
		if (nbefore == 1) {
			if (!checkout_resolve(before[0], args->rev)) {
				fprintf(stderr, "fatal: invalid reference: "
				    "%s\n", before[0]);
				return (128);
			}
			args->has_rev = true;
			args->name = before[0];
		}
		args->paths = after;
		args->npaths = nafter;
		args->dashdash = true;
		return (0);
	}
	if (nbefore > 0 && checkout_resolve(before[0], args->rev)) {
		/* With paths after it, it must not also be a file */
		if (nbefore > 1 && lstat(before[0], &st) == 0) {
			fprintf(stderr, "fatal: ambiguous argument '%s': both "
			    "revision and filename\n"
			    "Use '--' to separate paths from revisions, like "
			    "this:\n"
			    "'git <command> [<revision>...] -- [<file>...]'\n",
			    before[0]);
			return (128);
		}
		args->has_rev = true;
		args->name = before[0];
		before++;
		nbefore--;
	}
	args->paths = before;
	args->npaths = nbefore;
	return (0);
}

int
checkout_main(int argc, char *argv[])
{
	struct checkout_args args;
	char **after;
	int ch, dashdash, nafter, ret;

	argc--; argv++;

	/* Options come only before "--" */
	for (dashdash = 1; dashdash < argc; dashdash++)
		if (strcmp(argv[dashdash], "--") == 0)
			break;
	after = argv + dashdash + 1;
	nafter = dashdash < argc ? argc - dashdash - 1 : 0;

	opterr = 0;	/* Errors are reported below, worded as git does */
	while ((ch = getopt_long(dashdash, argv, "h", long_options,
	    NULL)) != -1)
		switch (ch) {
		case 'h':
			checkout_usage(stdout);
			return (0);
		default:
			if (optopt != 0)
				fprintf(stderr, "error: unknown switch `%c'\n",
				    optopt);
			else
				fprintf(stderr, "error: unknown option `%s'\n",
				    argv[optind - 1] + 2);
			checkout_usage(stderr);
			return (129);
		}

	if (git_repository_path() != 0) {
		fprintf(stderr, "fatal: not a git repository (or any of the "
		    "parent directories): .git\n");
		return (128);
	}
	if (config_parser() != 0)
		return (128);

	ret = checkout_parse(argv + optind, dashdash - optind, after, nafter,
	    dashdash < argc, &args);
	if (ret != 0)
		return (ret);

	if (args.npaths > 0)
		return (checkout_paths(&args));
	if (args.has_rev)
		return (checkout_switch(&args));
	/* TODO: git reports how the branch compares with its upstream */
	return (0);
}
