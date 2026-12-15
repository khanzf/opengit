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
 * ogit merge: join another commit's history into the current branch, as
 * git does. pull fetches, then merges here with merge_run.
 */

#include <sys/param.h>
#include <sys/stat.h>
#include <errno.h>
#include <getopt.h>
#include <limits.h>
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
#include "merge.h"

/* Tags of tags are followed at most this deep */
#define MERGE_MAX_PEEL		32

enum {
	MERGE_OPT_FF_ONLY = 256
};

/* Paths a merge would harm for one of git's messages */
struct merge_list {
	char	**path;
	size_t	  n;
	size_t	  cap;
};

/* What the fast-forward does to a path */
enum merge_action {
	MERGE_KEEP,			/* Leave it, the index has its own */
	MERGE_REMOVE,
	MERGE_WRITE
};

/* A path that differs between the two trees */
struct merge_change {
	char			*path;
	bool			 has_old;
	bool			 has_new;
	unsigned		 oldmode;
	unsigned		 newmode;
	uint8_t			 oldsha[HASH_BIN_SIZE];
	uint8_t			 newsha[HASH_BIN_SIZE];
	enum merge_action	 action;
};

/* What is checked before the work tree is touched */
struct merge_check {
	struct indextree	index;
	struct merge_change	*change;
	size_t			 nchange;
	size_t			 capchange;
	bool			filemode;
	bool			sparse;		/* A change to a skip-worktree path */
	struct merge_list	overwrite;	/* Staged changes */
	struct merge_list	dirty;		/* Changes in the work tree */
	struct merge_list	dirs;		/* Directories with untracked files */
	struct merge_list	untracked;	/* Untracked files in the way */
};

static struct option long_options[] =
{
	{"ff-only",	no_argument,	NULL,	MERGE_OPT_FF_ONLY},
	{NULL, 0, NULL, 0}
};

static void
merge_usage(FILE *fp)
{
	fprintf(fp, "usage: ogit merge [--ff-only] [<commit>]\n");
}

/* Follow tags in sha to what they point at. Return its type */
static int
merge_peel(char *sha)
{
	char target[HASH_SIZE + 1];

	for (int i = 0; i < MERGE_MAX_PEEL; i++) {
		if (!commit_peel_tag(sha, target))
			break;
		strlcpy(sha, target, HASH_SIZE + 1);
	}
	return (ref_object_exists(sha) ? ref_object_type(sha) : -1);
}

static void
merge_hint_diverged(enum merge_diverged diverged)
{
	if (diverged == MERGE_DIVERGED_ASK) {
		fprintf(stderr,
		    "hint: You have divergent branches and need to specify how to reconcile them.\n"
		    "hint: You can do so by running one of the following commands sometime before\n"
		    "hint: your next pull:\n"
		    "hint:\n"
		    "hint:   git config pull.rebase false  # merge\n"
		    "hint:   git config pull.rebase true   # rebase\n"
		    "hint:   git config pull.ff only       # fast-forward only\n"
		    "hint:\n"
		    "hint: You can replace \"git config\" with \"git config --global\" to set a default\n"
		    "hint: preference for all repositories. You can also pass --rebase, --no-rebase,\n"
		    "hint: or --ff-only on the command line to override the configured default per\n"
		    "hint: invocation.\n"
		    "fatal: Need to specify how to reconcile divergent branches.\n");
		return;
	}
	fprintf(stderr,
	    "hint: Diverging branches can't be fast-forwarded, you need to either:\n"
	    "hint:\n"
	    "hint: \tgit merge --no-ff\n"
	    "hint:\n"
	    "hint: or:\n"
	    "hint:\n"
	    "hint: \tgit rebase\n"
	    "hint:\n"
	    "hint: Disable this message with \"git config set advice.diverging false\"\n"
	    "fatal: Not possible to fast-forward, aborting.\n");
}

/* Add path, its first len bytes, once */
static void
merge_list_add(struct merge_list *l, const char *path, size_t len)
{
	/* Paths come in order so a repeat is the last one */
	if (l->n > 0 && strlen(l->path[l->n - 1]) == len &&
	    strncmp(l->path[l->n - 1], path, len) == 0)
		return;
	if (l->n == l->cap) {
		l->cap = l->cap > 0 ? l->cap * 2 : 16;
		l->path = commit_alloc(l->path, l->cap, sizeof(*l->path));
	}
	l->path[l->n] = strndup(path, len);
	if (l->path[l->n] == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	l->n++;
}

static void
merge_list_free(struct merge_list *l)
{
	for (size_t i = 0; i < l->n; i++)
		free(l->path[i]);
	free(l->path);
}

/* Print one of git's lists of paths a merge would harm */
static void
merge_list_print(const struct merge_list *l, const char *head,
    const char *tail)
{
	if (l->n == 0)
		return;
	fprintf(stderr, "error: %s\n", head);
	for (size_t i = 0; i < l->n; i++)
		fprintf(stderr, "\t%s\n", l->path[i]);
	fprintf(stderr, "%s\n", tail);
}

/* The index's mode as a tree has it */
static unsigned
merge_index_mode(const struct dircleaf *d)
{
	if ((d->mode & 0170000) == 0100000)
		return ((d->mode & 0100) ? TREE_MODE_EXEC : TREE_MODE_FILE);
	return (d->mode);
}

/* worktree_tracked: whether the index has path */
static bool
merge_tracked(const char *path, void *arg)
{
	struct merge_check *chk = arg;

	return (index_find(&chk->index, path) != NULL);
}

/* Nothing untracked may be where the merge puts path */
static void
merge_check_absent(struct merge_check *chk, const char *path)
{
	char lead[PATH_MAX];
	struct stat st;
	size_t blocked;

	switch (worktree_lstat(path, &st, &blocked)) {
	case WORKTREE_MISSING:
		break;
	case WORKTREE_BLOCKED:
		/* A tracked file there goes away in the same merge */
		strlcpy(lead, path, MIN(blocked + 1, sizeof(lead)));
		if (index_find(&chk->index, lead) == NULL)
			merge_list_add(&chk->untracked, path, blocked);
		break;
	case WORKTREE_PRESENT:
		if (!S_ISDIR(st.st_mode))
			merge_list_add(&chk->untracked, path, strlen(path));
		else if (worktree_has_untracked(path, merge_tracked, chk))
			merge_list_add(&chk->dirs, path, strlen(path));
		break;
	}
}

/* tree_diff_cb: note one path the merge changes, from old to new */
static void
merge_collect(const char *path, const struct tree_entry *old,
    const struct tree_entry *new, void *arg)
{
	struct merge_check *chk = arg;
	struct merge_change *c;

	if (chk->nchange == chk->capchange) {
		chk->capchange = chk->capchange > 0 ? chk->capchange * 2 : 64;
		chk->change = commit_alloc(chk->change, chk->capchange,
		    sizeof(*chk->change));
	}
	c = &chk->change[chk->nchange++];
	memset(c, 0, sizeof(*c));
	c->path = strdup(path);
	if (c->path == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	if (old != NULL) {
		c->has_old = true;
		c->oldmode = old->mode;
		memcpy(c->oldsha, old->sha, HASH_BIN_SIZE);
	}
	if (new != NULL) {
		c->has_new = true;
		c->newmode = new->mode;
		memcpy(c->newsha, new->sha, HASH_BIN_SIZE);
	}
}

/* Whether the index entry d is the old or new side of c */
static bool
merge_index_is(const struct dircleaf *d, bool has, unsigned mode,
    const uint8_t *sha)
{
	return (has && merge_index_mode(d) == mode &&
	    memcmp(d->sha, sha, HASH_BIN_SIZE) == 0);
}

/*
 * Check one path the merge changes and decide what to do with it, as
 * git's two-way merge does
 */
static void
merge_check_change(struct merge_check *chk, struct merge_change *c)
{
	struct dircleaf *d;

	c->action = MERGE_KEEP;
	d = index_find(&chk->index, c->path);
	/*
	 * A skip-worktree file that is there anyway counts as a local change,
	 * as git has it. One that is not there needs sparse checkout support.
	 */
	if (d != NULL && d->isextended && (d->flags2 & DIRC_SKIP_WORKTREE)) {
		struct stat st;
		size_t blocked;

		if (worktree_lstat(c->path, &st, &blocked) == WORKTREE_PRESENT)
			merge_list_add(&chk->dirty, c->path, strlen(c->path));
		else
			chk->sparse = true;
		return;
	}
	if (d == NULL) {
		/* A staged delete of a path that changes is a local change */
		if (c->has_old && c->has_new)
			merge_list_add(&chk->overwrite, c->path,
			    strlen(c->path));
		else if (c->has_new) {
			merge_check_absent(chk, c->path);
			c->action = MERGE_WRITE;
		}
	} else if (merge_index_is(d, c->has_old, c->oldmode, c->oldsha)) {
		if (!worktree_matches(c->path, merge_index_mode(d), d->sha,
		    chk->filemode))
			merge_list_add(&chk->dirty, c->path, strlen(c->path));
		c->action = c->has_new ? MERGE_WRITE : MERGE_REMOVE;
	} else if (!merge_index_is(d, c->has_new, c->newmode, c->newsha))
		merge_list_add(&chk->overwrite, c->path, strlen(c->path));
}

/* The tree of the commit sha */
static void
merge_commit_tree(const char *sha, uint8_t *tree)
{
	struct commitcontent cc;

	if (!commit_read(sha, &cc) || !common_sha_hex_valid(cc.treesha)) {
		fprintf(stderr, "fatal: unable to read commit %s\n", sha);
		exit(128);
	}
	sha_str_to_bin_network(cc.treesha, tree);
	free_commitcontent(&cc);
}

/*
 * Check that moving from head to sha loses nothing: no local change to a
 * path that changes, nothing untracked where a path is added. Print git's
 * errors and return false if something would be lost.
 */
static bool
merge_check_worktree(struct merge_check *chk, const char *head,
    const char *sha)
{
	uint8_t old[HASH_BIN_SIZE], new[HASH_BIN_SIZE];
	bool ok;

	chk->filemode = true;
	for (struct section *s = sections; s != NULL; s = s->next)
		if (s->type == CORE && s->filemode == FALSE)
			chk->filemode = false;
	index_load(&chk->index);
	merge_commit_tree(head, old);
	merge_commit_tree(sha, new);
	tree_diff(old, new, merge_collect, chk);
	for (size_t i = 0; i < chk->nchange; i++)
		merge_check_change(chk, &chk->change[i]);

	merge_list_print(&chk->overwrite, "Your local changes to the "
	    "following files would be overwritten by merge:", "Please commit "
	    "your changes or stash them before you merge.");
	merge_list_print(&chk->dirty, "Your local changes to the following "
	    "files would be overwritten by merge:", "Please commit your "
	    "changes or stash them before you merge.");
	merge_list_print(&chk->dirs, "Updating the following directories "
	    "would lose untracked files in them:", "");
	merge_list_print(&chk->untracked, "The following untracked working "
	    "tree files would be overwritten by merge:", "Please move or "
	    "remove them before you merge.");
	ok = chk->overwrite.n == 0 && chk->dirty.n == 0 &&
	    chk->dirs.n == 0 && chk->untracked.n == 0;
	if (!ok)
		fprintf(stderr, "Aborting\n");
	return (ok);
}

/*
 * Change the work tree: remove first, so a file can take a directory's
 * place, then write. Paths come sorted so directories come before what
 * is in them.
 */
static void
merge_apply_worktree(struct merge_check *chk)
{
	struct merge_change *c;

	for (size_t i = 0; i < chk->nchange; i++) {
		c = &chk->change[i];
		if (c->action == MERGE_REMOVE)
			worktree_remove(c->path, c->oldmode);
	}
	for (size_t i = 0; i < chk->nchange; i++) {
		c = &chk->change[i];
		if (c->action == MERGE_WRITE)
			worktree_write(c->path, c->newmode, c->newsha);
	}
}

static void
merge_check_free(struct merge_check *chk)
{
	for (size_t i = 0; i < chk->nchange; i++)
		free(chk->change[i].path);
	free(chk->change);
	merge_list_free(&chk->overwrite);
	merge_list_free(&chk->dirty);
	merge_list_free(&chk->dirs);
	merge_list_free(&chk->untracked);
	index_free(&chk->index);
}

static int
merge_path_cmp(const void *a, const void *b)
{
	return (strcmp(((const struct dircleaf *)a)->name,
	    ((const struct dircleaf *)b)->name));
}

/* Fill in d for the file just written at c's path */
static void
merge_index_entry(struct dircleaf *d, const struct merge_change *c)
{
	struct stat st;
	size_t blocked;

	memset(d, 0, sizeof(*d));
	strlcpy(d->name, c->path, sizeof(d->name));
	d->mode = c->newmode;
	memcpy(d->sha, c->newsha, HASH_BIN_SIZE);
	if (worktree_lstat(c->path, &st, &blocked) != WORKTREE_PRESENT) {
		fprintf(stderr, "fatal: unable to stat %s\n",
		    common_quote_path(c->path));
		exit(128);
	}
	index_set_stat(d, &st);
}

/*
 * Turn the index into the new one: entries removed or written change, every
 * other entry stays as it was, staged changes included
 */
static void
merge_update_index(struct merge_check *chk)
{
	struct indextree *ix = &chk->index;
	struct dircleaf *add = NULL, *d;
	size_t nadd = 0, live = 0, i, j, k;
	struct merge_change *c;
	bool *gone;

	/* The cached trees no longer match, git rebuilds them */
	if (ix->treeleaf != NULL)
		free(ix->treeleaf->subtree);
	free(ix->treeleaf);
	ix->treeleaf = NULL;

	/* Marked, not cleared, so index_find still sees a sorted index */
	gone = calloc(ix->entries + 1, sizeof(*gone));
	if (gone == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	for (i = 0; i < chk->nchange; i++) {
		c = &chk->change[i];
		if (c->action == MERGE_KEEP)
			continue;
		d = index_find(ix, c->path);
		if (c->action == MERGE_REMOVE) {
			if (d != NULL)
				gone[d - ix->dircleaf] = true;
		} else if (d != NULL)
			merge_index_entry(d, c);
		else {
			add = commit_alloc(add, nadd + 1, sizeof(*add));
			merge_index_entry(&add[nadd++], c);
		}
	}

	/* Drop the removed entries */
	for (i = 0; i < (size_t)ix->entries; i++)
		if (!gone[i]) {
			if (live != i)
				ix->dircleaf[live] = ix->dircleaf[i];
			live++;
		}
	free(gone);

	/* Merge in the new ones, both sorted, from the end */
	qsort(add, nadd, sizeof(*add), merge_path_cmp);
	ix->dircleaf = commit_alloc(ix->dircleaf, live + nadd + 1,
	    sizeof(*ix->dircleaf));
	i = live;
	j = nadd;
	k = live + nadd;
	while (j > 0) {
		if (i > 0 && strcmp(ix->dircleaf[i - 1].name,
		    add[j - 1].name) > 0)
			ix->dircleaf[--k] = ix->dircleaf[--i];
		else
			ix->dircleaf[--k] = add[--j];
	}
	ix->entries = live + nadd;
	free(add);
}

/* Point the branch HEAD names, or a detached HEAD, from head to sha */
static bool
merge_update_head(const char *head, const char *sha)
{
	char target[PATH_MAX], now[HASH_SIZE + 1];

	/* Nothing else may have moved HEAD meanwhile */
	if (!ref_read("HEAD", now) || strcmp(now, head) != 0) {
		fprintf(stderr, "fatal: HEAD changed during the merge\n");
		return (false);
	}
	if (!ref_write("ORIG_HEAD", head))
		return (false);
	if (ref_read_symref("HEAD", target, sizeof(target)))
		return (ref_write(target, sha));
	return (ref_write("HEAD", sha));
}

/* Move HEAD from head forward to sha, with the work tree and index */
static int
merge_fast_forward(const char *head, const char *sha,
    const struct merge_opts *opts)
{
	struct merge_check chk;
	int lockfd;

	(void)opts;
	printf("Updating %.*s..%.*s\n", ref_abbrev(head), head,
	    ref_abbrev(sha), sha);
	/* Held from the checks until the new index is in place */
	lockfd = index_lock();
	if (lockfd == -1)
		return (1);
	memset(&chk, 0, sizeof(chk));
	if (!merge_check_worktree(&chk, head, sha)) {
		merge_check_free(&chk);
		index_unlock(lockfd);
		return (1);
	}
	if (chk.sparse) {
		fprintf(stderr, "fatal: merging into a sparse checkout is not "
		    "supported yet\n");
		merge_check_free(&chk);
		index_unlock(lockfd);
		return (128);
	}
	merge_apply_worktree(&chk);
	merge_update_index(&chk);
	index_commit(&chk.index, lockfd);
	merge_check_free(&chk);

	printf("Fast-forward\n");
	if (!merge_update_head(head, sha))
		return (128);
	return (0);
}

/*
 * Whether a merge can start: in a work tree, with no unmerged files and no
 * merge in progress. Print git's error and return its exit status if not,
 * worded for pull or merge.
 */
int
merge_ready(bool pull)
{
	struct indextree index;
	char path[PATH_MAX];
	struct stat st;
	bool unmerged;

	for (struct section *s = sections; s != NULL; s = s->next)
		if (s->type == CORE && s->bare == TRUE) {
			fprintf(stderr, "fatal: this operation must be run in "
			    "a work tree\n");
			return (128);
		}
	index_load(&index);
	unmerged = index_has_unmerged(&index);
	index_free(&index);
	if (unmerged) {
		fprintf(stderr, "error: %s is not possible because you have "
		    "unmerged files.\n"
		    "hint: Fix them up in the work tree, and then use 'git "
		    "add/rm <file>'\n"
		    "hint: as appropriate to mark resolution and make a "
		    "commit.\n"
		    "fatal: Exiting because of an unresolved conflict.\n",
		    pull ? "Pulling" : "Merging");
		return (128);
	}
	snprintf(path, sizeof(path), "%s/MERGE_HEAD", dotgitpath);
	if (lstat(path, &st) == 0) {
		if (pull)
			fprintf(stderr, "error: You have not concluded your "
			    "merge (MERGE_HEAD exists).\n"
			    "hint: Please, commit your changes before "
			    "merging.\n"
			    "fatal: Exiting because of unfinished merge.\n");
		else
			fprintf(stderr, "fatal: You have not concluded your "
			    "merge (MERGE_HEAD exists).\n"
			    "Please, commit your changes before you merge.\n");
		return (128);
	}
	return (0);
}

/*
 * Merge the commit sha into HEAD, as git does
 * Call after git_repository_path and config_parser
 * Return git's exit status
 */
int
merge_run(const char *sha, const struct merge_opts *opts)
{
	char head[HASH_SIZE + 1], theirs[HASH_SIZE + 1];

	strlcpy(theirs, sha, sizeof(theirs));
	if (!common_sha_hex_valid(theirs) || merge_peel(theirs) != OBJ_COMMIT) {
		fprintf(stderr, "merge: %s - not something we can merge\n",
		    opts->label);
		return (1);
	}
	if (!ref_read("HEAD", head)) {
		fprintf(stderr, "fatal: merging into an unborn branch is not "
		    "supported yet\n");
		return (128);
	}

	if (commit_is_ancestor(theirs, head)) {
		printf("Already up to date.\n");
		return (0);
	}
	if (commit_is_ancestor(head, theirs))
		return (merge_fast_forward(head, theirs, opts));

	if (opts->diverged != MERGE_DIVERGED_MERGE) {
		merge_hint_diverged(opts->diverged);
		return (128);
	}
	/* TODO: find the merge base, merge the trees and commit */
	fprintf(stderr, "fatal: a true merge is not implemented yet\n");
	return (128);
}

int
merge_main(int argc, char *argv[])
{
	struct merge_opts opts = { MERGE_DIVERGED_MERGE, NULL };
	char sha[HASH_SIZE + 1];
	int ch, type, ret;

	argc--; argv++;

	opterr = 0;	/* Errors are reported below, worded as git does */
	while ((ch = getopt_long(argc, argv, "h", long_options, NULL)) != -1)
		switch (ch) {
		case 'h':
			merge_usage(stdout);
			return (0);
		case MERGE_OPT_FF_ONLY:
			opts.diverged = MERGE_DIVERGED_FAIL;
			break;
		default:
			if (optopt != 0)
				fprintf(stderr, "error: unknown switch `%c'\n",
				    optopt);
			else
				fprintf(stderr, "error: unknown option `%s'\n",
				    argv[optind - 1] + 2);
			merge_usage(stderr);
			return (129);
		}
	argc -= optind;
	argv += optind;

	if (git_repository_path() != 0) {
		fprintf(stderr, "fatal: not a git repository (or any of the "
		    "parent directories): .git\n");
		return (128);
	}
	if (config_parser() != 0)
		return (128);
	if ((ret = merge_ready(false)) != 0)
		return (ret);

	/* TODO: without a commit, merge the upstream */
	if (argc == 0) {
		fprintf(stderr, "fatal: No remote for the current branch.\n");
		return (128);
	}
	/* Each name must mean a commit, as git checks before merging */
	for (int i = 0; i < argc; i++) {
		if (!ref_resolve(argv[i], sha)) {
			fprintf(stderr, "merge: %s - not something we can "
			    "merge\n", argv[i]);
			return (1);
		}
		type = merge_peel(sha);
		if (type != OBJ_COMMIT) {
			if (type != -1)
				fprintf(stderr, "error: %s: expected commit "
				    "type, but the object dereferences to %s "
				    "type\n", argv[i],
				    common_object_type_name(type));
			fprintf(stderr, "merge: %s - not something we can "
			    "merge\n", argv[i]);
			return (1);
		}
	}
	if (argc > 1) {
		fprintf(stderr, "fatal: merging more than one commit is not "
		    "supported yet\n");
		return (128);
	}

	opts.label = argv[0];
	return (merge_run(sha, &opts));
}
