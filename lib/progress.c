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
 * A progress meter on stderr, drawn as git draws its own: nothing for the
 * first second, then a redraw whenever the percentage changes and once a
 * second besides, each over the last with "\r", and ", done." at the end.
 * Every function takes NULL, for a command that shows no meter.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "progress.h"

/* A meter with title, such as "Updating files", not started yet */
struct progress *
progress_new(const char *title)
{
	struct progress *meter;

	meter = calloc(1, sizeof(*meter));
	if (meter == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	meter->title = title;
	return (meter);
}

/* Whether the time now has reached when */
static bool
progress_reached(const struct timespec *now, const struct timespec *when)
{
	return (now->tv_sec > when->tv_sec || (now->tv_sec == when->tv_sec &&
	    now->tv_nsec >= when->tv_nsec));
}

static void
progress_draw(struct progress *meter, const char *end)
{
	fprintf(stderr, "%s: %3u%% (%ju/%ju)%s", meter->title, meter->percent,
	    meter->count, meter->total, end);
	meter->shown = true;
}

/* Start counting to total, the clock with it */
void
progress_start(struct progress *meter, uintmax_t total)
{
	if (meter == NULL)
		return;
	meter->total = total;
	meter->count = 0;
	meter->percent = 0;
	meter->shown = false;
	clock_gettime(CLOCK_MONOTONIC, &meter->tick);
	meter->tick.tv_sec++;
}

/* count of total are done: redraw if it is time to */
void
progress_update(struct progress *meter, uintmax_t count)
{
	struct timespec now;
	unsigned percent;

	if (meter == NULL || meter->total == 0)
		return;
	meter->count = count;
	percent = count >= meter->total ? 100 :
	    (unsigned)(count * 100 / meter->total);
	clock_gettime(CLOCK_MONOTONIC, &now);
	if (progress_reached(&now, &meter->tick)) {
		/* The next timed redraw is a second on from the last */
		while (progress_reached(&now, &meter->tick))
			meter->tick.tv_sec++;
	} else if (!meter->shown || percent == meter->percent)
		return;
	meter->percent = percent;
	progress_draw(meter, "\r");
}

/* End the meter with ", done." if it was ever drawn */
void
progress_done(struct progress *meter)
{
	if (meter == NULL || !meter->shown)
		return;
	progress_draw(meter, ", done.\n");
	meter->shown = false;
}

void
progress_free(struct progress *meter)
{
	free(meter);
}
