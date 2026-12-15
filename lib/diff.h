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


#ifndef DIFF_H
#define DIFF_H

#include <stdbool.h>
#include <stddef.h>

/* One side of a diff: its lines, and which of them changed */
struct diff_side {
	const char	*data;
	long		 nlines;	/* Lines */
	long		*off;		/* Where each line starts in data */
	long		*len;		/* Line lengths, newline included */
	long		*cls;		/* Equal lines share a class */
	bool		*changed;	/* Added or removed lines */
	bool		*chgbase;	/* What changed points into */
	long		 dstart;	/* Lines outside are the same on both */
	long		 dend;		/* sides, cut before the search */
	long		*rindex;	/* The lines the search looks at */
	long		*rcls;
	long		 nreff;
};

struct diff_result {
	struct diff_side	old;	/* The old text */
	struct diff_side	new;	/* The new text */
};

/* Lines shown together, changes with the context around them */
struct diff_hunk {
	long		 old_start;	/* First line, counted from 0 */
	long		 old_count;
	long		 new_start;
	long		 new_count;
	const char	*func;		/* Line to show after @@, or NULL */
	size_t		 funclen;
};

/* Bytes of a line git shows after @@ at most */
#define DIFF_FUNC_MAX		80
/* Bytes searched for a NUL to call a text binary */
#define DIFF_BINARY_CHECK	8000

void	diff_texts(struct diff_result *res, const char *oldtext, size_t oldlen,
	    const char *newtext, size_t newlen);
void	diff_free(struct diff_result *res);
size_t	diff_hunks(const struct diff_result *res, long context,
	    struct diff_hunk **hunks);
bool	diff_line(const struct diff_side *side, long line, const char **text,
	    size_t *len);
bool	diff_is_binary(const char *data, size_t size);

#endif
