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

#include <ctype.h>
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
commit_alloc(void *ptr, size_t count, size_t size)
{
	ptr = reallocarray(ptr, count, size);
	if (ptr == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	return (ptr);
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
commit_set_add(struct commit_set *set, const char *sha)
{
	bool added;

	commit_set_slot(set, sha, true, &added);
	return (added);
}

/* Whether sha is in the set */
bool
commit_set_has(const struct commit_set *set, const char *sha)
{
	return (commit_set_slot((struct commit_set *)set, sha, false,
	    NULL) != NULL);
}

void
commit_set_free(struct commit_set *set)
{
	free(set->slot);
	set->slot = NULL;
	set->n = set->cap = 0;
}

/* Whether a message line holds only whitespace */
static bool
commit_blank(const char *str)
{
	for (; *str != '\0'; str++)
		if (!isspace((unsigned char)*str))
			return (false);
	return (true);
}

/*
 * A commit's subject as git shows it: the first paragraph of its message,
 * its lines joined by spaces. The caller frees it.
 */
char *
commit_subject(const struct commitcontent *cc)
{
	char *subject, *grown;
	const char *line;
	size_t slen = 0, len;
	int i = 0;

	subject = strdup("");
	if (subject == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	while (i < cc->lines && commit_blank(cc->message[i]))
		i++;
	for (; i < cc->lines && !commit_blank(cc->message[i]); i++) {
		line = cc->message[i];
		len = strlen(line);
		while (len > 0 && isspace((unsigned char)line[len - 1]))
			len--;
		grown = realloc(subject, slen + len + 2);
		if (grown == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			exit(ENOMEM);
		}
		subject = grown;
		if (slen > 0)
			subject[slen++] = ' ';
		memcpy(subject + slen, line, len);
		slen += len;
		subject[slen] = '\0';
	}
	return (subject);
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
commit_queue_append(struct commit_queue *queue, const char *sha)
{
	struct commitcontent cc;
	struct commit_entry *entry;

	if (!commit_read(sha, &cc))
		return (false);
	if (queue->n == queue->cap) {
		queue->cap = queue->cap > 0 ? queue->cap * 2 : 64;
		queue->c = commit_alloc(queue->c, queue->cap,
		    sizeof(*queue->c));
	}
	entry = &queue->c[queue->n++];
	strlcpy(entry->sha, sha, sizeof(entry->sha));
	entry->when = cc.committer_time;
	entry->parent = cc.parent;
	entry->nparent = cc.numparent;
	cc.parent = NULL;
	cc.numparent = 0;
	free_commitcontent(&cc);
	return (true);
}

/* Queue the commit sha, once, with its date and parents */
void
commit_queue_push(struct commit_queue *queue, const char *sha)
{
	if (!common_sha_hex_valid(sha) || !commit_set_add(&queue->seen, sha))
		return;
	commit_queue_append(queue, sha);
}

/* Take the newest commit off the queue */
bool
commit_queue_pop(struct commit_queue *queue, struct commit_entry *out)
{
	size_t best = 0;

	if (queue->n == 0)
		return (false);
	for (size_t i = 1; i < queue->n; i++)
		if (queue->c[i].when > queue->c[best].when)
			best = i;
	*out = queue->c[best];
	queue->c[best] = queue->c[--queue->n];
	return (true);
}

void
commit_entry_free(struct commit_entry *entry)
{
	for (int i = 0; i < entry->nparent; i++)
		free(entry->parent[i]);
	free(entry->parent);
}

void
commit_queue_free(struct commit_queue *queue)
{
	for (size_t i = 0; i < queue->n; i++)
		commit_entry_free(&queue->c[i]);
	free(queue->c);
	commit_set_free(&queue->seen);
}

/* Mark sha as reached with flags, and queue it if that is news */
static void
commit_paint(struct commit_queue *queue, const char *sha, unsigned flags)
{
	struct commit_slot *slot;

	if (!common_sha_hex_valid(sha))
		return;
	slot = commit_set_slot(&queue->seen, sha, true, NULL);
	if ((slot->flags & flags) == flags)
		return;
	/* A missing commit stays unreached */
	if (commit_queue_append(queue, sha))
		slot->flags |= flags;
}

/* The flags sha was reached with */
static unsigned
commit_flags(struct commit_queue *queue, const char *sha)
{
	struct commit_slot *slot;

	slot = commit_set_slot(&queue->seen, sha, false, NULL);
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
	struct commit_queue queue = { 0 };
	struct commit_entry entry;
	unsigned flags;
	bool found, live;

	commit_paint(&queue, new, COMMIT_FROM_NEW);
	commit_paint(&queue, old, COMMIT_FROM_OLD);
	found = (commit_flags(&queue, old) & COMMIT_FROM_NEW) != 0;
	while (!found) {
		live = false;
		for (size_t i = 0; i < queue.n && !live; i++)
			live = commit_flags(&queue, queue.c[i].sha) !=
			    COMMIT_FROM_BOTH;
		if (!live || !commit_queue_pop(&queue, &entry))
			break;
		flags = commit_flags(&queue, entry.sha);
		for (int i = 0; i < entry.nparent; i++)
			commit_paint(&queue, entry.parent[i], flags);
		commit_entry_free(&entry);
		found = (commit_flags(&queue, old) & COMMIT_FROM_NEW) != 0;
	}
	commit_queue_free(&queue);
	return (found);
}

/*
 * Find the commits only one side reaches: left and right are lists of
 * commits. apart gets how many each side reaches alone, and the ones only
 * left reaches, newest first. Walk as commit_is_ancestor does, until every
 * queued commit is reachable from both. With left_only, only left's are
 * wanted: stop once every queued commit is reachable from right, and leave
 * apart->nright 0.
 */
void
commit_apart(const char *const *left, size_t nleft,
    const char *const *right, size_t nright, bool left_only,
    struct commit_apart *apart)
{
	struct commit_queue queue = { 0 };
	struct commit_set listed = { 0 };
	struct commit_entry entry;
	char (*order)[HASH_SIZE + 1] = NULL;
	size_t norder = 0, caporder = 0;
	unsigned flags;
	bool live;

	memset(apart, 0, sizeof(*apart));
	for (size_t i = 0; i < nright; i++)
		commit_paint(&queue, right[i], COMMIT_FROM_NEW);
	for (size_t i = 0; i < nleft; i++)
		commit_paint(&queue, left[i], COMMIT_FROM_OLD);
	for (;;) {
		live = false;
		for (size_t i = 0; i < queue.n && !live; i++) {
			flags = commit_flags(&queue, queue.c[i].sha);
			live = left_only ? (flags & COMMIT_FROM_NEW) == 0 :
			    flags != COMMIT_FROM_BOTH;
		}
		if (!live || !commit_queue_pop(&queue, &entry))
			break;
		/* Popped newest first, the order the list is shown in */
		if (norder == caporder) {
			caporder = caporder > 0 ? caporder * 2 : 64;
			order = commit_alloc(order, caporder, sizeof(*order));
		}
		strlcpy(order[norder++], entry.sha, sizeof(*order));
		flags = commit_flags(&queue, entry.sha);
		for (int i = 0; i < entry.nparent; i++)
			commit_paint(&queue, entry.parent[i], flags);
		commit_entry_free(&entry);
	}

	/* What a side reaches alone is only known once the walk is done */
	for (size_t i = 0; i < queue.seen.cap; i++) {
		if (queue.seen.slot[i].sha[0] == '\0')
			continue;
		if (queue.seen.slot[i].flags == COMMIT_FROM_OLD)
			apart->nleft++;
		else if (queue.seen.slot[i].flags == COMMIT_FROM_NEW &&
		    !left_only)
			apart->nright++;
	}
	for (size_t i = 0; i < norder; i++) {
		if (commit_flags(&queue, order[i]) != COMMIT_FROM_OLD ||
		    !commit_set_add(&listed, order[i]))
			continue;
		apart->left = commit_alloc(apart->left, apart->nlisted + 1,
		    sizeof(*apart->left));
		strlcpy(apart->left[apart->nlisted++], order[i],
		    sizeof(*apart->left));
	}
	free(order);
	commit_set_free(&listed);
	commit_queue_free(&queue);
}

void
commit_apart_free(struct commit_apart *apart)
{
	free(apart->left);
	memset(apart, 0, sizeof(*apart));
}
