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
 * Walk commit history: sets of object IDs, a queue of commits taken newest
 * first, and whether one commit is an ancestor of another.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "common.h"
#include "ref.h"
#include "commit.h"

/* Where a commit was reached from, in commit_is_ancestor */
#define COMMIT_FROM_NEW		0x1
#define COMMIT_FROM_OLD		0x2
#define COMMIT_FROM_BOTH	(COMMIT_FROM_NEW | COMMIT_FROM_OLD)

/* Resize an array, or exit */
void *
commit_alloc(void *p, size_t n, size_t size)
{
	p = reallocarray(p, n, size);
	if (p == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	return (p);
}

static size_t
commit_set_hash(const char *sha, size_t cap)
{
	return (strtoul((char [9]){ sha[0], sha[1], sha[2], sha[3], sha[4],
	    sha[5], sha[6], sha[7], '\0' }, NULL, 16) % cap);
}

/* Find sha's slot, adding it if add is set. Return NULL if it is not there */
static struct commit_slot *
commit_set_slot(struct commit_set *s, const char *sha, bool add, bool *added)
{
	struct commit_slot *old;
	size_t i, oldcap;

	if (added != NULL)
		*added = false;
	if (add && (s->n + 1) * 2 > s->cap) {
		old = s->slot;
		oldcap = s->cap;
		s->cap = s->cap > 0 ? s->cap * 2 : 1024;
		s->slot = calloc(s->cap, sizeof(*s->slot));
		if (s->slot == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			exit(ENOMEM);
		}
		s->n = 0;
		for (i = 0; i < oldcap; i++)
			if (old[i].sha[0] != '\0')
				*commit_set_slot(s, old[i].sha, true, NULL) =
				    old[i];
		free(old);
	}
	if (s->cap == 0)
		return (NULL);
	for (i = commit_set_hash(sha, s->cap); s->slot[i].sha[0] != '\0';
	    i = (i + 1) % s->cap)
		if (strcmp(s->slot[i].sha, sha) == 0)
			return (&s->slot[i]);
	if (!add)
		return (NULL);
	strlcpy(s->slot[i].sha, sha, sizeof(s->slot[i].sha));
	s->slot[i].flags = 0;
	s->n++;
	if (added != NULL)
		*added = true;
	return (&s->slot[i]);
}

/* Add sha to the set. Return false if it was already there */
bool
commit_set_add(struct commit_set *s, const char *sha)
{
	bool added;

	commit_set_slot(s, sha, true, &added);
	return (added);
}

/* Whether sha is in the set */
bool
commit_set_has(const struct commit_set *s, const char *sha)
{
	return (commit_set_slot((struct commit_set *)s, sha, false,
	    NULL) != NULL);
}

void
commit_set_free(struct commit_set *s)
{
	free(s->slot);
	s->slot = NULL;
	s->n = s->cap = 0;
}

/* Read the commit sha. Return false if it is missing or not a commit */
bool
commit_read(const char *sha, struct commitcontent *cc)
{
	size_t size;
	char *content;

	if (!ref_object_exists(sha) || ref_object_type(sha) != OBJ_COMMIT)
		return (false);
	content = ref_object_content(sha, &size);
	parse_commitcontent(cc, content, size);
	free(content);
	return (true);
}

/* A tag's "object" line, if the object is a tag */
bool
commit_peel_tag(const char *sha, char *target)
{
	size_t size;
	char *content;
	bool ok;

	if (!ref_object_exists(sha) || ref_object_type(sha) != OBJ_TAG)
		return (false);
	content = ref_object_content(sha, &size);
	ok = size > 7 + HASH_SIZE && strncmp(content, "object ", 7) == 0 &&
	    content[7 + HASH_SIZE] == '\n';
	if (ok) {
		memcpy(target, content + 7, HASH_SIZE);
		target[HASH_SIZE] = '\0';
		ok = common_sha_hex_valid(target);
	}
	free(content);
	return (ok);
}

/* Read the commit sha with its date and parents, and queue it */
static bool
commit_queue_append(struct commit_queue *q, const char *sha)
{
	struct commitcontent cc;
	struct commit_entry *c;

	if (!commit_read(sha, &cc))
		return (false);
	if (q->n == q->cap) {
		q->cap = q->cap > 0 ? q->cap * 2 : 64;
		q->c = commit_alloc(q->c, q->cap, sizeof(*q->c));
	}
	c = &q->c[q->n++];
	strlcpy(c->sha, sha, sizeof(c->sha));
	c->when = cc.committer_time;
	c->parent = cc.parent;
	c->nparent = cc.numparent;
	cc.parent = NULL;
	cc.numparent = 0;
	free_commitcontent(&cc);
	return (true);
}

/* Queue the commit sha, once, with its date and parents */
void
commit_queue_push(struct commit_queue *q, const char *sha)
{
	if (!common_sha_hex_valid(sha) || !commit_set_add(&q->seen, sha))
		return;
	commit_queue_append(q, sha);
}

/* Take the newest commit off the queue */
bool
commit_queue_pop(struct commit_queue *q, struct commit_entry *out)
{
	size_t best = 0;

	if (q->n == 0)
		return (false);
	for (size_t i = 1; i < q->n; i++)
		if (q->c[i].when > q->c[best].when)
			best = i;
	*out = q->c[best];
	q->c[best] = q->c[--q->n];
	return (true);
}

void
commit_entry_free(struct commit_entry *c)
{
	for (int i = 0; i < c->nparent; i++)
		free(c->parent[i]);
	free(c->parent);
}

void
commit_queue_free(struct commit_queue *q)
{
	for (size_t i = 0; i < q->n; i++)
		commit_entry_free(&q->c[i]);
	free(q->c);
	commit_set_free(&q->seen);
}

/* Mark sha as reached with flags, and queue it if that is news */
static void
commit_paint(struct commit_queue *q, const char *sha, unsigned flags)
{
	struct commit_slot *slot;

	if (!common_sha_hex_valid(sha))
		return;
	slot = commit_set_slot(&q->seen, sha, true, NULL);
	if ((slot->flags & flags) == flags)
		return;
	/* A missing commit stays unreached */
	if (commit_queue_append(q, sha))
		slot->flags |= flags;
}

/* The flags sha was reached with */
static unsigned
commit_flags(struct commit_queue *q, const char *sha)
{
	struct commit_slot *slot;

	slot = commit_set_slot(&q->seen, sha, false, NULL);
	return (slot != NULL ? slot->flags : 0);
}

/*
 * Whether the commit old is new or one of its ancestors
 * Walk back from both and stop once every queued commit is reachable from
 * both, since old cannot be behind a commit that old reaches
 */
bool
commit_is_ancestor(const char *old, const char *new)
{
	struct commit_queue q = { 0 };
	struct commit_entry c;
	unsigned flags;
	bool found, live;

	commit_paint(&q, new, COMMIT_FROM_NEW);
	commit_paint(&q, old, COMMIT_FROM_OLD);
	found = (commit_flags(&q, old) & COMMIT_FROM_NEW) != 0;
	while (!found) {
		live = false;
		for (size_t i = 0; i < q.n && !live; i++)
			live = commit_flags(&q, q.c[i].sha) !=
			    COMMIT_FROM_BOTH;
		if (!live || !commit_queue_pop(&q, &c))
			break;
		flags = commit_flags(&q, c.sha);
		for (int i = 0; i < c.nparent; i++)
			commit_paint(&q, c.parent[i], flags);
		commit_entry_free(&c);
		found = (commit_flags(&q, old) & COMMIT_FROM_NEW) != 0;
	}
	commit_queue_free(&q);
	return (found);
}
