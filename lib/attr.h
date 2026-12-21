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

#ifndef ATTR_H
#define ATTR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* What git does with a file's line endings, from its attributes */
enum attr_eol {
	ATTR_EOL_NONE,		/* Stored and written as it is */
	ATTR_EOL_INPUT,		/* Text: CRLF is stored as LF */
	ATTR_EOL_CRLF,		/* Text: stored with LF, written with CRLF */
	ATTR_EOL_AUTO_INPUT,	/* As INPUT, unless it looks binary */
	ATTR_EOL_AUTO_CRLF	/* As CRLF, unless it looks binary */
};

/* What a file's content holds, to decide whether to convert it */
struct attr_stats {
	size_t		nul;
	size_t		lonecr;
	size_t		lonelf;
	size_t		crlf;
	size_t		printable;
	size_t		nonprintable;
	bool		held_cr;	/* The last chunk ended in CR */
	unsigned char	last;
	bool		any;
};

enum attr_eol	attr_eol(const char *path);
void		attr_reset(void);
void		attr_stats_add(struct attr_stats *stats, const char *buf,
		    size_t len);
void		attr_stats_end(struct attr_stats *stats);
bool		attr_clean_converts(enum attr_eol eol,
		    const struct attr_stats *stats, const uint8_t *indexsha);
size_t		attr_clean(char *buf, size_t len, bool *held_cr);
void		attr_warn(enum attr_eol eol, const struct attr_stats *stats,
		    const uint8_t *indexsha, const char *path);
bool		attr_smudge_converts(enum attr_eol eol,
		    const struct attr_stats *stats);
char		*attr_smudge(const char *buf, size_t len, size_t *outlen);

#endif
