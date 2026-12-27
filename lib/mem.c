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
 * Allocate memory, or as git does, print why and exit when there is none.
 * Callers need not check for NULL
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common.h"
#include "mem.h"

/* Print git's error for a failed allocation by call and exit */
_Noreturn void
mem_nomem(const char *call)
{
	fprintf(stderr, "fatal: Out of memory, %s failed\n", call);
	common_exit(128);
}

/* malloc(3) that exits when out of memory */
void *
mem_malloc(size_t size)
{
	void *ptr;

	ptr = malloc(size);
	if (ptr == NULL)
		mem_nomem("malloc");
	return (ptr);
}

/* calloc(3) that exits when out of memory */
void *
mem_calloc(size_t nmemb, size_t size)
{
	void *ptr;

	ptr = calloc(nmemb, size);
	if (ptr == NULL)
		mem_nomem("calloc");
	return (ptr);
}

/* realloc(3) that exits when out of memory */
void *
mem_realloc(void *ptr, size_t size)
{
	void *grown;

	grown = realloc(ptr, size);
	if (grown == NULL)
		mem_nomem("realloc");
	return (grown);
}

/* reallocarray(3) that exits when out of memory or on overflow */
void *
mem_reallocarray(void *ptr, size_t nmemb, size_t size)
{
	void *grown;

	grown = reallocarray(ptr, nmemb, size);
	if (grown == NULL)
		mem_nomem("realloc");
	return (grown);
}

/* strdup(3) that exits when out of memory */
char *
mem_strdup(const char *str)
{
	char *copy;

	copy = strdup(str);
	if (copy == NULL)
		mem_nomem("strdup");
	return (copy);
}

/* strndup(3) that exits when out of memory */
char *
mem_strndup(const char *str, size_t len)
{
	char *copy;

	copy = strndup(str, len);
	if (copy == NULL)
		mem_nomem("strndup");
	return (copy);
}

/* asprintf(3) that exits when out of memory */
int
mem_asprintf(char **ret, const char *fmt, ...)
{
	va_list ap;
	int len;

	va_start(ap, fmt);
	len = vasprintf(ret, fmt, ap);
	va_end(ap);
	if (len == -1)
		mem_nomem("asprintf");
	return (len);
}
