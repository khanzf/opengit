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
	exit(128);
}

/* Compare entries as git sorts them, a tree's name as if it ended in '/' */
static int
tree_entry_cmp(const struct tree_entry *a, const struct tree_entry *b)
{
	const unsigned char *x = (const unsigned char *)a->name;
	const unsigned char *y = (const unsigned char *)b->name;
	unsigned cx, cy;

	while (*x != '\0' && *x == *y) {
		x++;
		y++;
	}
	cx = *x != '\0' ? *x : a->mode == TREE_MODE_DIR ? '/' : 0;
	cy = *y != '\0' ? *y : b->mode == TREE_MODE_DIR ? '/' : 0;
	return ((int)cx - (int)cy);
}

static int
tree_entry_bsearch_cmp(const void *a, const void *b)
{
	return (tree_entry_cmp(a, b));
}

/* The mode as git checks it out: a regular file is 644 or 755 */
static bool
tree_mode(const char *s, size_t len, unsigned *mode)
{
	unsigned m = 0;

	if (len == 0 || len > 6)
		return (false);
	for (size_t i = 0; i < len; i++) {
		if (s[i] < '0' || s[i] > '7')
			return (false);
		m = m * 8 + (s[i] - '0');
	}
	if ((m & 0170000) == 0100000 && (m & ~0170777) == 0)
		*mode = (m & 0100) ? TREE_MODE_EXEC : TREE_MODE_FILE;
	else if (m == TREE_MODE_DIR || m == TREE_MODE_LINK ||
	    m == TREE_MODE_GITLINK)
		*mode = m;
	else
		return (false);
	return (true);
}

/* Read the tree sha, or exit if it is missing or not a sound tree */
void
tree_read(const uint8_t *sha, struct tree *t)
{
	char hex[HASH_SIZE + 1];
	const char *p, *end, *sp, *nul;
	struct tree_entry *e;
	size_t size, cap = 0;

	sha_bin_to_str((uint8_t *)sha, hex);
	hex[HASH_SIZE] = '\0';
	if (!ref_object_exists(hex) || ref_object_type(hex) != OBJ_TREE) {
		fprintf(stderr, "fatal: unable to read tree %s\n", hex);
		exit(128);
	}
	t->content = ref_object_content(hex, &size);
	t->entries = NULL;
	t->n = 0;

	/* Each entry is "<mode> <name>\0<20-byte sha>" */
	p = t->content;
	end = p + size;
	while (p < end) {
		if (t->n == cap) {
			cap = cap > 0 ? cap * 2 : 32;
			t->entries = reallocarray(t->entries, cap,
			    sizeof(*t->entries));
			if (t->entries == NULL) {
				fprintf(stderr, "Unable to allocate memory\n");
				exit(ENOMEM);
			}
		}
		e = &t->entries[t->n];
		sp = memchr(p, ' ', end - p);
		if (sp == NULL || !tree_mode(p, sp - p, &e->mode))
			tree_corrupt(sha);
		e->name = sp + 1;
		nul = memchr(e->name, '\0', end - e->name);
		if (nul == NULL || end - (nul + 1) < HASH_BIN_SIZE ||
		    !tree_name_valid(e->name))
			tree_corrupt(sha);
		memcpy(e->sha, nul + 1, HASH_BIN_SIZE);
		p = nul + 1 + HASH_BIN_SIZE;
		/* Sorted, each name once, or the walk would go wrong */
		if (t->n > 0 && tree_entry_cmp(&t->entries[t->n - 1], e) >= 0)
			tree_corrupt(sha);
		t->n++;
	}

	/* A name may not be both a directory and something else */
	for (size_t i = 0; i < t->n; i++) {
		struct tree_entry key;

		if (t->entries[i].mode != TREE_MODE_DIR)
			continue;
		key = t->entries[i];
		key.mode = TREE_MODE_FILE;
		if (bsearch(&key, t->entries, t->n, sizeof(*t->entries),
		    tree_entry_bsearch_cmp) != NULL)
			tree_corrupt(sha);
	}
}

void
tree_free(struct tree *t)
{
	free(t->content);
	free(t->entries);
	t->content = NULL;
	t->entries = NULL;
	t->n = 0;
}

/* Append name to the path at len. Return the new length */
static size_t
tree_path_push(char *path, size_t len, const char *name)
{
	int n;

	n = snprintf(path + len, PATH_MAX - len, "%s%s", len > 0 ? "/" : "",
	    name);
	if (n < 0 || (size_t)n >= PATH_MAX - len) {
		path[len] = '\0';
		fprintf(stderr, "fatal: path too long: %s/%s\n",
		    common_quote_path(path), common_quote_path(name));
		exit(128);
	}
	return (len + n);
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
	struct tree a = { NULL, NULL, 0 }, b = { NULL, NULL, 0 };
	const struct tree_entry *x, *y;
	size_t i = 0, j = 0;
	int c;

	if (old != NULL && new != NULL && memcmp(old, new, HASH_BIN_SIZE) == 0)
		return;
	if (old != NULL)
		tree_read(old, &a);
	if (new != NULL)
		tree_read(new, &b);
	while (i < a.n || j < b.n) {
		x = i < a.n ? &a.entries[i] : NULL;
		y = j < b.n ? &b.entries[j] : NULL;
		c = x == NULL ? 1 : y == NULL ? -1 : tree_entry_cmp(x, y);
		if (c < 0) {
			tree_diff_entry(x, NULL, path, len, cb, arg);
			i++;
		} else if (c > 0) {
			tree_diff_entry(NULL, y, path, len, cb, arg);
			j++;
		} else {
			/* The same name and kind */
			if (x->mode != y->mode || memcmp(x->sha, y->sha, HASH_BIN_SIZE) != 0)
				tree_diff_entry(x, y, path, len, cb, arg);
			i++;
			j++;
		}
	}
	tree_free(&a);
	tree_free(&b);
}

/* Call cb for each file, symlink or submodule that differs */
void
tree_diff(const uint8_t *old, const uint8_t *new, tree_diff_cb *cb, void *arg)
{
	char path[PATH_MAX];

	path[0] = '\0';
	tree_diff_at(old, new, path, 0, cb, arg);
}
