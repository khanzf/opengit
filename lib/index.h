/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2018 Farhan Khan. All rights reserved.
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

#ifndef INDEX_H
#define INDEX_H

#include <sys/stat.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include "common.h"

/* Header source Documentation/technical/index-format.txt */

struct indexhdr {
	char			sig[4];		/* Cache type */
	uint32_t		version;	/* Version Number */
	uint32_t		entries;	/* Number of extensions */
};

struct dircentry {
	uint32_t		ctime_sec;
	uint32_t		ctime_nsec;
	uint32_t		mtime_sec;
	uint32_t		mtime_nsec;
	uint32_t		dev;
	uint32_t		ino;
	uint32_t		mode;
	uint32_t		uid;
	uint32_t		gid;
	uint32_t		size;
	uint8_t			sha[HASH_BIN_SIZE];
	uint16_t		flags;
#define DIRCENTRYSIZE		70
	char			name[1];
} __packed;

#define DIRC_EXT_FLAG		BIT(14)
#define DIRC_SKIP_WORKTREE	BIT(14)	/* In flags2 */
#define DIRC_INTENT_TO_ADD	BIT(13)	/* In flags2, from git add -N */

struct dircextentry {
	uint32_t		ctime_sec;
	uint32_t		ctime_nsec;
	uint32_t		mtime_sec;
	uint32_t		mtime_nsec;
	uint32_t		dev;
	uint32_t		ino;
	uint32_t		mode;
	uint32_t		uid;
	uint32_t		gid;
	uint32_t		size;
	uint8_t			sha[HASH_BIN_SIZE];
	uint16_t		flags;
	uint16_t		flags2;
#define DIRCEXTENTRYSIZE	72
	char			name[1];
} __packed;

struct dircleaf {
	bool			 isextended;
	uint32_t		 ctime_sec;
	uint32_t		 ctime_nsec;
	uint32_t		 mtime_sec;
	uint32_t		 mtime_nsec;
	uint32_t		 dev;
	uint32_t		 ino;
	uint32_t		 mode;
	uint32_t		 uid;
	uint32_t		 gid;
	uint32_t		 size;
	uint8_t			 sha[HASH_BIN_SIZE];
	uint16_t		 flags;
	uint16_t		 flags2; /* Only for the extended type */
	char			 name[PATH_MAX];
};

/* The entry count of a cached tree that must be built again */
#define INDEX_TREE_INVALID	(-1)

struct subtree {
	char			path[PATH_MAX];
	uint8_t			sha[HASH_BIN_SIZE];
	int			entries;
	int			sub_count;
};

struct treeleaf {
	int			ext_size;
	uint8_t			sha[HASH_BIN_SIZE];
	int			entry_count;		/* Or INDEX_TREE_INVALID */
	int			local_tree_count;
	int			total_tree_count;
	struct			subtree *subtree;
};

#define INDEX_VERSION_2		0x2

/* The smallest an entry can be on disk: 62 bytes, a name, NUL padding */
#define INDEX_ENTRY_MIN		64

/* An entry's merge stage, 0 unless it is unmerged */
#define INDEX_STAGE(d)		(((d)->flags >> 12) & 0x3)

struct indextree {
	int			 version;
	int			 entries;
	struct dircleaf		*dircleaf;
	struct treeleaf		*treeleaf;
};

/*
 * This is used to facilitate converting
 * a tree object to an indextree
 */
struct indexpath {
	struct indextree *indextree;
	char *fullpath;
	char *path;

	int current_position;
};

void		index_load(struct indextree *indextree);
int		index_lock(bool fatal);
void		index_unlock(int fd);
void		index_commit(struct indextree *indextree, int fd);
void		index_set_stat(struct dircleaf *leaf, const struct stat *st);
bool		index_stat_clean(const struct dircleaf *leaf,
		    const struct stat *st, const struct timespec *index_time);
bool		index_stat_match(const struct dircleaf *leaf,
		    const struct stat *st, bool filemode);
void		index_free(struct indextree *indextree);
struct dircleaf	*index_find(const struct indextree *indextree, const char *path);
struct dircleaf	*index_add(struct indextree *indextree, const char *path);
void		index_invalidate(struct indextree *indextree, const char *path);
void		index_remove_clashes(struct indextree *indextree,
		    const char *path);
bool		index_has_unmerged(const struct indextree *indextree);
void		index_parse(struct indextree *indextree, unsigned char *indexmap, off_t indexsize);
void		index_generate_indextree(char *mode, uint8_t type, char *sha, char *filename, void *arg);
void		index_generate_treedata(char *mode, uint8_t type, char *sha, char *filename, void *arg);

#endif
