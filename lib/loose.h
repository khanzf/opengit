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


#ifndef LOOSE_H
#define LOOSE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "zlib-handler.h"

struct loosearg {
	int	 fd;
	uint8_t	 cmd;
	int	 step;
	long	 sent;

	int	 type;
	long	 size;

	char 	*sha;
	struct decompressed_object decompressed_object;
};

/* An object type's name in a loose object's header */
struct loose_type {
	const char	*name;
	int		 type;
};

int		 loose_get_headers(unsigned char *buf, int size, void *arg);
int 		 loose_content_handler(char *sha, inflated_handler inflated_handler, void *iarg);
void		 loose_find_prefix(const char *hex, size_t len,
		     void (*cb)(const unsigned char *, void *), void *arg);
bool		 loose_object_exists(const char *sha);
void		 loose_hash(int type, const void *data, size_t size,
		     uint8_t *sha);
void		 loose_write(int type, const void *data, size_t size,
		     uint8_t *sha);
unsigned char	*get_type_loose_cb(unsigned char *buf, int size, int __unused deflated_bytes, void *arg);

#endif
