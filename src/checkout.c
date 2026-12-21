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

#include <sys/param.h>
#include <sys/stat.h>
#include <errno.h>
#include <getopt.h>
#include <libgen.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "lib/common.h"
#include "lib/commit.h"
#include "lib/index.h"
#include "lib/ini.h"
#include "lib/progress.h"
#include "lib/ref.h"
#include "lib/tree.h"
#include "lib/twoway.h"
#include "lib/worktree.h"
#include "checkout.h"

#define CHECKOUT_MAX_PEEL	32

/* A refresh thread takes at least this many entries, and so many at most */
#define CHECKOUT_REFRESH_MIN		1000
#define CHECKOUT_REFRESH_THREADS	8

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
 * Whether the work tree already has what the entry says, as git decides:
 * by stat data, and by content only when the file changed in the second the
 * index was written. With refresh, a file whose stat data differs is also
 * compared, and its data refreshed if it is the same, as git does for the
 * entries it does not write. A file that cannot be looked at or read is not
 * up to date, as for git: this runs after the work tree has changed.
 */
static bool
checkout_up_to_date(struct dircleaf *leaf, const struct timespec *index_time,
    bool filemode, bool refresh)
{
	struct stat st, again;

	if (!worktree_lstat_try(leaf->name, &st))
		return (false);
	if (leaf->mode == TREE_MODE_GITLINK)
		return (S_ISDIR(st.st_mode));
	if (index_stat_match(leaf, &st, filemode)) {
		/* Racy: changed in the second the index was written */
		if (index_time != NULL &&
		    leaf->mtime_sec < (uint32_t)index_time->tv_sec)
			return (true);
	} else if (!refresh)
		return (false);
	if (!worktree_matches_try(leaf->name, leaf->mode, leaf->sha,
	    leaf->size, filemode))
		return (false);
	/* Changed while being compared: write it again */
	if (!worktree_lstat_try(leaf->name, &again) ||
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

	for (int i = 0; i < index->entries; i++) {
		leaf = &index->dircleaf[i];
		if (!selected[i])
			continue;
		/* git writes an intent-to-add file as is, leaving its stat */
		if (!checkout_intent(leaf) &&
		    checkout_up_to_date(leaf, index_time, filemode, false))
			continue;
		worktree_checkout(leaf->name, leaf->mode, leaf->sha, &st);
		(*nupdated)++;
		if (!checkout_intent(leaf) && leaf->mode != TREE_MODE_GITLINK)
			index_set_stat(leaf, &st);
	}
}

/* The entries from first up to last one refresh thread looks at */
struct checkout_refresh_part {
	const struct indextree	*index;
	const bool		*selected;
	const struct timespec	*index_time;
	bool			 filemode;
	bool			*fresh;
	int			 first;
	int			 last;
	pthread_t		 thread;
	bool			 started;
};

/* Whether the refresh looks at the entry's stat data */
static bool
checkout_refreshed(const struct dircleaf *leaf, bool selected)
{
	return (!selected && INDEX_STAGE(leaf) == 0 && !checkout_skipped(leaf) &&
	    !checkout_intent(leaf) && leaf->mode != TREE_MODE_GITLINK);
}

/*
 * In a thread: mark in fresh the entries of the part whose stat data says
 * they are up to date, as git preloads the index. Only stat data is looked
 * at, and nothing is changed but fresh.
 */
static void *
checkout_refresh_part(void *arg)
{
	struct checkout_refresh_part *part = arg;
	const struct dircleaf *leaf;
	struct stat st;

	for (int i = part->first; i < part->last; i++) {
		leaf = &part->index->dircleaf[i];
		if (!checkout_refreshed(leaf, part->selected[i]))
			continue;
		/* Racy: changed in the second the index was written */
		if (part->index_time != NULL &&
		    worktree_lstat_try(leaf->name, &st) &&
		    index_stat_match(leaf, &st, part->filemode) &&
		    leaf->mtime_sec < (uint32_t)part->index_time->tv_sec)
			part->fresh[i] = true;
	}
	worktree_forget();
	return (NULL);
}

/*
 * Mark in fresh the entries whose stat data says they are up to date,
 * sharing them among threads when there are enough
 */
static void
checkout_refresh_fresh(const struct indextree *index, const bool *selected,
    const struct timespec *index_time, bool filemode, bool *fresh)
{
	struct checkout_refresh_part part[CHECKOUT_REFRESH_THREADS];
	long ncpu;
	int nthreads;

	ncpu = sysconf(_SC_NPROCESSORS_ONLN);
	nthreads = (int)MIN(MAX(ncpu, 1), CHECKOUT_REFRESH_THREADS);
	nthreads = MIN(nthreads, index->entries / CHECKOUT_REFRESH_MIN);
	if (nthreads < 2)
		return;
	for (int t = 0; t < nthreads; t++) {
		part[t].index = index;
		part[t].selected = selected;
		part[t].index_time = index_time;
		part[t].filemode = filemode;
		part[t].fresh = fresh;
		part[t].first = (int)(((long)index->entries * t) / nthreads);
		part[t].last = (int)(((long)index->entries * (t + 1)) /
		    nthreads);
	}
	/* This thread takes the first part, and any a thread cannot */
	for (int t = 1; t < nthreads; t++)
		part[t].started = pthread_create(&part[t].thread, NULL,
		    checkout_refresh_part, &part[t]) == 0;
	checkout_refresh_part(&part[0]);
	for (int t = 1; t < nthreads; t++) {
		if (part[t].started)
			pthread_join(part[t].thread, NULL);
		else
			checkout_refresh_part(&part[t]);
	}
}

/*
 * Refresh the stat data of the other entries whose content is unchanged.
 * Unless NULL, stale gets the entries the work tree may differ from: those
 * found changed, and those not refreshed, intent-to-add and submodules.
 * Threads first find those up to date by stat data, the rest are looked
 * at here.
 */
static void
checkout_refresh(struct indextree *index, const bool *selected,
    const struct timespec *index_time, bool filemode, bool *stale)
{
	struct dircleaf *leaf;
	bool *fresh;

	fresh = calloc(index->entries + 1, sizeof(*fresh));
	if (fresh == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	checkout_refresh_fresh(index, selected, index_time, filemode, fresh);
	for (int i = 0; i < index->entries; i++) {
		leaf = &index->dircleaf[i];
		if (selected[i] || INDEX_STAGE(leaf) != 0 ||
		    checkout_skipped(leaf) || fresh[i])
			continue;
		if (checkout_intent(leaf) || leaf->mode == TREE_MODE_GITLINK) {
			if (stale != NULL)
				stale[i] = true;
			continue;
		}
		if (!checkout_up_to_date(leaf, index_time, filemode, true) &&
		    stale != NULL)
			stale[i] = true;
	}
	free(fresh);
}

/* Whether core.filemode is on, refusing a bare repository */
static bool
checkout_work_tree(bool *filemode)
{
	*filemode = true;
	for (struct section *s = sections; s != NULL; s = s->next) {
		if (s->type == CORE && s->bare == TRUE) {
			fprintf(stderr, "fatal: this operation must be run in "
			    "a work tree\n");
			return (false);
		}
		if (s->type == CORE && s->filemode == FALSE)
			*filemode = false;
	}
	return (true);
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
	bool *selected, dir_only, filemode;
	int lockfd, nupdated = 0, ret;

	if (args->has_rev) {
		/* TODO: read the revision's tree into the index too */
		fprintf(stderr, "fatal: checking out paths from a commit is "
		    "not implemented yet\n");
		return (128);
	}
	if (!checkout_work_tree(&filemode))
		return (128);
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
		checkout_refresh(&index, selected, itime, filemode, NULL);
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

/* What HEAD is before a switch */
struct checkout_head {
	bool	on_branch;		/* A symref, else detached */
	char	ref[PATH_MAX];		/* What it points to, on a branch */
	char	sha[HASH_SIZE + 1];
};

/* One file of a tree, for the list of local changes */
struct checkout_item {
	char		*path;
	unsigned	 mode;
	uint8_t		 sha[HASH_BIN_SIZE];
};

struct checkout_items {
	struct checkout_item	*item;
	size_t			 n;
	size_t			 cap;
};

/* Refs to walk from, for the commits a detached HEAD leaves behind */
struct checkout_refs {
	char	**sha;
	size_t	  n;
};

/* Print what, then sha's short ID and subject, on stderr */
static void
checkout_print_commit(const char *what, const char *sha)
{
	struct commitcontent cc;
	char *subject;

	if (!commit_read(sha, &cc)) {
		fprintf(stderr, "%s %.*s\n", what, ref_abbrev(sha), sha);
		return;
	}
	subject = commit_subject(&cc);
	fprintf(stderr, "%s %.*s %s\n", what, ref_abbrev(sha), sha, subject);
	free(subject);
	free_commitcontent(&cc);
}

/* ref_foreach_cb: keep the commit each ref points at */
static void
checkout_add_ref(const char *name, const char *sha, void *arg)
{
	struct checkout_refs *refs = arg;
	char commit[HASH_SIZE + 1];

	(void)name;
	strlcpy(commit, sha, sizeof(commit));
	if (checkout_peel(commit) != OBJ_COMMIT)
		return;
	refs->sha = commit_alloc(refs->sha, refs->n + 1, sizeof(*refs->sha));
	refs->sha[refs->n] = strdup(commit);
	if (refs->sha[refs->n] == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	refs->n++;
}

/*
 * Warn about commits only the detached HEAD old reached, now that HEAD is
 * at new, as git does. Return false if there are none.
 */
static bool
checkout_orphans(const char *old, const char *new)
{
	struct checkout_refs refs = { 0 };
	struct commit_apart apart;
	const char *left[1] = { old };
	size_t shown;

	ref_foreach(checkout_add_ref, &refs);
	checkout_add_ref("HEAD", new, &refs);
	commit_apart(left, 1, (const char *const *)refs.sha, refs.n, true,
	    &apart);
	for (size_t i = 0; i < refs.n; i++)
		free(refs.sha[i]);
	free(refs.sha);
	if (apart.nlisted == 0) {
		commit_apart_free(&apart);
		return (false);
	}

	fprintf(stderr, "Warning: you are leaving %zu commit%s behind, not "
	    "connected to\nany of your branches:\n\n", apart.nlisted,
	    apart.nlisted == 1 ? "" : "s");
	/* Four are shown, or all five rather than "1 more" */
	shown = apart.nlisted == 5 ? 5 : MIN(apart.nlisted, 4);
	for (size_t i = 0; i < shown; i++)
		checkout_print_commit(" ", apart.left[i]);
	if (shown < apart.nlisted)
		fprintf(stderr, " ... and %zu more.\n",
		    apart.nlisted - shown);
	fprintf(stderr, "\nIf you want to keep %s by creating a new branch, "
	    "this may be a good time\nto do so with:\n\n"
	    " git branch <new-branch-name> %.*s\n\n",
	    apart.nlisted == 1 ? "it" : "them", ref_abbrev(old), old);
	commit_apart_free(&apart);
	return (true);
}

static void
checkout_items_add(struct checkout_items *items, const char *path,
    unsigned mode, const uint8_t *sha)
{
	struct checkout_item *item;

	if (items->n == items->cap) {
		items->cap = items->cap > 0 ? items->cap * 2 : 256;
		items->item = commit_alloc(items->item, items->cap,
		    sizeof(*items->item));
	}
	item = &items->item[items->n++];
	item->path = strdup(path);
	if (item->path == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	item->mode = mode;
	memcpy(item->sha, sha, HASH_BIN_SIZE);
}

/* Add every file of the tree sha, its paths under path, len bytes long */
static void
checkout_tree_items(const uint8_t *sha, char *path, size_t len,
    struct checkout_items *items)
{
	struct tree tree;
	size_t sublen;

	tree_read(sha, &tree);
	for (size_t i = 0; i < tree.n; i++) {
		sublen = len + (len > 0) + strlen(tree.entries[i].name);
		if (sublen >= PATH_MAX) {
			fprintf(stderr, "fatal: path too long in tree\n");
			exit(128);
		}
		snprintf(path + len, PATH_MAX - len, "%s%s", len > 0 ? "/" : "",
		    tree.entries[i].name);
		if (tree.entries[i].mode == TREE_MODE_DIR)
			checkout_tree_items(tree.entries[i].sha, path, sublen,
			    items);
		else
			checkout_items_add(items, path, tree.entries[i].mode,
			    tree.entries[i].sha);
		path[len] = '\0';
	}
	tree_free(&tree);
}

static int
checkout_item_cmp(const void *first, const void *second)
{
	return (strcmp(((const struct checkout_item *)first)->path,
	    ((const struct checkout_item *)second)->path));
}

/* Whether two modes are of the same type, file, symlink or submodule */
static bool
checkout_same_type(unsigned first, unsigned second)
{
	return ((first & 0170000) == (second & 0170000));
}

/*
 * How the work tree differs from the index entry leaf: 'D' if the file is
 * gone, 'T' if it is another type, 'M' if changed, or 0. As in git, one
 * that cannot be looked at is gone, and one that cannot be read changed.
 */
static char
checkout_worktree_status(const struct dircleaf *leaf,
    const struct timespec *index_time, bool filemode)
{
	struct stat st;
	unsigned mode;

	if (checkout_skipped(leaf))
		return (0);
	if (!worktree_lstat_try(leaf->name, &st))
		return ('D');
	if (leaf->mode == TREE_MODE_GITLINK)
		return (S_ISDIR(st.st_mode) ? 0 : 'T');
	if (S_ISDIR(st.st_mode))
		return ('D');
	mode = S_ISLNK(st.st_mode) ? TREE_MODE_LINK : TREE_MODE_FILE;
	if (!checkout_same_type(mode, leaf->mode))
		return ('T');
	if (checkout_intent(leaf))
		return (0);
	if (index_stat_clean(leaf, &st, index_time) ||
	    worktree_matches_try(leaf->name, leaf->mode, leaf->sha,
	    leaf->size, filemode))
		return (0);
	return ('M');
}

static void
checkout_print_status(char status, const char *path)
{
	char *quoted;

	quoted = common_quote_path(path);
	printf("%c\t%s\n", status, quoted);
	free(quoted);
}

/*
 * List how the index and work tree differ from the commit sha, as git does
 * after a switch: "M", "A", "D" or "T", a tab and the path from the top.
 * The index has no unmerged paths. Only the entries stale marks are looked
 * at in the work tree, all of them if stale is NULL.
 */
static void
checkout_show_changes(const char *sha, const struct indextree *index,
    const struct timespec *index_time, bool filemode, const bool *stale)
{
	struct checkout_items items = { 0 };
	struct checkout_item *item;
	const struct dircleaf *leaf;
	uint8_t tree[HASH_BIN_SIZE];
	char path[PATH_MAX] = "", status;
	unsigned mode;
	size_t pos = 0;
	int next = 0, cmp;

	twoway_commit_tree(sha, tree);
	checkout_tree_items(tree, path, 0, &items);
	qsort(items.item, items.n, sizeof(*items.item), checkout_item_cmp);

	while (pos < items.n || next < index->entries) {
		item = pos < items.n ? &items.item[pos] : NULL;
		leaf = next < index->entries ? &index->dircleaf[next] : NULL;
		if (item == NULL)
			cmp = 1;
		else if (leaf == NULL)
			cmp = -1;
		else
			cmp = strcmp(item->path, leaf->name);
		if (cmp < 0) {
			checkout_print_status('D', item->path);
			pos++;
			continue;
		}
		next++;
		status = stale != NULL && !stale[leaf - index->dircleaf] ? 0 :
		    checkout_worktree_status(leaf, index_time, filemode);
		if (cmp > 0) {
			/* Added, unless the work tree no longer has it */
			if (status != 'D')
				checkout_print_status('A', leaf->name);
			continue;
		}
		pos++;
		mode = twoway_index_mode(leaf);
		if (status == 0 && !checkout_same_type(item->mode, mode))
			status = 'T';
		else if (status == 0 && (item->mode != mode ||
		    memcmp(item->sha, leaf->sha, HASH_BIN_SIZE) != 0))
			status = 'M';
		if (status != 0)
			checkout_print_status(status, leaf->name);
	}

	for (size_t i = 0; i < items.n; i++)
		free(items.item[i].path);
	free(items.item);
}

/*
 * Map ref through a fetch refspec, its source and destination patterns with
 * one '*' each, into out. Return false if it does not match.
 */
static bool
checkout_map_refspec(const char *refspec, const char *ref, char *out,
    size_t size)
{
	const char *colon, *srcstar, *dststar;
	size_t srclen, prefix, suffix, reflen = strlen(ref);

	if (refspec[0] == '+')
		refspec++;
	colon = strchr(refspec, ':');
	if (colon == NULL)
		return (false);
	srclen = colon - refspec;
	srcstar = memchr(refspec, '*', srclen);
	dststar = strchr(colon + 1, '*');
	if (srcstar == NULL || dststar == NULL) {
		if (srcstar != NULL || dststar != NULL || srclen != reflen ||
		    strncmp(refspec, ref, srclen) != 0)
			return (false);
		return (strlcpy(out, colon + 1, size) < size);
	}
	prefix = srcstar - refspec;
	suffix = srclen - prefix - 1;
	if (reflen < prefix + suffix || strncmp(ref, refspec, prefix) != 0 ||
	    strncmp(ref + reflen - suffix, srcstar + 1, suffix) != 0)
		return (false);
	return ((size_t)snprintf(out, size, "%.*s%.*s%s",
	    (int)(dststar - colon - 1), colon + 1,
	    (int)(reflen - prefix - suffix), ref + prefix, dststar + 1) < size);
}

/* The ref the branch's upstream is fetched into. Return false if none */
static bool
checkout_upstream(const char *branch, char *upstream, size_t size)
{
	const struct section *found = NULL;

	for (struct section *s = sections; s != NULL; s = s->next)
		if (s->type == BRANCH && s->repo_name != NULL &&
		    strcmp(s->repo_name, branch) == 0)
			found = s;
	if (found == NULL || found->remote == NULL || found->merge == NULL)
		return (false);
	if (strcmp(found->remote, ".") == 0)
		return (strlcpy(upstream, found->merge, size) < size);
	for (struct section *s = sections; s != NULL; s = s->next)
		if (s->type == REMOTE && s->repo_name != NULL &&
		    s->fetch != NULL && strcmp(s->repo_name,
		    found->remote) == 0 && checkout_map_refspec(s->fetch,
		    found->merge, upstream, size))
			return (true);
	return (false);
}

/* Say how the branch, a name under refs/heads, compares with its upstream */
static void
checkout_tracking(const char *branch)
{
	char upstream[PATH_MAX], ref[PATH_MAX], mine[HASH_SIZE + 1];
	char theirs[HASH_SIZE + 1];
	const char *left[1] = { mine }, *right[1] = { theirs };
	const char *shown;
	struct commit_apart apart;

	if (!checkout_upstream(branch, upstream, sizeof(upstream)))
		return;
	shown = upstream;
	if (strncmp(shown, "refs/remotes/", 13) == 0)
		shown += 13;
	else if (strncmp(shown, "refs/heads/", 11) == 0)
		shown += 11;
	if (!ref_read(upstream, theirs)) {
		printf("Your branch is based on '%s', but the upstream is "
		    "gone.\n  (use \"git branch --unset-upstream\" to fixup)\n",
		    shown);
		return;
	}
	snprintf(ref, sizeof(ref), "refs/heads/%s", branch);
	if (!ref_read(ref, mine))
		return;
	commit_apart(left, 1, right, 1, false, &apart);
	if (apart.nleft == 0 && apart.nright == 0)
		printf("Your branch is up to date with '%s'.\n", shown);
	else if (apart.nright == 0)
		printf("Your branch is ahead of '%s' by %zu commit%s.\n"
		    "  (use \"git push\" to publish your local commits)\n",
		    shown, apart.nleft, apart.nleft == 1 ? "" : "s");
	else if (apart.nleft == 0)
		printf("Your branch is behind '%s' by %zu commit%s, and can be "
		    "fast-forwarded.\n"
		    "  (use \"git pull\" to update your local branch)\n",
		    shown, apart.nright, apart.nright == 1 ? "" : "s");
	else
		printf("Your branch and '%s' have diverged,\n"
		    "and have %zu and %zu different commits each, "
		    "respectively.\n"
		    "  (use \"git pull\" if you want to integrate the remote "
		    "branch with yours)\n", shown, apart.nleft, apart.nright);
	commit_apart_free(&apart);
}

/* Read HEAD. Return false if its branch has no commit yet */
static bool
checkout_read_head(struct checkout_head *head)
{
	memset(head, 0, sizeof(*head));
	head->on_branch = ref_read_symref("HEAD", head->ref,
	    sizeof(head->ref));
	return (ref_read("HEAD", head->sha));
}

/* The time the index was last written, NULL if it is not there */
static struct timespec *
checkout_index_time(struct timespec *when)
{
	char indexpath[PATH_MAX];
	struct stat st;

	snprintf(indexpath, sizeof(indexpath), "%s/index", dotgitpath);
	if (stat(indexpath, &st) != 0)
		return (NULL);
	*when = st.st_mtim;
	return (when);
}

/* Refuse an index with unmerged paths, listing them as git does */
static bool
checkout_index_resolved(void)
{
	struct indextree index;
	const struct dircleaf *leaf;
	bool resolved = true;

	index_load(&index);
	for (int i = 0; i < index.entries; i++) {
		leaf = &index.dircleaf[i];
		if (INDEX_STAGE(leaf) == 0 || (i > 0 &&
		    strcmp(leaf[-1].name, leaf->name) == 0))
			continue;
		printf("%s: needs merge\n", leaf->name);
		resolved = false;
	}
	index_free(&index);
	if (!resolved)
		fprintf(stderr, "error: you need to resolve your current "
		    "index first\n");
	return (resolved);
}

/*
 * What git says when staying where HEAD is, with no branch or "HEAD": the
 * local changes, and how the branch compares with its upstream
 */
static int
checkout_report(void)
{
	struct checkout_head head;
	struct indextree index;
	struct timespec index_time, *itime;
	bool filemode;

	if (!checkout_work_tree(&filemode))
		return (128);
	if (!checkout_read_head(&head))
		return (0);
	if (!checkout_index_resolved())
		return (1);
	itime = checkout_index_time(&index_time);
	index_load(&index);
	checkout_show_changes(head.sha, &index, itime, filemode, NULL);
	index_free(&index);
	if (head.on_branch && strncmp(head.ref, "refs/heads/", 11) == 0)
		checkout_tracking(head.ref + 11);
	return (0);
}

/* Point HEAD at the branch ref, or at sha if ref is NULL */
static bool
checkout_update_head(const struct checkout_head *old, const char *ref,
    const char *sha)
{
	char now[HASH_SIZE + 1];

	/* Nothing else may have moved HEAD meanwhile */
	if (!ref_read("HEAD", now) || strcmp(now, old->sha) != 0) {
		fprintf(stderr, "fatal: HEAD changed during the checkout\n");
		return (false);
	}
	if (ref != NULL ? !ref_write_symref("HEAD", ref) :
	    !ref_write("HEAD", sha)) {
		fprintf(stderr, "fatal: unable to update HEAD\n");
		return (false);
	}
	return (true);
}

/* Print what git does once HEAD moved from old to the branch ref or sha */
static void
checkout_print_switch(const struct checkout_head *old, const char *ref,
    const char *sha, const char *name)
{
	if (!old->on_branch && strcmp(old->sha, sha) != 0 &&
	    !checkout_orphans(old->sha, sha))
		checkout_print_commit("Previous HEAD position was", old->sha);
	if (ref != NULL) {
		if (old->on_branch && strcmp(old->ref, ref) == 0)
			fprintf(stderr, "Already on '%s'\n", ref + 11);
		else
			fprintf(stderr, "Switched to branch '%s'\n", ref + 11);
		return;
	}
	if (old->on_branch)
		fprintf(stderr, "Note: switching to '%s'.\n\n"
		    "You are in 'detached HEAD' state. You can look around, "
		    "make experimental\n"
		    "changes and commit them, and you can discard any commits "
		    "you make in this\n"
		    "state without impacting any branches by switching back to "
		    "a branch.\n\n"
		    "If you want to create a new branch to retain commits you "
		    "create, you may\n"
		    "do so (now or later) by using -c with the switch command. "
		    "Example:\n\n"
		    "  git switch -c <new-branch-name>\n\n"
		    "Or undo this operation with:\n\n"
		    "  git switch -\n\n"
		    "Turn off this advice by setting config variable "
		    "advice.detachedHead to false\n\n", name);
	checkout_print_commit("HEAD is now at", sha);
}

/*
 * Switch the work tree, index and HEAD to the branch named in args, or
 * detach HEAD at the commit, as git does
 */
static int
checkout_switch(const struct checkout_args *args)
{
	const struct twoway_words words = { "checkout", "switch branches" };
	struct checkout_head old;
	struct twoway tw;
	struct timespec index_time, *itime;
	char ref[PATH_MAX], sha[HASH_SIZE + 1];
	const char *branch = NULL;
	struct dircleaf *leaf;
	struct progress *meter;
	bool *written, *stale, filemode;
	int lockfd;

	/* "HEAD" stays where it is, as no revision at all does */
	if (strcmp(args->name, "HEAD") == 0)
		return (checkout_report());
	if (!checkout_work_tree(&filemode))
		return (128);

	/* A branch by that name wins over any other meaning */
	if ((size_t)snprintf(ref, sizeof(ref), "refs/heads/%s", args->name) <
	    sizeof(ref) && common_ref_name_valid(ref) && ref_read(ref, sha)) {
		if (checkout_peel(sha) != OBJ_COMMIT) {
			fprintf(stderr, "fatal: Cannot switch branch to a "
			    "non-commit '%s'\n", args->name);
			return (128);
		}
		branch = ref;
	} else {
		strlcpy(sha, args->rev, sizeof(sha));
		if (ref_object_type(sha) != OBJ_COMMIT) {
			fprintf(stderr, "fatal: Cannot switch branch to a "
			    "non-commit '%s'\n", args->name);
			return (128);
		}
	}

	if (!checkout_read_head(&old)) {
		fprintf(stderr, "fatal: switching from a branch with no "
		    "commits is not supported yet\n");
		return (128);
	}

	/* Held from the checks until the new index is in place */
	lockfd = index_lock(true);
	if (lockfd == -1)
		return (128);
	if (!checkout_index_resolved()) {
		index_unlock(lockfd);
		return (1);
	}
	itime = checkout_index_time(&index_time);
	if (!twoway_check(&tw, old.sha, sha, &words)) {
		twoway_free(&tw);
		index_unlock(lockfd);
		return (1);
	}
	if (tw.sparse) {
		fprintf(stderr, "fatal: switching branches in a sparse "
		    "checkout is not supported yet\n");
		twoway_free(&tw);
		index_unlock(lockfd);
		return (128);
	}
	/* git shows how far it got on a terminal */
	meter = isatty(STDERR_FILENO) ? progress_new("Updating files", 0) :
	    NULL;
	twoway_apply(&tw, meter);
	progress_free(meter);

	/* What was just written has fresh stat data, the rest is refreshed */
	written = calloc(tw.index.entries + 1, sizeof(*written));
	stale = calloc(tw.index.entries + 1, sizeof(*stale));
	if (written == NULL || stale == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	for (size_t i = 0; i < tw.nchange; i++)
		if (tw.change[i].action == TWOWAY_WRITE &&
		    (leaf = index_find(&tw.index, tw.change[i].path)) != NULL)
			written[leaf - tw.index.dircleaf] = true;
	checkout_refresh(&tw.index, written, itime, filemode, stale);
	free(written);
	index_commit(&tw.index, lockfd);

	if (!checkout_update_head(&old, branch, sha)) {
		free(stale);
		twoway_free(&tw);
		return (128);
	}
	checkout_print_switch(&old, branch, sha, args->name);
	itime = checkout_index_time(&index_time);
	/* As git does, what the switch wrote or refreshed is not looked at */
	checkout_show_changes(sha, &tw.index, itime, filemode, stale);
	free(stale);
	twoway_free(&tw);
	if (branch != NULL)
		checkout_tracking(branch + 11);
	return (0);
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
	/* git refuses a bad checkout.workers whatever it is asked */
	twoway_workers_check();

	ret = checkout_parse(argv + optind, dashdash - optind, after, nafter,
	    dashdash < argc, &args);
	if (ret != 0)
		return (ret);

	if (args.npaths > 0)
		return (checkout_paths(&args));
	if (args.has_rev)
		return (checkout_switch(&args));
	return (checkout_report());
}
