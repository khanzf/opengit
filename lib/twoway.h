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

#ifndef TWOWAY_H
#define TWOWAY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "common.h"
#include "index.h"
#include "progress.h"

/* Paths a move would harm, for one of git's messages */
struct twoway_list {
	char	**path;
	size_t	  n;
	size_t	  cap;
};

/* What the move does to a path */
enum twoway_action {
	TWOWAY_KEEP,			/* Leave it, the index has its own */
	TWOWAY_REMOVE,
	TWOWAY_WRITE
};

/* A path that differs between the two trees */
struct twoway_change {
	char			*path;
	bool			 has_old;
	bool			 has_new;
	unsigned		 oldmode;
	unsigned		 newmode;
	uint8_t			 oldsha[HASH_BIN_SIZE];
	uint8_t			 newsha[HASH_BIN_SIZE];
	enum twoway_action	 action;
};

/* How the caller names what it does, for git's messages */
struct twoway_words {
	const char	*command;	/* "merge" or "checkout" */
	const char	*action;	/* "merge" or "switch branches" */
};

/* What is checked before the work tree is touched */
struct twoway {
	struct indextree	 index;
	struct twoway_change	*change;
	size_t			 nchange;
	size_t			 capchange;
	bool			 filemode;
	struct timespec		 index_time;	/* When the index was written */
	bool			 index_time_known;
	bool			 sparse;	/* Changes a sparse path */
	size_t			 unseen;	/* Paths not looked at */
	struct twoway_list	 overwrite;	/* Staged changes */
	struct twoway_list	 dirty;		/* Changes in the work tree */
	struct twoway_list	 dirs;		/* Directories with untracked */
	struct twoway_list	 untracked;	/* Untracked files in the way */
	struct twoway_list	 removed;	/* Untracked files to delete */
};

unsigned	twoway_index_mode(const struct dircleaf *leaf);
void		twoway_commit_tree(const char *sha, uint8_t *tree);
void		twoway_workers_check(void);
bool		twoway_check(struct twoway *tw, const char *head,
		    const char *sha, const struct twoway_words *words);
void		twoway_apply(struct twoway *tw, struct progress *meter);
void		twoway_free(struct twoway *tw);

#endif
