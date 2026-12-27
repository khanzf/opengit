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


#ifndef WORKTREE_H
#define WORKTREE_H

#include <sys/stat.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum worktree_state {
	WORKTREE_MISSING,	/* Nothing is there */
	WORKTREE_PRESENT,	/* Something is, its stat filled in */
	WORKTREE_BLOCKED,	/* A leading part is not a real directory */
	WORKTREE_ERROR		/* Not looked at, errno says why: soft only */
};

typedef bool	worktree_tracked(const char *path, void *arg);

/* A file or symlink as worktree_read found it */
struct worktree_file {
	struct stat	 st;
	uint8_t		 sha[HASH_BIN_SIZE];	/* Its blob's hash */
	char		*data;		/* Its content, unless too large */
	size_t		 size;
};

/* Directories kept open this deep, those below are opened each time */
#define WORKTREE_KEEP_DEPTH	32

/*
 * The directories leading to the last path looked at: fd[0] is the root,
 * fd[i] the one the first len[i] bytes of prefix name. Each was opened by
 * worktree_open_dirs as a real directory, none through a symlink. A path
 * looked at closes those it does not lead through, so what is removed in
 * the work tree is never one of them.
 */
struct worktree_kept {
	char	root[PATH_MAX];
	char	prefix[PATH_MAX];
	size_t	len[WORKTREE_KEEP_DEPTH + 1];
	int	fd[WORKTREE_KEEP_DEPTH + 1];
	int	depth;			/* Deepest kept, -1 for none */
	int	lent;			/* Kept one a caller has, or -1 */
	bool	orphaned;		/* lent was let go while lent */
};

bool			 worktree_bare(void);
bool			 worktree_require(void);
const char		*worktree_root(void);
bool			 worktree_prefix(char *prefix, size_t size);
bool			 worktree_path_parse(const char *prefix, const char *arg,
			    char *out, size_t size);
bool			 worktree_name_valid(const char *name);
enum worktree_state	 worktree_lstat(const char *path, struct stat *st,
			    size_t *blocked);
enum worktree_state	 worktree_lstat_soft(const char *path, struct stat *st,
			    size_t *blocked);
bool			 worktree_lstat_try(const char *path, struct stat *st);
void			 worktree_forget(void);
enum worktree_state	 worktree_read(const char *path, size_t limit,
			    const uint8_t *indexsha, struct worktree_file *wf);
enum worktree_state	 worktree_read_raw(const char *path, size_t limit,
			    struct worktree_file *wf);
bool			 worktree_matches(const char *path, unsigned mode,
			    const uint8_t *sha, uint32_t indexsize,
			    bool filemode);
bool			 worktree_matches_try(const char *path, unsigned mode,
			    const uint8_t *sha, uint32_t indexsize,
			    bool filemode);
bool			 worktree_has_untracked(const char *path,
			    worktree_tracked *tracked, void *arg);
void			 worktree_remove(const char *path, unsigned mode);
void			 worktree_remove_done(void);
void			 worktree_write(const char *path, unsigned mode,
			    const uint8_t *sha, struct stat *written);
void			 worktree_checkout(const char *path, unsigned mode,
			    const uint8_t *sha, struct stat *written);

#endif
