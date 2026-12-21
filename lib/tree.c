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
 * Read tree objects strictly and walk the difference between two trees,
 * entry by entry, in git's path order.
 */

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "common.h"
#include "ref.h"
#include "tree.h"

/* Whether a tree entry's name is safe to check out */
bool
tree_name_valid(const char *name)
{
	if (name[0] == '\0' || strchr(name, '/') != NULL)
		return (false);
	if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
		return (false);
	if (strcasecmp(name, ".git") == 0)
		return (false);
	return (true);
}

static void
tree_corrupt(const uint8_t *sha)
{
	char hex[HASH_SIZE + 1];

	sha_bin_to_str((uint8_t *)sha, hex);
	hex[HASH_SIZE] = '\0';
	fprintf(stderr, "fatal: tree %s is corrupt\n", hex);
	common_exit(128);
}

/* Compare entries as git sorts them, a tree's name as if it ended in '/' */
static int
tree_entry_cmp(const struct tree_entry *left, const struct tree_entry *right)
{
	const unsigned char *lname = (const unsigned char *)left->name;
	const unsigned char *rname = (const unsigned char *)right->name;
	unsigned cx, cy;

	while (*lname != '\0' && *lname == *rname) {
		lname++;
		rname++;
	}
	cx = *lname != '\0' ? *lname : left->mode == TREE_MODE_DIR ? '/' : 0;
	cy = *rname != '\0' ? *rname : right->mode == TREE_MODE_DIR ? '/' : 0;
	return ((int)cx - (int)cy);
}

static int
tree_entry_bsearch_cmp(const void *first, const void *second)
{
	return (tree_entry_cmp(first, second));
}

/* The mode as git checks it out: a regular file is 644 or 755 */
static bool
tree_mode(const char *str, size_t len, unsigned *mode)
{
	unsigned value = 0;

	if (len == 0 || len > 6)
		return (false);
	for (size_t i = 0; i < len; i++) {
		if (str[i] < '0' || str[i] > '7')
			return (false);
		value = (value * 8) + (str[i] - '0');
	}
	if ((value & 0170000) == 0100000 && (value & ~0170777) == 0)
		*mode = (value & 0100) ? TREE_MODE_EXEC : TREE_MODE_FILE;
	else if (value == TREE_MODE_DIR || value == TREE_MODE_LINK ||
	    value == TREE_MODE_GITLINK)
		*mode = value;
	else
		return (false);
	return (true);
}

/* Read the tree sha, or exit if it is missing or not a sound tree */
void
tree_read(const uint8_t *sha, struct tree *tree)
{
	char hex[HASH_SIZE + 1];
	const char *cursor, *end, *sp, *nul;
	struct tree_entry *entry;
	size_t size, cap = 0;

	sha_bin_to_str((uint8_t *)sha, hex);
	hex[HASH_SIZE] = '\0';
	if (!ref_object_exists(hex) || ref_object_type(hex) != OBJ_TREE) {
		fprintf(stderr, "fatal: unable to read tree %s\n", hex);
		common_exit(128);
	}
	tree->content = ref_object_content(hex, &size);
	tree->entries = NULL;
	tree->n = 0;

	/* Each entry is "<mode> <name>\0<20-byte sha>" */
	cursor = tree->content;
	end = cursor + size;
	while (cursor < end) {
		if (tree->n == cap) {
			cap = cap > 0 ? cap * 2 : 32;
			tree->entries = reallocarray(tree->entries, cap,
			    sizeof(*tree->entries));
			if (tree->entries == NULL) {
				fprintf(stderr, "Unable to allocate memory\n");
				common_exit(ENOMEM);
			}
		}
		entry = &tree->entries[tree->n];
		sp = memchr(cursor, ' ', end - cursor);
		if (sp == NULL || !tree_mode(cursor, sp - cursor, &entry->mode))
			tree_corrupt(sha);
		entry->name = sp + 1;
		nul = memchr(entry->name, '\0', end - entry->name);
		if (nul == NULL || end - (nul + 1) < HASH_BIN_SIZE ||
		    !tree_name_valid(entry->name))
			tree_corrupt(sha);
		memcpy(entry->sha, nul + 1, HASH_BIN_SIZE);
		cursor = nul + 1 + HASH_BIN_SIZE;
		/* Sorted, each name once, or the walk would go wrong */
		if (tree->n > 0 && tree_entry_cmp(&tree->entries[tree->n - 1],
		    entry) >= 0)
			tree_corrupt(sha);
		tree->n++;
	}

	/* A name may not be both a directory and something else */
	for (size_t i = 0; i < tree->n; i++) {
		struct tree_entry key;

		if (tree->entries[i].mode != TREE_MODE_DIR)
			continue;
		key = tree->entries[i];
		key.mode = TREE_MODE_FILE;
		if (bsearch(&key, tree->entries, tree->n,
		    sizeof(*tree->entries),
		    tree_entry_bsearch_cmp) != NULL)
			tree_corrupt(sha);
	}
}

void
tree_free(struct tree *tree)
{
	free(tree->content);
	free(tree->entries);
	tree->content = NULL;
	tree->entries = NULL;
	tree->n = 0;
}

/* Append name to the path at len. Return the new length */
static size_t
tree_path_push(char *path, size_t len, const char *name)
{
	int added;

	added = snprintf(path + len, PATH_MAX - len, "%s%s", len > 0 ? "/" : "",
	    name);
	if (added < 0 || (size_t)added >= PATH_MAX - len) {
		path[len] = '\0';
		fprintf(stderr, "fatal: path too long: %s/%s\n",
		    common_quote_path(path), common_quote_path(name));
		common_exit(128);
	}
	return (len + added);
}

static void	tree_diff_at(const uint8_t *old, const uint8_t *new, char *path,
		    size_t len, tree_diff_cb *cb, void *arg);

/* One side of a name, the other absent or of another kind */
static void
tree_diff_entry(const struct tree_entry *old, const struct tree_entry *new,
    char *path, size_t len, tree_diff_cb *cb, void *arg)
{
	size_t plen;

	plen = tree_path_push(path, len, old != NULL ? old->name : new->name);
	if (old != NULL && new != NULL && old->mode == TREE_MODE_DIR)
		tree_diff_at(old->sha, new->sha, path, plen, cb, arg);
	else if (old != NULL && old->mode == TREE_MODE_DIR)
		tree_diff_at(old->sha, NULL, path, plen, cb, arg);
	else if (new != NULL && new->mode == TREE_MODE_DIR)
		tree_diff_at(NULL, new->sha, path, plen, cb, arg);
	else
		cb(path, old, new, arg);
	path[len] = '\0';
}

/* Walk two trees, either NULL for none, under path */
static void
tree_diff_at(const uint8_t *old, const uint8_t *new, char *path, size_t len,
    tree_diff_cb *cb, void *arg)
{
	struct tree oldtree = { NULL, NULL, 0 }, newtree = { NULL, NULL, 0 };
	const struct tree_entry *oldent, *newent;
	size_t oldpos = 0, newpos = 0;
	int cmp;

	if (old != NULL && new != NULL && memcmp(old, new, HASH_BIN_SIZE) == 0)
		return;
	if (old != NULL)
		tree_read(old, &oldtree);
	if (new != NULL)
		tree_read(new, &newtree);
	while (oldpos < oldtree.n || newpos < newtree.n) {
		oldent = oldpos < oldtree.n ? &oldtree.entries[oldpos] : NULL;
		newent = newpos < newtree.n ? &newtree.entries[newpos] : NULL;
		cmp = oldent == NULL ? 1 : newent == NULL ? -1 :
		    tree_entry_cmp(oldent, newent);
		if (cmp < 0) {
			tree_diff_entry(oldent, NULL, path, len, cb, arg);
			oldpos++;
		} else if (cmp > 0) {
			tree_diff_entry(NULL, newent, path, len, cb, arg);
			newpos++;
		} else {
			/* The same name and kind */
			if (oldent->mode != newent->mode || memcmp(oldent->sha, newent->sha, HASH_BIN_SIZE) != 0)
				tree_diff_entry(oldent, newent, path, len, cb,
				    arg);
			oldpos++;
			newpos++;
		}
	}
	tree_free(&oldtree);
	tree_free(&newtree);
}

/* Call cb for each file, symlink or submodule that differs */
void
tree_diff(const uint8_t *old, const uint8_t *new, tree_diff_cb *cb, void *arg)
{
	char path[PATH_MAX];

	path[0] = '\0';
	tree_diff_at(old, new, path, 0, cb, arg);
}
