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

#ifndef PROGRESS_H
#define PROGRESS_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

/* Draw from the first update, not after a second */
#define PROGRESS_NOW		0x01
/* Show the bytes so far and how fast they come, from progress_bytes */
#define PROGRESS_BYTES		0x02
/* Draw only the done line, as git does into a pipe */
#define PROGRESS_LAST		0x04

/* Throughput samples kept, so the speed is over the last few seconds */
#define PROGRESS_SAMPLES	8

/* The bytes read by a time, a sample for the rate */
struct progress_point {
	struct timespec	 when;
	uintmax_t	 bytes;
};

/* A meter on stderr such as "Updating files:  45% (16796/37324)" */
struct progress {
	const char	*title;
	int		 flags;
	uintmax_t	 total;
	uintmax_t	 count;
	struct timespec	 tick;		/* When to redraw if nothing else did */
	unsigned	 percent;	/* As last drawn */
	size_t		 drawn;		/* Length of the line last drawn */
	bool		 shown;
	/* Only with PROGRESS_BYTES */
	uintmax_t	 bytes;		/* So far */
	struct timespec	 started;
	struct timespec	 sample;	/* When to take the next sample */
	struct progress_point	 samples[PROGRESS_SAMPLES];
	unsigned	 nsamples;	/* Taken in all: the ring wraps */
	char		 rate[64];	/* ", 1.33 GiB | 5.60 MiB/s" or "" */
};

struct progress	*progress_new(const char *title, int flags);
void		 progress_start(struct progress *meter, uintmax_t total);
void		 progress_update(struct progress *meter, uintmax_t count);
void		 progress_bytes(struct progress *meter, uintmax_t bytes);
void		 progress_no_bytes(struct progress *meter);
void		 progress_done(struct progress *meter);
void		 progress_free(struct progress *meter);
bool		 progress_wanted(int asked, bool quiet);
void		 progress_lock(void);
void		 progress_unlock(void);

#endif
