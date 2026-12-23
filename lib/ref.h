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

#ifndef REF_H
#define REF_H

#include <stdbool.h>
#include <stddef.h>

/* What goes before and after a short name to make a full ref */
struct ref_rule {
	const char	*pre;
	const char	*post;
};

typedef void (*ref_foreach_cb)(const char *name, const char *sha, void *arg);

bool	 ref_object_exists(const char *sha);
int	 ref_object_type(const char *hex);
char	*ref_object_content(const char *hex, size_t *size);
bool	 ref_resolve(const char *name, char *sha);
bool	 ref_read(const char *name, char *sha);
bool	 ref_read_symref(const char *name, char *target, size_t size);
bool	 ref_write(const char *name, const char *sha);
bool	 ref_write_symref(const char *name, const char *target);
void	 ref_foreach(ref_foreach_cb cb, void *arg);
int	 ref_abbrev(const char *sha);

#endif
