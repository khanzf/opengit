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
 * first second unless PROGRESS_NOW, then a redraw whenever the percentage
 * changes and once a second besides, each over the last with "\r", and
 * ", done." at the end. With PROGRESS_BYTES it also shows the bytes so far
 * and their speed, redrawn as each sample of it is taken.
 * Every function takes NULL, for a command that shows no meter.
 */

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "progress.h"

/* How often a meter with PROGRESS_BYTES samples its speed */
#define PROGRESS_SAMPLE_NSEC	500000000L

/* Held while writing to stderr, so threads do not cut into a line */
static pthread_mutex_t progress_stderr = PTHREAD_MUTEX_INITIALIZER;

void
progress_lock(void)
{
	pthread_mutex_lock(&progress_stderr);
}

void
progress_unlock(void)
{
	pthread_mutex_unlock(&progress_stderr);
}

/*
 * Whether a command shows meters: asked is 1 for --progress, 0 for
 * --no-progress, -1 for neither. Then only on a terminal, without -q.
 */
bool
progress_wanted(int asked, bool quiet)
{
	if (asked != -1)
		return (asked == 1);
	return (!quiet && isatty(STDERR_FILENO));
}

/* A meter with title, such as "Updating files", not started yet */
struct progress *
progress_new(const char *title, int flags)
{
	struct progress *meter;

	meter = calloc(1, sizeof(*meter));
	if (meter == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	meter->title = title;
	meter->flags = flags;
	return (meter);
}

/* Whether the time now has reached when */
static bool
progress_reached(const struct timespec *now, const struct timespec *when)
{
	return (now->tv_sec > when->tv_sec || (now->tv_sec == when->tv_sec &&
	    now->tv_nsec >= when->tv_nsec));
}

/* Time from then to now in 1024ths of a second, as git's speeds show */
static uintmax_t
progress_ticks(const struct timespec *then, const struct timespec *now)
{
	intmax_t nsec, ticks;

	nsec = ((intmax_t)(now->tv_sec - then->tv_sec) * 1000000000) +
	    (now->tv_nsec - then->tv_nsec);
	ticks = (nsec * 1024) / 1000000000;
	return (ticks > 0 ? (uintmax_t)ticks : 1);
}

/* Add PROGRESS_SAMPLE_NSEC to when */
static void
progress_add_sample(struct timespec *when)
{
	when->tv_nsec += PROGRESS_SAMPLE_NSEC;
	if (when->tv_nsec >= 1000000000L) {
		when->tv_nsec -= 1000000000L;
		when->tv_sec++;
	}
}

/* Print bytes as "512 bytes" or "1.33 GiB", with per after the unit */
static void
progress_size(char *buf, size_t len, uintmax_t bytes, const char *per)
{
	static const char *units[] = { "KiB", "MiB", "GiB", "TiB" };
	uintmax_t unit = 1024, hundredths;
	size_t i = 0;

	if (bytes < 1024) {
		snprintf(buf, len, "%ju %s%s", bytes,
		    bytes == 1 ? "byte" : "bytes", per);
		return;
	}
	while (i + 1 < sizeof(units) / sizeof(units[0]) &&
	    bytes >= unit * 1024) {
		unit *= 1024;
		i++;
	}
	/* Rounded to two places */
	hundredths = ((bytes / unit) * 100) +
	    ((((bytes % unit) * 100) + (unit / 2)) / unit);
	snprintf(buf, len, "%ju.%02ju %s%s", hundredths / 100,
	    hundredths % 100, units[i], per);
}

/* Set the text after the count: the bytes so far, then rate a second */
static void
progress_set_rate(struct progress *meter, uintmax_t rate)
{
	char size[32], speed[32];

	progress_size(size, sizeof(size), meter->bytes, "");
	progress_size(speed, sizeof(speed), rate, "/s");
	snprintf(meter->rate, sizeof(meter->rate), ", %s | %s", size, speed);
}

/*
 * Inspired by GNU git, display_throughput() in progress.c:
 * https://github.com/git/git/blob/master/progress.c
 *
 * The speed is over the samples kept, the last few seconds, so it follows
 * a change in speed without jumping at every sample.
 */
static void
progress_sample(struct progress *meter, const struct timespec *now)
{
	unsigned slot = meter->nsamples % PROGRESS_SAMPLES;
	unsigned oldest = meter->nsamples < PROGRESS_SAMPLES ? 0 : slot;
	uintmax_t moved;

	moved = meter->bytes - meter->samples[oldest].bytes;
	progress_set_rate(meter, (moved * 1024) /
	    progress_ticks(&meter->samples[oldest].when, now));
	meter->samples[slot].when = *now;
	meter->samples[slot].bytes = meter->bytes;
	meter->nsamples++;
	while (progress_reached(now, &meter->sample))
		progress_add_sample(&meter->sample);
}

/* Draw the meter with end after it, in one write */
static void
progress_draw(struct progress *meter, const char *end)
{
	char line[512];
	int len, endlen;
	ssize_t nwritten;

	len = snprintf(line, sizeof(line), "%s: %3u%% (%ju/%ju)%s",
	    meter->title, meter->percent, meter->count, meter->total,
	    meter->rate);
	if (len < 0)
		return;
	if ((size_t)len >= sizeof(line))
		len = sizeof(line) - 1;
	/* Blank what is left of a longer line drawn before */
	for (endlen = len; (size_t)endlen < meter->drawn &&
	    (size_t)endlen < sizeof(line) - 1; endlen++)
		line[endlen] = ' ';
	meter->drawn = len;
	len = endlen + snprintf(line + endlen, sizeof(line) - endlen, "%s",
	    end);
	if ((size_t)len >= sizeof(line))
		len = sizeof(line) - 1;

	progress_lock();
	for (int off = 0; off < len; off += nwritten) {
		nwritten = write(STDERR_FILENO, line + off, len - off);
		if (nwritten == -1 && errno == EINTR) {
			nwritten = 0;
			continue;
		}
		if (nwritten <= 0)
			break;
	}
	progress_unlock();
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
	meter->drawn = 0;
	meter->shown = false;
	meter->bytes = 0;
	meter->nsamples = 1;
	meter->rate[0] = '\0';
	clock_gettime(CLOCK_MONOTONIC, &meter->tick);
	meter->started = meter->tick;
	meter->samples[0].when = meter->tick;
	meter->samples[0].bytes = 0;
	meter->sample = meter->tick;
	progress_add_sample(&meter->sample);
	if (!(meter->flags & PROGRESS_NOW))
		meter->tick.tv_sec++;
}

/* The bytes so far, shown at the next redraw */
void
progress_bytes(struct progress *meter, uintmax_t bytes)
{
	if (meter != NULL)
		meter->bytes = bytes;
}

/* Show no bytes at the end, unless some were already shown */
void
progress_no_bytes(struct progress *meter)
{
	if (meter != NULL && meter->rate[0] == '\0')
		meter->flags &= ~PROGRESS_BYTES;
}

/* count of total are done: redraw if it is time to */
void
progress_update(struct progress *meter, uintmax_t count)
{
	struct timespec now;
	unsigned percent;
	bool due, sampled = false;

	if (meter == NULL || meter->total == 0)
		return;
	meter->count = count;
	percent = count >= meter->total ? 100 :
	    (unsigned)((count * 100) / meter->total);
	clock_gettime(CLOCK_MONOTONIC, &now);
	due = progress_reached(&now, &meter->tick);
	/* The next timed redraw is a second on from the last */
	while (progress_reached(&now, &meter->tick))
		meter->tick.tv_sec++;
	if ((meter->flags & PROGRESS_BYTES) &&
	    progress_reached(&now, &meter->sample)) {
		progress_sample(meter, &now);
		sampled = true;
	}
	if (!due && (!meter->shown || (percent == meter->percent && !sampled)))
		return;
	meter->percent = percent;
	/* Count it as drawn, so the done line still comes */
	if (meter->flags & PROGRESS_LAST) {
		meter->shown = true;
		return;
	}
	progress_draw(meter, "\r");
}

/*
 * End the meter with ", done." if it was ever drawn. With PROGRESS_BYTES,
 * the bytes come last, with the average speed over the whole meter.
 */
void
progress_done(struct progress *meter)
{
	struct timespec now;

	if (meter == NULL || !meter->shown)
		return;
	meter->percent = meter->count >= meter->total ? 100 :
	    (unsigned)((meter->count * 100) / meter->total);
	if (meter->flags & PROGRESS_BYTES) {
		clock_gettime(CLOCK_MONOTONIC, &now);
		progress_set_rate(meter, (meter->bytes * 1024) /
		    progress_ticks(&meter->started, &now));
	}
	progress_draw(meter, ", done.\n");
	meter->shown = false;
}

void
progress_free(struct progress *meter)
{
	free(meter);
}
