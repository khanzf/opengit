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


#ifndef COMMIT_H
#define COMMIT_H

#include <stdbool.h>
#include <stddef.h>
#include <time.h>
#include "common.h"

/* An object ID and its flags, one slot of a commit_set */
struct commit_slot {
	char		 sha[HASH_SIZE + 1];
	unsigned	 flags;
};

/* A set of object IDs with flags, open addressing */
struct commit_set {
	struct commit_slot	*slot;
	size_t		 n;
	size_t		 cap;
};

/* A commit waiting to be walked */
struct commit_entry {
	char		  sha[HASH_SIZE + 1];
	time_t		  when;
	char		**parent;
	int		  nparent;
};

/* Commits waiting to be walked, newest taken first */
struct commit_queue {
	struct commit_entry	*c;
	size_t			 n;
	size_t			 cap;
	struct commit_set	 seen;
};

/* Commits only one side reaches, from commit_apart */
struct commit_apart {
	char	(*left)[HASH_SIZE + 1];	/* Left's alone, newest first */
	size_t	  nlisted;
	size_t	  nleft;		/* How many left reaches alone */
	size_t	  nright;		/* How many right reaches alone */
};

void	*commit_alloc(void *ptr, size_t count, size_t size);
bool	 commit_set_add(struct commit_set *set, const char *sha);
bool	 commit_set_has(const struct commit_set *set, const char *sha);
void	 commit_set_free(struct commit_set *set);
bool	 commit_read(const char *sha, struct commitcontent *cc);
char	*commit_subject(const struct commitcontent *cc);
bool	 commit_peel_tag(const char *sha, char *target);
void	 commit_queue_push(struct commit_queue *queue, const char *sha);
bool	 commit_queue_pop(struct commit_queue *queue,
	    struct commit_entry *out);
void	 commit_entry_free(struct commit_entry *entry);
void	 commit_queue_free(struct commit_queue *queue);
bool	 commit_is_ancestor(const char *old, const char *new);
void	 commit_apart(const char *const *left, size_t nleft,
	    const char *const *right, size_t nright, bool left_only,
	    struct commit_apart *apart);
void	 commit_apart_free(struct commit_apart *apart);

#endif
