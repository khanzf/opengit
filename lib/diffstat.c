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
 * What changed between two commits, shown as git's --stat and --summary
 * show it, as a merge does once it moves HEAD. A file moved unchanged is
 * shown as a rename.
 */

#include <sys/ioctl.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "common.h"
#include "diff.h"
#include "ref.h"
#include "tree.h"
#include "twoway.h"
#include "diffstat.h"

/* Bits of a mode that say what kind of entry it is */
#define DIFFSTAT_MODE_TYPE	0170000
/* Larger files count as binary, as git has them by default */
#define DIFFSTAT_BIG_FILE	(512 * 1024 * 1024)
/* Columns without a terminal to ask */
#define DIFFSTAT_COLUMNS	80

/* One path that changed, or a rename */
struct diffstat_file {
	char		*oldpath;	/* NULL if added */
	char		*newpath;	/* NULL if deleted */
	unsigned	 oldmode;
	unsigned	 newmode;
	uint8_t		 oldsha[HASH_BIN_SIZE];
	uint8_t		 newsha[HASH_BIN_SIZE];
	char		*name;		/* As the stat line shows it */
	bool		 binary;
	bool		 gone;		/* Taken by a rename */
	uintmax_t	 added;		/* Lines, or bytes if binary */
	uintmax_t	 deleted;
};

struct diffstat {
	struct diffstat_file	*file;
	size_t			 n;
	size_t			 cap;
};

static char *
diffstat_strdup(const char *text)
{
	char *copy = strdup(text);

	if (copy == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		common_exit(ENOMEM);
	}
	return (copy);
}

/* tree_diff callback: note a path that differs */
static void
diffstat_collect(const char *path, const struct tree_entry *old,
    const struct tree_entry *new, void *arg)
{
	struct diffstat *ds = arg;
	struct diffstat_file *file;

	if (ds->n == ds->cap) {
		ds->cap = ds->cap == 0 ? 64 : ds->cap * 2;
		ds->file = reallocarray(ds->file, ds->cap, sizeof(*ds->file));
		if (ds->file == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			common_exit(ENOMEM);
		}
	}
	file = &ds->file[ds->n++];
	memset(file, 0, sizeof(*file));
	if (old != NULL) {
		file->oldpath = diffstat_strdup(path);
		file->oldmode = old->mode;
		memcpy(file->oldsha, old->sha, sizeof(file->oldsha));
	}
	if (new != NULL) {
		file->newpath = diffstat_strdup(path);
		file->newmode = new->mode;
		memcpy(file->newsha, new->sha, sizeof(file->newsha));
	}
}

/* The part of path after its last slash */
static const char *
diffstat_basename(const char *path)
{
	const char *slash = strrchr(path, '/');

	return (slash != NULL ? slash + 1 : path);
}

/* Whether a rename may join what was deleted and what was added */
static bool
diffstat_same_kind(const struct diffstat_file *gone,
    const struct diffstat_file *added)
{
	return ((gone->oldmode & DIFFSTAT_MODE_TYPE) ==
	    (added->newmode & DIFFSTAT_MODE_TYPE) &&
	    (gone->oldmode & DIFFSTAT_MODE_TYPE) != TREE_MODE_GITLINK &&
	    memcmp(gone->oldsha, added->newsha, HASH_BIN_SIZE) == 0);
}

/*
 * Join each added file to a deleted one with the same content as a
 * rename, one of the same name first. The rename takes the added file's
 * place and the deleted file is shown no more.
 */
static void
diffstat_renames(struct diffstat *ds)
{
	struct diffstat_file *added, *gone, *best;

	for (size_t i = 0; i < ds->n; i++) {
		added = &ds->file[i];
		if (added->oldpath != NULL)
			continue;
		best = NULL;
		for (size_t j = 0; j < ds->n; j++) {
			gone = &ds->file[j];
			if (gone->newpath != NULL || gone->gone ||
			    !diffstat_same_kind(gone, added))
				continue;
			if (best == NULL)
				best = gone;
			if (strcmp(diffstat_basename(gone->oldpath),
			    diffstat_basename(added->newpath)) == 0) {
				best = gone;
				break;
			}
		}
		if (best == NULL)
			continue;
		best->gone = true;
		added->oldpath = best->oldpath;
		best->oldpath = NULL;
		added->oldmode = best->oldmode;
		memcpy(added->oldsha, best->oldsha, sizeof(added->oldsha));
	}
}

/* Whether path prints as itself, not quoted */
static bool
diffstat_plain(const char *path)
{
	char *quoted = common_quote_path(path);
	bool plain = strcmp(quoted, path) == 0;

	free(quoted);
	return (plain);
}

/*
 * A rename's name: what the paths share shown once, as in
 * "dir/{old => new}/file", unless one must be quoted
 * Pretty much a clone of git's pprint_rename() in diff.c:
 * https://github.com/git/git/blob/master/diff.c
 */
static char *
diffstat_rename_name(const char *from, const char *to)
{
	size_t fromlen = strlen(from), tolen = strlen(to);
	size_t prefix = 0, suffix = 0, frommid, tomid, floor;
	char *name, *qfrom, *qto;

	if (!diffstat_plain(from) || !diffstat_plain(to)) {
		qfrom = common_quote_path(from);
		qto = common_quote_path(to);
		if (asprintf(&name, "%s => %s", qfrom, qto) == -1)
			name = NULL;
		free(qfrom);
		free(qto);
		goto done;
	}
	/* Whole directories in front, up to and with a slash */
	for (size_t i = 0; i < fromlen && i < tolen && from[i] == to[i]; i++)
		if (from[i] == '/')
			prefix = i + 1;
	/* Whole names at the end, from a slash, which may be the prefix's */
	floor = prefix > 0 ? prefix - 1 : 0;
	for (size_t i = 1; i <= fromlen - floor && i <= tolen - floor &&
	    from[fromlen - i] == to[tolen - i]; i++)
		if (from[fromlen - i] == '/')
			suffix = i;
	frommid = fromlen > prefix + suffix ? fromlen - prefix - suffix : 0;
	tomid = tolen > prefix + suffix ? tolen - prefix - suffix : 0;
	if (prefix + suffix == 0) {
		if (asprintf(&name, "%s => %s", from, to) == -1)
			name = NULL;
	} else if (asprintf(&name, "%.*s{%.*s => %.*s}%s", (int)prefix, from,
	    (int)frommid, from + prefix, (int)tomid, to + prefix,
	    from + fromlen - suffix) == -1)
		name = NULL;
done:
	if (name == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		common_exit(ENOMEM);
	}
	return (name);
}

/* A side's content: a blob, or for a submodule the line git shows */
static char *
diffstat_load(const uint8_t *sha, unsigned mode, size_t *size)
{
	char hex[HASH_SIZE + 1], *data;

	sha_bin_to_str((uint8_t *)sha, hex);
	hex[HASH_SIZE] = '\0';
	if ((mode & DIFFSTAT_MODE_TYPE) == TREE_MODE_GITLINK) {
		if (asprintf(&data, "Subproject commit %s\n", hex) == -1) {
			fprintf(stderr, "Unable to allocate memory\n");
			common_exit(ENOMEM);
		}
		*size = strlen(data);
		return (data);
	}
	if (!ref_object_exists(hex) || ref_object_type(hex) != OBJ_BLOB) {
		fprintf(stderr, "fatal: unable to read %s\n", hex);
		common_exit(128);
	}
	return (ref_object_content(hex, size));
}

/* Count the lines file adds and deletes, or its bytes if binary */
static void
diffstat_count(struct diffstat_file *file, struct diff_result *res)
{
	char *olddata = NULL, *newdata = NULL;
	size_t oldsize = 0, newsize = 0;

	/* A rename or a mode change alone changes nothing: Bin if binary */
	if (file->oldpath != NULL && file->newpath != NULL &&
	    memcmp(file->oldsha, file->newsha, HASH_BIN_SIZE) == 0) {
		newdata = diffstat_load(file->newsha, file->newmode, &newsize);
		file->binary = newsize > DIFFSTAT_BIG_FILE ||
		    diff_is_binary(newdata, newsize);
		free(newdata);
		return;
	}
	if (file->oldpath != NULL)
		olddata = diffstat_load(file->oldsha, file->oldmode,
		    &oldsize);
	if (file->newpath != NULL)
		newdata = diffstat_load(file->newsha, file->newmode,
		    &newsize);
	if (oldsize > DIFFSTAT_BIG_FILE || newsize > DIFFSTAT_BIG_FILE ||
	    diff_is_binary(olddata != NULL ? olddata : "", oldsize) ||
	    diff_is_binary(newdata != NULL ? newdata : "", newsize) ||
	    !diff_texts(res, olddata != NULL ? olddata : "", oldsize,
	    newdata != NULL ? newdata : "", newsize)) {
		file->binary = true;
		file->deleted = oldsize;
		file->added = newsize;
	} else {
		for (long i = 0; i < res->old.nlines; i++)
			file->deleted += res->old.changed[i];
		for (long i = 0; i < res->new.nlines; i++)
			file->added += res->new.changed[i];
	}
	free(olddata);
	free(newdata);
}

/* Digits in number */
static int
diffstat_digits(uintmax_t number)
{
	int digits = 1;

	while (number >= 10) {
		number /= 10;
		digits++;
	}
	return (digits);
}

/* Columns the stat may take: $COLUMNS, else the terminal's, else 80 */
static int
diffstat_columns(void)
{
	struct winsize ws;
	const char *env = getenv("COLUMNS");
	long columns;
	char *end;

	if (env != NULL && *env != '\0') {
		columns = strtol(env, &end, 10);
		if (*end == '\0' && columns > 0 && columns < INT32_MAX)
			return ((int)columns);
	}
	if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0)
		return (ws.ws_col);
	return (DIFFSTAT_COLUMNS);
}

/* Marks for count lines when most must fit graph, never 0 for a change */
static uintmax_t
diffstat_shrink(uintmax_t count, int graph, uintmax_t most)
{
	return (((count * (uintmax_t)(graph - 1)) / most) + (count != 0));
}

/*
 * The + and - marks for a file's lines, graph wide when most lines
 * changed in one file. Drawn as is if most fits. Otherwise the side with
 * fewer lines, deletions on a tie, is shrunk alone and the other side
 * gets the rest of the pair's share, 2 at least when both changed.
 */
static void
diffstat_marks(uintmax_t added, uintmax_t deleted, int graph,
    uintmax_t most, uintmax_t *plus, uintmax_t *minus)
{
	uintmax_t share, *fewer, *other;

	*plus = added;
	*minus = deleted;
	if (most <= (uintmax_t)graph)
		return;
	share = diffstat_shrink(added + deleted, graph, most);
	if (added != 0 && deleted != 0 && share < 2)
		share = 2;
	fewer = added < deleted ? plus : minus;
	other = fewer == plus ? minus : plus;
	*fewer = diffstat_shrink(*fewer, graph, most);
	*other = share - *fewer;
}

static void
diffstat_repeat(char mark, uintmax_t count)
{
	for (uintmax_t i = 0; i < count; i++)
		putchar(mark);
}

/* Print one stat line, the name cut from the left to fit */
static void
diffstat_line(const struct diffstat_file *file, int namewidth,
    int numberwidth, int graph, uintmax_t most)
{
	const char *name = file->name, *more = "", *slash;
	uintmax_t add = file->added, del = file->deleted, plus, minus;
	int room = namewidth, pad;
	size_t len = strlen(name);

	if (len > (size_t)namewidth) {
		more = "...";
		room = namewidth > 3 ? namewidth - 3 : 0;
		name += len - room;
		/* Start at a whole name if one is left */
		if ((slash = strchr(name, '/')) != NULL)
			name = slash;
	}
	pad = room - (int)strlen(name);
	printf(" %s%s%*s | ", more, name, pad > 0 ? pad : 0, "");
	if (file->binary) {
		printf("%*s", numberwidth, "Bin");
		if (add != 0 || del != 0)
			printf(" %ju -> %ju bytes", del, add);
		putchar('\n');
		return;
	}
	diffstat_marks(add, del, graph, most, &plus, &minus);
	printf("%*ju%s", numberwidth, add + del, add + del != 0 ? " " : "");
	diffstat_repeat('+', plus);
	diffstat_repeat('-', minus);
	putchar('\n');
}

/*
 * Print the stat lines and the total, as git's --stat
 * Inspired by GNU git, show_stats() in diff.c:
 * https://github.com/git/git/blob/master/diff.c
 */
static void
diffstat_print_stat(const struct diffstat *ds)
{
	uintmax_t most = 0, change, adds = 0, dels = 0;
	int namewidth = 0, numberwidth = 0, binwidth = 0, graph, width;
	int files = 0, len;

	for (size_t i = 0; i < ds->n; i++) {
		const struct diffstat_file *file = &ds->file[i];

		if (file->gone)
			continue;
		files++;
		len = (int)strlen(file->name);
		if (len > namewidth)
			namewidth = len;
		if (file->binary) {
			len = 14 + diffstat_digits(file->added) +
			    diffstat_digits(file->deleted);
			if (len > binwidth)
				binwidth = len;
			/* Wide enough for "Bin" */
			if (numberwidth < 3)
				numberwidth = 3;
			continue;
		}
		change = file->added + file->deleted;
		if (change > most)
			most = change;
		adds += file->added;
		dels += file->deleted;
	}
	if (diffstat_digits(most) > numberwidth)
		numberwidth = diffstat_digits(most);

	/* Wanted widths first, then cut to the columns there are */
	width = diffstat_columns();
	if (width < 16 + 6 + numberwidth)
		width = 16 + 6 + numberwidth;
	if (most + 4 > (uintmax_t)binwidth)
		graph = most > INT32_MAX ? INT32_MAX : (int)most;
	else
		graph = binwidth - 4;
	if ((intmax_t)namewidth + numberwidth + 6 + graph > width) {
		/* The graph gets 3/8 of the line at most, 6 at least */
		if (graph > ((width * 3) / 8) - numberwidth - 6) {
			graph = ((width * 3) / 8) - numberwidth - 6;
			if (graph < 6)
				graph = 6;
		}
		if (namewidth > width - numberwidth - 6 - graph)
			namewidth = width - numberwidth - 6 - graph;
		else
			graph = width - numberwidth - 6 - namewidth;
	}

	for (size_t i = 0; i < ds->n; i++)
		if (!ds->file[i].gone)
			diffstat_line(&ds->file[i], namewidth, numberwidth,
			    graph, most);

	printf(" %d file%s changed", files, files == 1 ? "" : "s");
	/* Both shown when neither is, as for binary files alone */
	if (adds != 0 || dels == 0)
		printf(", %ju insertion%s(+)", adds, adds == 1 ? "" : "s");
	if (dels != 0 || adds == 0)
		printf(", %ju deletion%s(-)", dels, dels == 1 ? "" : "s");
	putchar('\n');
}

/* Print what --summary tells of: files made, removed, renamed or chmod'ed */
static void
diffstat_print_summary(const struct diffstat *ds)
{
	const struct diffstat_file *file;
	char *quoted;

	for (size_t i = 0; i < ds->n; i++) {
		file = &ds->file[i];
		if (file->gone)
			continue;
		if (file->oldpath == NULL || file->newpath == NULL) {
			quoted = common_quote_path(file->oldpath == NULL ?
			    file->newpath : file->oldpath);
			printf(" %s mode %06o %s\n",
			    file->oldpath == NULL ? "create" : "delete",
			    file->oldpath == NULL ? file->newmode :
			    file->oldmode, quoted);
			free(quoted);
			continue;
		}
		if (strcmp(file->oldpath, file->newpath) != 0)
			printf(" rename %s (100%%)\n", file->name);
		if (file->oldmode == file->newmode)
			continue;
		printf(" mode change %06o => %06o", file->oldmode,
		    file->newmode);
		/* A rename's line already named it */
		if (strcmp(file->oldpath, file->newpath) == 0) {
			quoted = common_quote_path(file->newpath);
			printf(" %s", quoted);
			free(quoted);
		}
		putchar('\n');
	}
}

/*
 * Print what changed from the commit old to the commit new, as a merge
 * shows it with --stat and --summary
 */
void
diffstat_commits(const char *old, const char *new)
{
	uint8_t oldtree[HASH_BIN_SIZE], newtree[HASH_BIN_SIZE];
	struct diff_result res;
	struct diffstat ds;
	struct diffstat_file *file;

	memset(&ds, 0, sizeof(ds));
	memset(&res, 0, sizeof(res));
	twoway_commit_tree(old, oldtree);
	twoway_commit_tree(new, newtree);
	tree_diff(oldtree, newtree, diffstat_collect, &ds);
	/* Nothing changed: git shows nothing at all */
	if (ds.n == 0)
		return;
	diffstat_renames(&ds);
	for (size_t i = 0; i < ds.n; i++) {
		file = &ds.file[i];
		if (file->gone)
			continue;
		if (file->oldpath != NULL && file->newpath != NULL &&
		    strcmp(file->oldpath, file->newpath) != 0)
			file->name = diffstat_rename_name(file->oldpath,
			    file->newpath);
		else
			file->name = common_quote_path(file->newpath != NULL ?
			    file->newpath : file->oldpath);
		diffstat_count(file, &res);
	}
	diff_free(&res);

	diffstat_print_stat(&ds);
	diffstat_print_summary(&ds);
	for (size_t i = 0; i < ds.n; i++) {
		free(ds.file[i].oldpath);
		free(ds.file[i].newpath);
		free(ds.file[i].name);
	}
	free(ds.file);
}
