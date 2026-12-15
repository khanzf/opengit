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
 * Show the changes between commits, the index and the work tree as git diff
 * does, from the lines lib/diff.c finds changed
 */

#include <sys/param.h>
#include <sys/stat.h>
#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "lib/common.h"
#include "lib/commit.h"
#include "lib/diff.h"
#include "lib/index.h"
#include "lib/ini.h"
#include "lib/ref.h"
#include "lib/tree.h"
#include "lib/worktree.h"
#include "diff.h"
#include "pager.h"

/* Context lines git shows by default */
#define DIFF_CONTEXT		3
/* Tags followed to reach a tree at most */
#define DIFF_MAX_PEEL		32
/* Larger files show as binary, as git does by default */
#define DIFF_BIG_FILE		(512 * 1024 * 1024)
/* Bits of a mode that say what kind of entry it is */
#define DIFF_MODE_TYPE		0170000

static const char diff_null_sha[HASH_SIZE + 1] =
    "0000000000000000000000000000000000000000";

enum diff_opt {
	DIFF_OPT_UNIFIED = 1000,
	DIFF_OPT_CACHED
};

static struct option long_options[] =
{
	{"unified",	required_argument,	NULL,	DIFF_OPT_UNIFIED},
	{"cached",	no_argument,		NULL,	DIFF_OPT_CACHED},
	{"staged",	no_argument,		NULL,	DIFF_OPT_CACHED},
	{NULL, 0, NULL, 0}
};

/* One side of a file pair */
struct diff_file {
	bool		 present;
	unsigned	 mode;
	char		 sha[HASH_SIZE + 1];
	char		*data;
	size_t		 size;
	bool		 loaded;	/* data is read already */
};

struct diff_opts {
	long			 context;
	struct diff_result	 res;	/* Reused for every file */
	bool			 filemode;	/* core.filemode */
	bool			 implicit;	/* No commit was named */
	bool			 index_time_known;
	struct timespec		 index_time;	/* When the index was written */
};

static void
diff_usage(FILE *fp)
{
	fprintf(fp, "usage: ogit diff [-U<n>] [<commit>]\n");
	fprintf(fp, "   or: ogit diff [-U<n>] --cached [<commit>]\n");
	fprintf(fp, "   or: ogit diff [-U<n>] <commit> <commit>\n");
	fprintf(fp, "   or: ogit diff [-U<n>] <commit>..<commit>\n");
}

/* Load a side's content: a blob, or for a submodule the line git shows */
static void
diff_file_load(struct diff_file *file)
{
	int len;

	if (file->loaded)
		return;
	file->data = NULL;
	file->size = 0;
	if (!file->present)
		return;
	if ((file->mode & DIFF_MODE_TYPE) == TREE_MODE_GITLINK) {
		file->data = malloc(HASH_SIZE + 20);
		if (file->data == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			exit(ENOMEM);
		}
		len = snprintf(file->data, HASH_SIZE + 20,
		    "Subproject commit %s\n",
		    file->sha);
		file->size = len;
		return;
	}
	if (!ref_object_exists(file->sha) ||
	    ref_object_type(file->sha) != OBJ_BLOB) {
		fprintf(stderr, "fatal: unable to read %s\n", file->sha);
		exit(128);
	}
	file->data = ref_object_content(file->sha, &file->size);
}

/* Print prefix and path as one name, quoted as git quotes it if needed */
static void
diff_print_name(const char *prefix, const char *path)
{
	char buf[PATH_MAX + 3], *quoted;

	snprintf(buf, sizeof(buf), "%s%s", prefix, path);
	quoted = common_quote_path(buf);
	fputs(quoted, stdout);
	free(quoted);
}

/* The ---, +++ name: /dev/null if absent, a tab after a name with a space */
static void
diff_print_label(const char *marker, const char *prefix, const char *path,
    bool present)
{
	fputs(marker, stdout);
	if (!present)
		fputs("/dev/null", stdout);
	else {
		diff_print_name(prefix, path);
		if (strchr(path, ' ') != NULL)
			putchar('\t');
	}
	putchar('\n');
}

static void
diff_print_line(char sign, const struct diff_side *side, long line)
{
	const char *text;
	size_t len;
	bool newline;

	newline = diff_line(side, line, &text, &len);
	putchar(sign);
	fwrite(text, 1, len, stdout);
	if (!newline)
		fputs("\n\\ No newline at end of file\n", stdout);
}

/*
 * The length of the well-formed UTF-8 at the start of text, by table 3-7 of
 * the Unicode Standard. A hunk header is cut there, so that a line cut short
 * or in another encoding prints no broken character.
 */
static size_t
diff_utf8_prefix(const char *text, size_t len)
{
	const unsigned char *bytes = (const unsigned char *)text;
	unsigned char lo, hi;
	size_t pos = 0, seqlen;

	while (pos < len) {
		if (bytes[pos] < 0x80) {
			pos++;
			continue;
		}
		/* The range of the second byte, narrower for some leads */
		lo = 0x80;
		hi = 0xbf;
		if (bytes[pos] >= 0xc2 && bytes[pos] <= 0xdf)
			seqlen = 2;
		else if (bytes[pos] >= 0xe0 && bytes[pos] <= 0xef) {
			seqlen = 3;
			if (bytes[pos] == 0xe0)
				lo = 0xa0;
			else if (bytes[pos] == 0xed)
				hi = 0x9f;
		} else if (bytes[pos] >= 0xf0 && bytes[pos] <= 0xf4) {
			seqlen = 4;
			if (bytes[pos] == 0xf0)
				lo = 0x90;
			else if (bytes[pos] == 0xf4)
				hi = 0x8f;
		} else
			break;
		if (len - pos < seqlen || bytes[pos + 1] < lo ||
		    bytes[pos + 1] > hi)
			break;
		for (size_t k = 2; k < seqlen; k++)
			if (bytes[pos + k] < 0x80 || bytes[pos + k] > 0xbf)
				return (pos);
		pos += seqlen;
	}
	return (pos);
}

/* Print a hunk range: the start from 1, or the line before if empty */
static void
diff_print_range(char sign, long start, long count)
{
	printf("%c%ld", sign, count == 0 ? start : start + 1);
	if (count != 1)
		printf(",%ld", count);
}

/* Print the hunks of two texts diffed into opts->res */
static void
diff_print_text(const struct diff_file *oldfile,
    const struct diff_file *newfile,
    const char *path, struct diff_opts *opts)
{
	const struct diff_result *res = &opts->res;
	struct diff_hunk *hunks;
	size_t nhunks;
	long oldline, newline, end1, end2;

	nhunks = diff_hunks(res, opts->context, &hunks);
	if (nhunks > 0) {
		diff_print_label("--- ", "a/", path, oldfile->present);
		diff_print_label("+++ ", "b/", path, newfile->present);
	}
	for (size_t h = 0; h < nhunks; h++) {
		fputs("@@ ", stdout);
		diff_print_range('-', hunks[h].old_start, hunks[h].old_count);
		putchar(' ');
		diff_print_range('+', hunks[h].new_start, hunks[h].new_count);
		fputs(" @@", stdout);
		if (hunks[h].func != NULL) {
			putchar(' ');
			fwrite(hunks[h].func, 1, diff_utf8_prefix(hunks[h].func,
			    hunks[h].funclen), stdout);
		}
		putchar('\n');

		/* Removed lines first, then added, then the context after */
		oldline = hunks[h].old_start;
		newline = hunks[h].new_start;
		end1 = oldline + hunks[h].old_count;
		end2 = newline + hunks[h].new_count;
		while (oldline < end1 || newline < end2) {
			if ((oldline < end1 && res->old.changed[oldline]) ||
			    (newline < end2 && res->new.changed[newline])) {
				for (; oldline < end1 &&
				    res->old.changed[oldline]; oldline++)
					diff_print_line('-', &res->old,
					    oldline);
				for (; newline < end2 &&
				    res->new.changed[newline]; newline++)
					diff_print_line('+', &res->new,
					    newline);
			} else {
				diff_print_line(' ', &res->old, oldline);
				oldline++;
				newline++;
			}
		}
	}
	free(hunks);
}

/* Print one file's change, oldfile or newfile absent if added or deleted */
static void
diff_print_pair(const char *path, struct diff_file *oldfile,
    struct diff_file *newfile,
    struct diff_opts *opts)
{
	fputs("diff --git ", stdout);
	diff_print_name("a/", path);
	putchar(' ');
	diff_print_name("b/", path);
	putchar('\n');

	if (!oldfile->present)
		printf("new file mode %06o\n", newfile->mode);
	else if (!newfile->present)
		printf("deleted file mode %06o\n", oldfile->mode);
	else if (oldfile->mode != newfile->mode)
		printf("old mode %06o\nnew mode %06o\n", oldfile->mode,
		    newfile->mode);

	/* Only the mode changed */
	if (strcmp(oldfile->sha, newfile->sha) == 0) {
		free(oldfile->data);
		free(newfile->data);
		oldfile->data = newfile->data = NULL;
		return;
	}

	printf("index %.*s..%.*s", ref_abbrev(oldfile->sha), oldfile->sha,
	    ref_abbrev(newfile->sha), newfile->sha);
	if (oldfile->present && newfile->present &&
	    oldfile->mode == newfile->mode)
		printf(" %06o", oldfile->mode);
	putchar('\n');

	diff_file_load(oldfile);
	diff_file_load(newfile);
	/* A file too large to read in has no data, so check sizes first */
	if (oldfile->size > DIFF_BIG_FILE || newfile->size > DIFF_BIG_FILE ||
	    diff_is_binary(oldfile->data != NULL ? oldfile->data : "",
	    oldfile->size) ||
	    diff_is_binary(newfile->data != NULL ? newfile->data : "",
	    newfile->size) ||
	    !diff_texts(&opts->res, oldfile->data, oldfile->size, newfile->data,
	    newfile->size)) {
		fputs("Binary files ", stdout);
		if (oldfile->present)
			diff_print_name("a/", path);
		else
			fputs("/dev/null", stdout);
		fputs(" and ", stdout);
		if (newfile->present)
			diff_print_name("b/", path);
		else
			fputs("/dev/null", stdout);
		fputs(" differ\n", stdout);
	} else
		diff_print_text(oldfile, newfile, path, opts);
	free(oldfile->data);
	free(newfile->data);
	oldfile->data = newfile->data = NULL;
}

static void
diff_file_set(struct diff_file *file, const struct tree_entry *entry)
{
	file->present = entry != NULL;
	file->mode = entry != NULL ? entry->mode : 0;
	if (entry != NULL)
		sha_bin_to_str((uint8_t *)entry->sha, file->sha);
	else
		strlcpy(file->sha, diff_null_sha, sizeof(file->sha));
	file->data = NULL;
	file->size = 0;
	file->loaded = false;
}

/* tree_diff callback: print a path that differs */
static void
diff_changed(const char *path, const struct tree_entry *old,
    const struct tree_entry *new, void *arg)
{
	struct diff_opts *opts = arg;
	struct diff_file oldfile, newfile, none;

	diff_file_set(&oldfile, old);
	diff_file_set(&newfile, new);
	diff_file_set(&none, NULL);

	/* A file turned symlink or submodule shows as deleted, then added */
	if (oldfile.present && newfile.present &&
	    (oldfile.mode & DIFF_MODE_TYPE) !=
	    (newfile.mode & DIFF_MODE_TYPE)) {
		diff_print_pair(path, &oldfile, &none, opts);
		diff_print_pair(path, &none, &newfile, opts);
	} else
		diff_print_pair(path, &oldfile, &newfile, opts);
}

/*
 * Resolve name to the tree it means, following tags and commits. Print
 * git's error and return false if it means none.
 */
static bool
diff_resolve_tree(const char *name, uint8_t *tree)
{
	struct commitcontent cc;
	char sha[HASH_SIZE + 1], target[HASH_SIZE + 1];
	int type, i;

	if (!ref_resolve(name, sha)) {
		fprintf(stderr, "fatal: ambiguous argument '%s': unknown "
		    "revision or path not in the working tree.\n"
		    "Use '--' to separate paths from revisions, like this:\n"
		    "'git <command> [<revision>...] -- [<file>...]'\n", name);
		return (false);
	}
	for (i = 0; i < DIFF_MAX_PEEL && commit_peel_tag(sha, target); i++)
		strlcpy(sha, target, sizeof(sha));
	if (!ref_object_exists(sha)) {
		fprintf(stderr, "fatal: bad object %s\n", name);
		return (false);
	}
	type = ref_object_type(sha);
	if (type == OBJ_COMMIT) {
		if (!commit_read(sha, &cc) ||
		    !common_sha_hex_valid(cc.treesha)) {
			fprintf(stderr, "fatal: unable to read commit %s\n",
			    sha);
			return (false);
		}
		strlcpy(sha, cc.treesha, sizeof(sha));
		free_commitcontent(&cc);
		type = ref_object_type(sha);
	}
	if (type == OBJ_BLOB) {
		fprintf(stderr, "fatal: comparing blobs is not supported "
		    "yet\n");
		return (false);
	}
	if (type != OBJ_TREE) {
		fprintf(stderr, "error: object %s is a %s, not a tree\n", sha,
		    common_object_type_name(type));
		fprintf(stderr, "fatal: invalid object %s given.\n", name);
		return (false);
	}
	sha_str_to_bin_network(sha, tree);
	return (true);
}

/* A path on one side of a comparison, from a tree or the index */
struct diff_entry {
	char			*path;
	unsigned		 mode;
	uint8_t			 sha[HASH_BIN_SIZE];
	const struct dircleaf	*leaf;		/* Its index entry, or NULL */
	bool			 unmerged;	/* Index entries in conflict */
	bool			 intent;	/* Added with git add -N */
	bool			 skip;		/* Skip-worktree */
};

/* Paths sorted as git sorts them */
struct diff_list {
	struct diff_entry	*entries;
	size_t			 n;
	size_t			 cap;
};

/* What a comparison is between */
enum diff_mode {
	DIFF_INDEX_WORKTREE,	/* ogit diff */
	DIFF_COMMIT_INDEX,	/* ogit diff --cached [<commit>] */
	DIFF_COMMIT_WORKTREE	/* ogit diff <commit> */
};

/* Add an entry for path to list and return it */
static struct diff_entry *
diff_list_add(struct diff_list *list, const char *path)
{
	struct diff_entry *entry;

	if (list->n == list->cap) {
		list->cap = list->cap > 0 ? list->cap * 2 : 64;
		list->entries = reallocarray(list->entries, list->cap,
		    sizeof(*list->entries));
		if (list->entries == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			exit(ENOMEM);
		}
	}
	entry = &list->entries[list->n++];
	memset(entry, 0, sizeof(*entry));
	entry->path = strdup(path);
	if (entry->path == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	return (entry);
}

static void
diff_list_free(struct diff_list *list)
{
	for (size_t i = 0; i < list->n; i++)
		free(list->entries[i].path);
	free(list->entries);
	memset(list, 0, sizeof(*list));
}

/* Add every file under the tree sha to list, path holding its place */
static void
diff_tree_collect(const uint8_t *sha, char *path, size_t len,
    struct diff_list *list)
{
	struct diff_entry *entry;
	struct tree tree;
	size_t added;

	tree_read(sha, &tree);
	for (size_t i = 0; i < tree.n; i++) {
		added = snprintf(path + len, PATH_MAX - len, "%s%s",
		    len > 0 ? "/" : "", tree.entries[i].name);
		if (added >= PATH_MAX - len) {
			fprintf(stderr, "fatal: path too long in tree: %s\n",
			    common_quote_path(path));
			exit(128);
		}
		if (tree.entries[i].mode == TREE_MODE_DIR)
			diff_tree_collect(tree.entries[i].sha, path,
			    len + added,
			    list);
		else {
			entry = diff_list_add(list, path);
			entry->mode = tree.entries[i].mode;
			memcpy(entry->sha, tree.entries[i].sha, HASH_BIN_SIZE);
		}
		path[len] = '\0';
	}
	tree_free(&tree);
}

/* An index entry's mode as a tree has it */
static unsigned
diff_index_mode(const struct dircleaf *leaf)
{
	if ((leaf->mode & DIFF_MODE_TYPE) == 0100000)
		return ((leaf->mode & 0100) ? TREE_MODE_EXEC : TREE_MODE_FILE);
	return (leaf->mode);
}

/* Add each index path to list once, its stages in conflict as one */
static void
diff_index_collect(const struct indextree *index, struct diff_list *list)
{
	const struct dircleaf *leaf;
	struct diff_entry *entry;

	for (int i = 0; i < index->entries; i++) {
		leaf = &index->dircleaf[i];
		if (list->n > 0 &&
		    strcmp(list->entries[list->n - 1].path, leaf->name) == 0)
			continue;
		entry = diff_list_add(list, leaf->name);
		entry->mode = diff_index_mode(leaf);
		memcpy(entry->sha, leaf->sha, HASH_BIN_SIZE);
		entry->leaf = leaf;
		entry->unmerged = INDEX_STAGE(leaf) != 0;
		entry->intent = leaf->isextended &&
		    (leaf->flags2 & DIRC_INTENT_TO_ADD);
		entry->skip = leaf->isextended &&
		    (leaf->flags2 & DIRC_SKIP_WORKTREE);
	}
}

/*
 * Whether the stat data the index keeps says the file is unchanged. A file
 * changed in the same instant the index was written cannot be trusted.
 */
static bool
diff_stat_clean(const struct dircleaf *leaf, const struct stat *st,
    const struct diff_opts *opts)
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
	if (!opts->index_time_known)
		return (false);
	return (leaf->mtime_sec < (uint32_t)opts->index_time.tv_sec ||
	    (leaf->mtime_sec == (uint32_t)opts->index_time.tv_sec &&
	    leaf->mtime_nsec < (uint32_t)opts->index_time.tv_nsec));
}

/* Set file to the index's or a tree's version of entry */
static void
diff_file_from_entry(struct diff_file *file, const struct diff_entry *entry)
{
	file->present = true;
	file->mode = entry->mode;
	sha_bin_to_str((uint8_t *)entry->sha, file->sha);
	file->data = NULL;
	file->size = 0;
	file->loaded = false;
}

/*
 * The mode git gives what the work tree has for entry: a symlink, or a file
 * whose x bit counts unless core.filemode is off
 */
static unsigned
diff_worktree_mode(const struct stat *st, const struct diff_entry *entry,
    const struct diff_opts *opts)
{
	if (S_ISLNK(st->st_mode))
		return (TREE_MODE_LINK);
	if (opts->filemode)
		return ((st->st_mode & S_IXUSR) ? TREE_MODE_EXEC :
		    TREE_MODE_FILE);
	if (entry->mode == TREE_MODE_EXEC || entry->mode == TREE_MODE_FILE)
		return (entry->mode);
	return (TREE_MODE_FILE);
}

/* Set file to what the work tree has at the index entry */
static void
diff_file_from_worktree(struct diff_file *file, const struct diff_entry *entry,
    const struct diff_opts *opts)
{
	struct worktree_file wf;
	struct stat st;
	size_t blocked;
	unsigned mode;

	diff_file_set(file, NULL);
	/* Not checked out, or a submodule: taken as the index has it */
	if (entry->skip || entry->mode == TREE_MODE_GITLINK) {
		diff_file_from_entry(file, entry);
		return;
	}
	if (worktree_lstat(entry->path, &st, &blocked) != WORKTREE_PRESENT)
		return;
	if (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode))
		return;
	mode = diff_worktree_mode(&st, entry, opts);
	if (!entry->unmerged && !entry->intent && mode == entry->mode &&
	    diff_stat_clean(entry->leaf, &st, opts)) {
		diff_file_from_entry(file, entry);
		return;
	}

	if (worktree_read(entry->path, DIFF_BIG_FILE,
	    &wf) != WORKTREE_PRESENT ||
	    (!S_ISREG(wf.st.st_mode) && !S_ISLNK(wf.st.st_mode))) {
		free(wf.data);
		return;
	}
	file->present = true;
	file->mode = diff_worktree_mode(&wf.st, entry, opts);
	sha_bin_to_str(wf.sha, file->sha);
	file->data = wf.data;
	file->size = wf.size;
	file->loaded = true;
}

/*
 * Print the change at one path: oldent from the old side, newent from the
 * new, either NULL where the path is absent
 */
static void
diff_entries(const struct diff_entry *oldent, const struct diff_entry *newent,
    enum diff_mode mode, struct diff_opts *opts)
{
	struct diff_file oldfile, newfile, none;
	const char *path = oldent != NULL ? oldent->path : newent->path;
	char *quoted;

	/* git shows a conflict this way, not as a diff */
	if (newent != NULL && newent->unmerged &&
	    mode != DIFF_COMMIT_WORKTREE) {
		quoted = common_quote_path(path);
		printf("* Unmerged path %s\n", quoted);
		free(quoted);
		return;
	}

	diff_file_set(&oldfile, NULL);
	diff_file_set(&newfile, NULL);
	diff_file_set(&none, NULL);
	/* A path added with git add -N is not in the index yet */
	if (oldent != NULL && !(mode == DIFF_INDEX_WORKTREE && oldent->intent))
		diff_file_from_entry(&oldfile, oldent);
	if (newent != NULL && mode == DIFF_COMMIT_INDEX) {
		if (!newent->intent)
			diff_file_from_entry(&newfile, newent);
	} else if (newent != NULL)
		diff_file_from_worktree(&newfile, newent, opts);

	if (!oldfile.present && !newfile.present)
		return;
	if (oldfile.present && newfile.present &&
	    oldfile.mode == newfile.mode &&
	    strcmp(oldfile.sha, newfile.sha) == 0) {
		free(newfile.data);
		return;
	}
	/* A file turned symlink or submodule shows as deleted, then added */
	if (oldfile.present && newfile.present &&
	    (oldfile.mode & DIFF_MODE_TYPE) !=
	    (newfile.mode & DIFF_MODE_TYPE)) {
		diff_print_pair(path, &oldfile, &none, opts);
		diff_print_pair(path, &none, &newfile, opts);
	} else
		diff_print_pair(path, &oldfile, &newfile, opts);
}

/* Print the changes from the paths in left to those in right */
static void
diff_lists(const struct diff_list *left, const struct diff_list *right,
    enum diff_mode mode, struct diff_opts *opts)
{
	const struct diff_entry *oldent, *newent;
	size_t oldpos = 0, newpos = 0;
	int cmp;

	while (oldpos < left->n || newpos < right->n) {
		oldent = oldpos < left->n ? &left->entries[oldpos] : NULL;
		newent = newpos < right->n ? &right->entries[newpos] : NULL;
		if (oldent != NULL && newent != NULL)
			cmp = strcmp(oldent->path, newent->path);
		else
			cmp = oldent != NULL ? -1 : 1;
		if (cmp < 0) {
			newent = NULL;
			oldpos++;
		} else if (cmp > 0) {
			oldent = NULL;
			newpos++;
		} else {
			oldpos++;
			newpos++;
		}
		diff_entries(oldent, newent, mode, opts);
	}
}

/*
 * Compare the index with the work tree, or the tree of name, if not NULL,
 * with the index or the work tree. Return git's exit status.
 */
static int
diff_with_index(const char *name, enum diff_mode mode, struct diff_opts *opts)
{
	struct diff_list left = { 0 }, right = { 0 };
	struct indextree index;
	char indexpath[PATH_MAX], path[PATH_MAX], sha[HASH_SIZE + 1];
	uint8_t tree[HASH_BIN_SIZE];
	struct stat st;

	/* With no commit yet, HEAD is an empty tree */
	if (name != NULL && !(strcmp(name, "HEAD") == 0 && opts->implicit &&
	    !ref_resolve("HEAD", sha))) {
		if (!diff_resolve_tree(name, tree))
			return (128);
		path[0] = '\0';
		diff_tree_collect(tree, path, 0, &left);
	}

	opts->filemode = true;
	for (struct section *s = sections; s != NULL; s = s->next)
		if (s->type == CORE && s->filemode == FALSE)
			opts->filemode = false;
	snprintf(indexpath, sizeof(indexpath), "%s/index", dotgitpath);
	if (stat(indexpath, &st) == 0) {
		opts->index_time = st.st_mtim;
		opts->index_time_known = true;
	}
	index_load(&index);
	diff_index_collect(&index, &right);

	pager_start();
	diff_lists(mode == DIFF_INDEX_WORKTREE ? &right : &left, &right, mode,
	    opts);

	diff_list_free(&left);
	diff_list_free(&right);
	index_free(&index);
	return (0);
}

/* Parse -U's value as git does: digits only */
static bool
diff_parse_context(const char *str, long *context)
{
	char *end;

	errno = 0;
	*context = strtol(str, &end, 10);
	return (*str != '\0' && *end == '\0' && errno == 0 && *context >= 0 &&
	    *context <= INT_MAX);
}

int
diff_main(int argc, char *argv[])
{
	struct diff_opts opts = { .context = DIFF_CONTEXT };
	uint8_t old[HASH_BIN_SIZE], new[HASH_BIN_SIZE];
	char *names[2], *dots, *range = NULL;
	bool cached = false;
	int ch, ret = 0;

	argc--; argv++;

	opterr = 0;	/* Errors are reported below, worded as git does */
	while ((ch = getopt_long(argc, argv, "hU:", long_options, NULL)) != -1)
		switch (ch) {
		case 'h':
			diff_usage(stdout);
			return (0);
		case DIFF_OPT_CACHED:
			cached = true;
			break;
		case 'U':
		case DIFF_OPT_UNIFIED:
			if (!diff_parse_context(optarg, &opts.context)) {
				fprintf(stderr, "error: switch `U' expects a "
				    "numerical value\n");
				diff_usage(stderr);
				return (129);
			}
			break;
		default:
			if (optopt != 0)
				fprintf(stderr, "error: unknown switch `%c'\n",
				    optopt);
			else
				fprintf(stderr, "error: unknown option `%s'\n",
				    argv[optind - 1] + 2);
			diff_usage(stderr);
			return (129);
		}
	/* Paths after -- would limit the diff */
	if (optind > 0 && optind < argc &&
	    strcmp(argv[optind - 1], "--") == 0) {
		fprintf(stderr, "fatal: limiting ogit diff to paths is not "
		    "supported yet\n");
		return (128);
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

	/* One commit, or none, is compared with the index or work tree */
	if (cached || argc == 0 ||
	    (argc == 1 && strstr(argv[0], "..") == NULL)) {
		if (argc > 1 || (argc == 1 && strstr(argv[0], "..") != NULL)) {
			diff_usage(stderr);
			return (129);
		}
		opts.implicit = argc == 0;
		if (cached)
			ret = diff_with_index(argc == 1 ? argv[0] : "HEAD",
			    DIFF_COMMIT_INDEX, &opts);
		else if (argc == 1)
			ret = diff_with_index(argv[0], DIFF_COMMIT_WORKTREE,
			    &opts);
		else
			ret = diff_with_index(NULL, DIFF_INDEX_WORKTREE,
			    &opts);
		diff_free(&opts.res);
		if (fflush(stdout) == EOF || ferror(stdout)) {
			fprintf(stderr, "fatal: unable to write to standard "
			    "output\n");
			return (128);
		}
		return (ret);
	}

	/* <a>..<b> means <a> <b>, either empty meaning HEAD */
	if (argc == 1 && (dots = strstr(argv[0], "..")) != NULL) {
		if (dots[2] == '.') {
			fprintf(stderr, "fatal: <commit>...<commit> is not "
			    "supported yet\n");
			return (128);
		}
		range = strdup(argv[0]);
		if (range == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			exit(ENOMEM);
		}
		range[dots - argv[0]] = '\0';
		names[0] = range[0] != '\0' ? range : "HEAD";
		names[1] = dots[2] != '\0' ? range + (dots - argv[0]) + 2 :
		    "HEAD";
	} else if (argc == 2) {
		names[0] = argv[0];
		names[1] = argv[1];
	} else {
		diff_usage(stderr);
		return (129);
	}

	if (!diff_resolve_tree(names[0], old) ||
	    !diff_resolve_tree(names[1], new))
		ret = 128;
	else {
		pager_start();
		tree_diff(old, new, diff_changed, &opts);
	}
	diff_free(&opts.res);
	free(range);

	if (fflush(stdout) == EOF || ferror(stdout)) {
		fprintf(stderr, "fatal: unable to write to standard output\n");
		return (128);
	}
	return (ret);
}
