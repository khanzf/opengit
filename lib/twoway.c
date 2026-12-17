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
 * Move the work tree and index from one commit's tree to another's, as
 * git's two-way merge does: local changes to paths that do not change are
 * kept, and nothing is touched if a change or untracked file would be lost.
 * merge fast-forwards with it and checkout switches branches with it.
 */

#include <sys/param.h>
#include <sys/stat.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "common.h"
#include "commit.h"
#include "index.h"
#include "ini.h"
#include "progress.h"
#include "tree.h"
#include "worktree.h"
#include "twoway.h"

/* Fewer files than this are written by one thread, as git does */
#define TWOWAY_PARALLEL_MIN	100
/* Files given to a worker at a time: neighbors share directories */
#define TWOWAY_CHUNK		64
#define TWOWAY_MAX_WORKERS	16

/* Without checkout.workers: past this, files are written no faster */
#define TWOWAY_DEFAULT_WORKERS	4

/* Add path, its first len bytes, once */
static void
twoway_list_add(struct twoway_list *list, const char *path, size_t len)
{
	/* Paths come in order so a repeat is the last one */
	if (list->n > 0 && strlen(list->path[list->n - 1]) == len &&
	    strncmp(list->path[list->n - 1], path, len) == 0)
		return;
	if (list->n == list->cap) {
		list->cap = list->cap > 0 ? list->cap * 2 : 16;
		list->path = commit_alloc(list->path, list->cap,
		    sizeof(*list->path));
	}
	list->path[list->n] = strndup(path, len);
	if (list->path[list->n] == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		common_exit(ENOMEM);
	}
	list->n++;
}

/* Whether path is on the list */
static bool
twoway_list_has(const struct twoway_list *list, const char *path)
{
	for (size_t i = 0; i < list->n; i++)
		if (strcmp(list->path[i], path) == 0)
			return (true);
	return (false);
}

static void
twoway_list_free(struct twoway_list *list)
{
	for (size_t i = 0; i < list->n; i++)
		free(list->path[i]);
	free(list->path);
}

/*
 * Print one of git's lists of paths a move would harm. Paths are quoted,
 * though git does not, so a tree cannot send escapes to the terminal.
 */
static void
twoway_list_print(const struct twoway_list *list, const char *head,
    const char *tail)
{
	char *quoted;

	if (list->n == 0)
		return;
	fprintf(stderr, "error: %s\n", head);
	for (size_t i = 0; i < list->n; i++) {
		quoted = common_quote_path(list->path[i]);
		fprintf(stderr, "\t%s\n", quoted);
		free(quoted);
	}
	fprintf(stderr, "%s\n", tail);
}

/* The index's mode as a tree has it */
unsigned
twoway_index_mode(const struct dircleaf *leaf)
{
	if ((leaf->mode & 0170000) == 0100000)
		return ((leaf->mode & 0100) ? TREE_MODE_EXEC : TREE_MODE_FILE);
	return (leaf->mode);
}

/* worktree_tracked: whether the index has path */
static bool
twoway_tracked(const char *path, void *arg)
{
	struct twoway *tw = arg;

	return (index_find(&tw->index, path) != NULL);
}

/*
 * Say path could not be looked at, errno saying why, as git does at once,
 * and fail the check
 */
static void
twoway_unseen(struct twoway *tw, const char *path)
{
	char *quoted;
	int saved = errno;

	quoted = common_quote_path(path);
	fprintf(stderr, "error: cannot stat '%s': %s\n", quoted,
	    common_strerror(saved));
	free(quoted);
	tw->unseen++;
}

/* Nothing untracked may be where the move puts path */
static void
twoway_check_absent(struct twoway *tw, const char *path)
{
	char lead[PATH_MAX];
	struct stat st;
	size_t blocked;

	switch (worktree_lstat_soft(path, &st, &blocked)) {
	case WORKTREE_ERROR:
		twoway_unseen(tw, path);
		break;
	case WORKTREE_MISSING:
		break;
	case WORKTREE_BLOCKED:
		/* A tracked file there goes away in the same move */
		strlcpy(lead, path, MIN(blocked + 1, sizeof(lead)));
		if (index_find(&tw->index, lead) == NULL &&
		    !twoway_list_has(&tw->removed, lead))
			twoway_list_add(&tw->untracked, path, blocked);
		break;
	case WORKTREE_PRESENT:
		if (!S_ISDIR(st.st_mode))
			twoway_list_add(&tw->untracked, path, strlen(path));
		else if (worktree_has_untracked(path, twoway_tracked, tw))
			twoway_list_add(&tw->dirs, path, strlen(path));
		break;
	}
}

/*
 * A path the move deletes that the index no longer has must not be there,
 * as git has it, though nothing would be written over it
 */
static void
twoway_check_deleted(struct twoway *tw, const char *path)
{
	enum worktree_state state;
	struct stat st;
	size_t blocked;

	state = worktree_lstat_soft(path, &st, &blocked);
	if (state == WORKTREE_ERROR)
		twoway_unseen(tw, path);
	if (state != WORKTREE_PRESENT)
		return;
	if (!S_ISDIR(st.st_mode))
		twoway_list_add(&tw->removed, path, strlen(path));
	else if (worktree_has_untracked(path, twoway_tracked, tw))
		twoway_list_add(&tw->dirs, path, strlen(path));
}

/* tree_diff_cb: note one path the move changes, from old to new */
static void
twoway_collect(const char *path, const struct tree_entry *old,
    const struct tree_entry *new, void *arg)
{
	struct twoway *tw = arg;
	struct twoway_change *change;

	if (tw->nchange == tw->capchange) {
		tw->capchange = tw->capchange > 0 ? tw->capchange * 2 : 64;
		tw->change = commit_alloc(tw->change, tw->capchange,
		    sizeof(*tw->change));
	}
	change = &tw->change[tw->nchange++];
	memset(change, 0, sizeof(*change));
	change->path = strdup(path);
	if (change->path == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		common_exit(ENOMEM);
	}
	if (old != NULL) {
		change->has_old = true;
		change->oldmode = old->mode;
		memcpy(change->oldsha, old->sha, HASH_BIN_SIZE);
	}
	if (new != NULL) {
		change->has_new = true;
		change->newmode = new->mode;
		memcpy(change->newsha, new->sha, HASH_BIN_SIZE);
	}
}

/* Whether the index entry leaf is the old or new side of a change */
static bool
twoway_index_is(const struct dircleaf *leaf, bool has, unsigned mode,
    const uint8_t *sha)
{
	return (has && twoway_index_mode(leaf) == mode &&
	    memcmp(leaf->sha, sha, HASH_BIN_SIZE) == 0);
}

/* What twoway_compare found */
enum twoway_found {
	TWOWAY_SAME,			/* As the index has it, or missing */
	TWOWAY_CHANGED,			/* Changed, or could not be read */
	TWOWAY_UNSEEN			/* Not looked at, errno says why */
};

/*
 * Whether the file at path is what the index entry leaf has. Its stat data
 * says so without reading it, as in git, unless the file changed in the
 * second the index was written. A missing file is the same, as git lets
 * the move put it back.
 */
static enum twoway_found
twoway_compare(const struct twoway *tw, const struct dircleaf *leaf,
    const char *path)
{
	struct stat st;
	size_t blocked;

	switch (worktree_lstat_soft(path, &st, &blocked)) {
	case WORKTREE_ERROR:
		return (TWOWAY_UNSEEN);
	case WORKTREE_MISSING:
		return (TWOWAY_SAME);
	case WORKTREE_BLOCKED:
		return (TWOWAY_CHANGED);
	case WORKTREE_PRESENT:
		break;
	}
	if (tw->index_time_known && leaf->mode != TREE_MODE_GITLINK &&
	    index_stat_match(leaf, &st, tw->filemode) &&
	    leaf->mtime_sec < (uint32_t)tw->index_time.tv_sec)
		return (TWOWAY_SAME);
	return (worktree_matches_try(path, twoway_index_mode(leaf), leaf->sha,
	    leaf->size, tw->filemode) ? TWOWAY_SAME : TWOWAY_CHANGED);
}

/* Check one path the move changes and decide what to do with it */
static void
twoway_check_change(struct twoway *tw, struct twoway_change *change)
{
	struct dircleaf *leaf;

	change->action = TWOWAY_KEEP;
	leaf = index_find(&tw->index, change->path);
	/*
	 * A skip-worktree file that is there anyway counts as a local change,
	 * as git has it. One that is not there needs sparse checkout support.
	 */
	if (leaf != NULL && leaf->isextended &&
	    (leaf->flags2 & DIRC_SKIP_WORKTREE)) {
		struct stat st;
		size_t blocked;

		switch (worktree_lstat_soft(change->path, &st, &blocked)) {
		case WORKTREE_PRESENT:
			twoway_list_add(&tw->dirty, change->path,
			    strlen(change->path));
			break;
		case WORKTREE_ERROR:
			twoway_unseen(tw, change->path);
			break;
		default:
			tw->sparse = true;
		}
		return;
	}
	if (leaf == NULL) {
		/* A staged delete of a path that changes is a local change */
		if (change->has_old && change->has_new)
			twoway_list_add(&tw->overwrite, change->path,
			    strlen(change->path));
		else if (change->has_old)
			twoway_check_deleted(tw, change->path);
		else if (change->has_new) {
			twoway_check_absent(tw, change->path);
			change->action = TWOWAY_WRITE;
		}
	} else if (twoway_index_is(leaf, change->has_old, change->oldmode,
	    change->oldsha)) {
		switch (twoway_compare(tw, leaf, change->path)) {
		case TWOWAY_SAME:
			break;
		case TWOWAY_UNSEEN:
			/* git lists one it writes over as changed */
			if (!change->has_new) {
				twoway_unseen(tw, change->path);
				break;
			}
			/* FALLTHROUGH */
		case TWOWAY_CHANGED:
			twoway_list_add(&tw->dirty, change->path,
			    strlen(change->path));
			break;
		}
		change->action = change->has_new ? TWOWAY_WRITE : TWOWAY_REMOVE;
	} else if (!twoway_index_is(leaf, change->has_new, change->newmode,
	    change->newsha))
		twoway_list_add(&tw->overwrite, change->path,
		    strlen(change->path));
}

/* The tree of the commit sha */
void
twoway_commit_tree(const char *sha, uint8_t *tree)
{
	struct commitcontent cc;

	if (!commit_read(sha, &cc) || !common_sha_hex_valid(cc.treesha)) {
		fprintf(stderr, "fatal: unable to read commit %s\n", sha);
		common_exit(128);
	}
	sha_str_to_bin_network(cc.treesha, tree);
	free_commitcontent(&cc);
}

/*
 * Load the index into tw and check that moving from head to sha loses
 * nothing: no local change to a path that changes, nothing untracked where
 * a path is added. Print git's errors and return false if something would
 * be lost. Call with the index locked, and twoway_free after. A NULL head
 * is no commit at all, as in a clone: every path of sha is added.
 */
bool
twoway_check(struct twoway *tw, const char *head, const char *sha,
    const struct twoway_words *words)
{
	uint8_t old[HASH_BIN_SIZE], new[HASH_BIN_SIZE];
	char changes[256], untracked[256], removed[256], commit[128];
	char move[128], indexpath[PATH_MAX];
	struct stat st;
	bool ok;

	twoway_workers_check();
	memset(tw, 0, sizeof(*tw));
	tw->filemode = true;
	for (struct section *s = sections; s != NULL; s = s->next)
		if (s->type == CORE && s->filemode == FALSE)
			tw->filemode = false;
	/* Locked by the caller, so the index read is the one stat sees */
	snprintf(indexpath, sizeof(indexpath), "%s/index", dotgitpath);
	if (stat(indexpath, &st) == 0) {
		tw->index_time = st.st_mtim;
		tw->index_time_known = true;
	}
	index_load(&tw->index);
	if (head != NULL)
		twoway_commit_tree(head, old);
	twoway_commit_tree(sha, new);
	tree_diff(head != NULL ? old : NULL, new, twoway_collect, tw);
	for (size_t i = 0; i < tw->nchange; i++)
		twoway_check_change(tw, &tw->change[i]);

	snprintf(changes, sizeof(changes), "Your local changes to the "
	    "following files would be overwritten by %s:", words->command);
	snprintf(commit, sizeof(commit), "Please commit your changes or "
	    "stash them before you %s.", words->action);
	snprintf(untracked, sizeof(untracked), "The following untracked "
	    "working tree files would be overwritten by %s:", words->command);
	snprintf(move, sizeof(move), "Please move or remove them before you "
	    "%s.", words->action);
	snprintf(removed, sizeof(removed), "The following untracked working "
	    "tree files would be removed by %s:", words->command);
	twoway_list_print(&tw->overwrite, changes, commit);
	twoway_list_print(&tw->dirty, changes, commit);
	twoway_list_print(&tw->dirs, "Updating the following directories "
	    "would lose untracked files in them:", "");
	twoway_list_print(&tw->untracked, untracked, move);
	twoway_list_print(&tw->removed, removed, move);
	ok = tw->overwrite.n == 0 && tw->dirty.n == 0 &&
	    tw->dirs.n == 0 && tw->untracked.n == 0 && tw->removed.n == 0;
	if (!ok)
		fprintf(stderr, "Aborting\n");
	/* What could not be looked at was said already, as git does */
	return (ok && tw->unseen == 0);
}

static int
twoway_path_cmp(const void *first, const void *second)
{
	return (strcmp(((const struct dircleaf *)first)->name,
	    ((const struct dircleaf *)second)->name));
}

/* Fill in leaf for the file just written at change's path, with stat st */
static void
twoway_index_entry(struct dircleaf *leaf, const struct twoway_change *change,
    const struct stat *st)
{
	memset(leaf, 0, sizeof(*leaf));
	strlcpy(leaf->name, change->path, sizeof(leaf->name));
	leaf->mode = change->newmode;
	memcpy(leaf->sha, change->newsha, HASH_BIN_SIZE);
	index_set_stat(leaf, st);
}

/*
 * Turn the index into the new one: entries removed or written change, every
 * other entry stays as it was, staged changes included. written has the
 * stat of each change written, by its place in tw->change.
 */
static void
twoway_update_index(struct twoway *tw, const struct stat *written)
{
	struct indextree *ix = &tw->index;
	struct dircleaf *add = NULL, *leaf;
	size_t nadd = 0, capadd = 0, live = 0, i, addpos, dest;
	struct twoway_change *change;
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
		common_exit(ENOMEM);
	}
	for (i = 0; i < tw->nchange; i++) {
		change = &tw->change[i];
		if (change->action == TWOWAY_KEEP)
			continue;
		leaf = index_find(ix, change->path);
		if (change->action == TWOWAY_REMOVE) {
			if (leaf != NULL)
				gone[leaf - ix->dircleaf] = true;
		} else if (leaf != NULL)
			twoway_index_entry(leaf, change, &written[i]);
		else {
			/* Doubled, as a clone adds every entry */
			if (nadd + 1 >= capadd) {
				capadd = capadd > 0 ? capadd * 2 : 64;
				add = commit_alloc(add, capadd, sizeof(*add));
			}
			twoway_index_entry(&add[nadd++], change, &written[i]);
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
	qsort(add, nadd, sizeof(*add), twoway_path_cmp);
	/* With nothing to keep, the new ones are the index, not a copy */
	if (live == 0 && nadd > 0) {
		free(ix->dircleaf);
		ix->dircleaf = add;
		ix->entries = nadd;
		return;
	}
	ix->dircleaf = commit_alloc(ix->dircleaf, live + nadd + 1,
	    sizeof(*ix->dircleaf));
	i = live;
	addpos = nadd;
	dest = live + nadd;
	while (addpos > 0) {
		if (i > 0 && strcmp(ix->dircleaf[i - 1].name,
		    add[addpos - 1].name) > 0)
			ix->dircleaf[--dest] = ix->dircleaf[--i];
		else
			ix->dircleaf[--dest] = add[--addpos];
	}
	ix->entries = live + nadd;
	free(add);
}

/* Whether path is a .gitattributes file */
static bool
twoway_is_attributes(const char *path)
{
	const char *name = strrchr(path, '/');

	return (strcmp(name != NULL ? name + 1 : path, ".gitattributes") == 0);
}

/* The checkout.workers that counts, the last one, or NULL */
static const struct section *
twoway_workers_section(void)
{
	const struct section *found = NULL;

	for (const struct section *s = sections; s != NULL; s = s->next)
		if (s->type == CHECKOUT && s->workers_set)
			found = s;
	return (found);
}

/* Refuse a checkout.workers git would refuse, as git does */
void
twoway_workers_check(void)
{
	const struct section *s = twoway_workers_section();

	if (s == NULL || s->workers_error == NULL)
		return;
	fprintf(stderr, "fatal: bad numeric config value '%s' for "
	    "'checkout.workers' in file .git/config: %s\n", s->workers_value,
	    s->workers_error);
	common_exit(128);
}

/*
 * How many threads to write n files with, 1 for this one alone. git's
 * checkout.workers says: below 1 one per CPU, else that many. Unset, ogit
 * takes one per CPU up to TWOWAY_DEFAULT_WORKERS, though git takes 1.
 */
static int
twoway_workers(size_t n)
{
	const struct section *s = twoway_workers_section();
	long workers, ncpu;

	if (n < TWOWAY_PARALLEL_MIN)
		return (1);
	ncpu = sysconf(_SC_NPROCESSORS_ONLN);
	if (ncpu < 1)
		ncpu = 1;
	if (s == NULL)
		workers = MIN(ncpu, TWOWAY_DEFAULT_WORKERS);
	else if (s->workers < 1)
		workers = ncpu;
	else
		workers = s->workers;
	return ((int)MIN(workers, TWOWAY_MAX_WORKERS));
}

/* What the writing threads share */
struct twoway_writers {
	const struct twoway	*tw;
	const size_t		*todo;		/* The files to write */
	size_t			 n;
	struct stat		*written;	/* Each one's stat, by change */
	atomic_size_t		 next;		/* Start of the next chunk */
	pthread_mutex_t		 lock;		/* Held for done and running */
	pthread_cond_t		 changed;	/* Signaled when either changes */
	size_t			 done;		/* Files written */
	int			 running;	/* Threads still writing */
};

/*
 * In a thread: take chunks of the files in turn and write them, noting
 * each one's stat. A failure ends the whole process, as without threads.
 */
static void *
twoway_writer(void *arg)
{
	struct twoway_writers *w = arg;
	const struct twoway_change *change;
	size_t first, last;

	while ((first = atomic_fetch_add(&w->next, TWOWAY_CHUNK)) < w->n) {
		last = MIN(first + TWOWAY_CHUNK, w->n);
		for (size_t i = first; i < last; i++) {
			change = &w->tw->change[w->todo[i]];
			worktree_write(change->path, change->newmode,
			    change->newsha, &w->written[w->todo[i]]);
		}
		pthread_mutex_lock(&w->lock);
		w->done += last - first;
		pthread_cond_signal(&w->changed);
		pthread_mutex_unlock(&w->lock);
	}
	worktree_forget();
	pthread_mutex_lock(&w->lock);
	w->running--;
	pthread_cond_signal(&w->changed);
	pthread_mutex_unlock(&w->lock);
	return (NULL);
}

/*
 * Write the files of todo with nworkers threads, counting them on meter
 * and putting their stat in written. A directory two need is made by
 * whichever comes first, as worktree_write takes one that exists.
 */
static void
twoway_write_parallel(struct twoway *tw, const size_t *todo, size_t n,
    int nworkers, struct stat *written, struct progress *meter,
    uintmax_t *done)
{
	pthread_t thread[TWOWAY_MAX_WORKERS];
	struct twoway_writers w;
	int started = 0;

	memset(&w, 0, sizeof(w));
	w.tw = tw;
	w.todo = todo;
	w.n = n;
	w.written = written;
	atomic_init(&w.next, 0);
	pthread_mutex_init(&w.lock, NULL);
	pthread_cond_init(&w.changed, NULL);
	w.running = nworkers;
	for (; started < nworkers; started++)
		if (pthread_create(&thread[started], NULL, twoway_writer,
		    &w) != 0)
			break;
	pthread_mutex_lock(&w.lock);
	w.running -= nworkers - started;
	pthread_mutex_unlock(&w.lock);
	/* With no thread to be had, write them all here */
	if (started == 0) {
		w.running = 1;
		twoway_writer(&w);
	}

	/* The meter is this thread's alone */
	pthread_mutex_lock(&w.lock);
	while (w.running > 0) {
		pthread_cond_wait(&w.changed, &w.lock);
		progress_update(meter, *done + w.done);
	}
	pthread_mutex_unlock(&w.lock);
	for (int i = 0; i < started; i++)
		pthread_join(thread[i], NULL);
	*done += w.done;
	progress_update(meter, *done);
	pthread_cond_destroy(&w.changed);
	pthread_mutex_destroy(&w.lock);
}

/*
 * Change the work tree and then tw's index. Remove first, so a file can
 * take a directory's place, then write. Paths come sorted so directories
 * come before what is in them. Count each file on meter, unless NULL.
 * With enough files, the writing is shared by several threads.
 */
void
twoway_apply(struct twoway *tw, struct progress *meter)
{
	struct twoway_change *change;
	struct stat *written;
	uintmax_t total = 0, done = 0;
	size_t *todo, ntodo = 0;
	int nworkers;

	for (size_t i = 0; i < tw->nchange; i++)
		if (tw->change[i].action != TWOWAY_KEEP)
			total++;
	progress_start(meter, total);
	for (size_t i = 0; i < tw->nchange; i++) {
		change = &tw->change[i];
		if (change->action != TWOWAY_REMOVE)
			continue;
		worktree_remove(change->path, change->oldmode);
		progress_update(meter, ++done);
	}
	worktree_remove_done();

	/* Attributes first, so the files after them follow them */
	todo = commit_alloc(NULL, tw->nchange + 1, sizeof(*todo));
	written = commit_alloc(NULL, tw->nchange + 1, sizeof(*written));
	for (size_t i = 0; i < tw->nchange; i++) {
		change = &tw->change[i];
		if (change->action != TWOWAY_WRITE)
			continue;
		if (twoway_is_attributes(change->path)) {
			worktree_write(change->path, change->newmode,
			    change->newsha, &written[i]);
			progress_update(meter, ++done);
		} else
			todo[ntodo++] = i;
	}
	nworkers = twoway_workers(ntodo);
	if (nworkers > 1)
		twoway_write_parallel(tw, todo, ntodo, nworkers, written,
		    meter, &done);
	else
		for (size_t i = 0; i < ntodo; i++) {
			change = &tw->change[todo[i]];
			worktree_write(change->path, change->newmode,
			    change->newsha, &written[todo[i]]);
			progress_update(meter, ++done);
		}
	free(todo);
	progress_done(meter);
	twoway_update_index(tw, written);
	free(written);
}

void
twoway_free(struct twoway *tw)
{
	for (size_t i = 0; i < tw->nchange; i++)
		free(tw->change[i].path);
	free(tw->change);
	twoway_list_free(&tw->overwrite);
	twoway_list_free(&tw->dirty);
	twoway_list_free(&tw->dirs);
	twoway_list_free(&tw->untracked);
	twoway_list_free(&tw->removed);
	index_free(&tw->index);
}
