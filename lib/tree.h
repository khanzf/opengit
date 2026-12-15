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


#ifndef TREE_H
#define TREE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TREE_MODE_DIR		0040000
#define TREE_MODE_FILE		0100644
#define TREE_MODE_EXEC		0100755
#define TREE_MODE_LINK		0120000
#define TREE_MODE_GITLINK	0160000

/* One entry of a tree, its name pointing into the tree's content */
struct tree_entry {
	const char	*name;
	unsigned	 mode;
	uint8_t		 sha[HASH_BIN_SIZE];
};

struct tree {
	char			*content;
	struct tree_entry	*entries;
	size_t			 n;
};

/* An entry that differs, old or new NULL where the path is absent */
typedef void	tree_diff_cb(const char *path, const struct tree_entry *old,
		    const struct tree_entry *new, void *arg);

bool	tree_name_valid(const char *name);
void	tree_read(const uint8_t *sha, struct tree *tree);
void	tree_free(struct tree *tree);
void	tree_diff(const uint8_t *old, const uint8_t *new, tree_diff_cb *cb,
	    void *arg);

#endif
