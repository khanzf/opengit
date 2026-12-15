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
 * Find the lines that differ between two texts, as git's default diff does:
 * Myers' algorithm with git's limits for costly inputs, then each change
 * slid to where git shows it.
 */

#include <sys/param.h>

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "diff.h"

/* A line matching more lines than this in the other text may be set aside */
#define DIFF_MAX_EQLIMIT	1024
/* How far around such a line to look for others set aside */
#define DIFF_SIMSCAN_WINDOW	100
/* Set it aside if fewer than one in this many lines around it are unique */
#define DIFF_KPDIS_RUN		4

/* Past this cost the search settles for a good diff, not the smallest */
#define DIFF_MAX_COST_MIN	256
/* Past this cost a long enough run of matches is taken as a split */
#define DIFF_HEUR_MIN_COST	256
/* What counts as a long run of matching lines */
#define DIFF_SNAKE_CNT		20
/* How much a run must beat the cost to be taken */
#define DIFF_K_HEUR		4

/* How the indent heuristic scores where to put a change */
#define DIFF_MAX_INDENT			200
#define DIFF_MAX_BLANKS			20
#define DIFF_START_OF_FILE_PENALTY	1
#define DIFF_END_OF_FILE_PENALTY	21
#define DIFF_TOTAL_BLANK_WEIGHT		(-30)
#define DIFF_POST_BLANK_WEIGHT		6
#define DIFF_RELATIVE_INDENT_PENALTY	(-4)
#define DIFF_RELATIVE_INDENT_WITH_BLANK_PENALTY	10
#define DIFF_RELATIVE_OUTDENT_PENALTY	24
#define DIFF_RELATIVE_OUTDENT_WITH_BLANK_PENALTY	17
#define DIFF_RELATIVE_DEDENT_PENALTY	23
#define DIFF_RELATIVE_DEDENT_WITH_BLANK_PENALTY	17
#define DIFF_INDENT_WEIGHT		60
#define DIFF_INDENT_MAX_SLIDING		100

/* Lines of both texts sorted into classes of equal lines */
struct diff_classes {
	long		*slot;		/* Class + 1, 0 if empty */
	size_t		 cap;
	const char	**line;		/* Each class's text */
	long		*len;
	long		*count[2];	/* How often it is in each text */
	long		 nclasses;
	long		 capclass;
	uint64_t	 seed;
};

/* A part of each text the search still has to cover */
struct diff_box {
	long	off1, lim1;
	long	off2, lim2;
	bool	need_min;
};

/* Where the search splits a box, and how hard to look on each side */
struct diff_split {
	long	i1, i2;
	bool	min_lo, min_hi;
};

/* The search's state for one diff */
struct diff_search {
	const long	*ha1, *ha2;	/* Classes of the lines searched */
	long		*kvdf, *kvdb;	/* Furthest reach on each diagonal */
	long		 mxcost;
};

/* A run of changed lines, start to end */
struct diff_group {
	long	start, end;
};

/* What is around a place a change could be put */
struct diff_measure {
	bool	end_of_file;
	int	indent;
	int	pre_blank;
	int	pre_indent;
	int	post_blank;
	int	post_indent;
};

struct diff_score {
	int	effective_indent;
	int	penalty;
};

static _Noreturn void
diff_bug(const char *what)
{
	fprintf(stderr, "fatal: diff: %s\n", what);
	exit(128);
}

static void *
diff_alloc(size_t count, size_t size)
{
	void *ptr;

	ptr = calloc(count > 0 ? count : 1, size);
	if (ptr == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	return (ptr);
}

/* Roughly the square root of n, as a power of two */
static long
diff_bogosqrt(long num)
{
	long root;

	for (root = 1; num > 0; num >>= 2)
		root <<= 1;
	return (root);
}

/* Split data into lines, each with its newline if it has one */
static void
diff_split_lines(struct diff_side *side, const char *data, size_t size)
{
	const char *cur, *nl, *end = data + size;
	long n = 0;

	for (cur = data; cur < end; n++) {
		nl = memchr(cur, '\n', end - cur);
		cur = nl != NULL ? nl + 1 : end;
	}
	side->data = data;
	side->nlines = n;
	side->off = diff_alloc(n, sizeof(*side->off));
	side->len = diff_alloc(n, sizeof(*side->len));
	side->cls = diff_alloc(n, sizeof(*side->cls));
	side->chgbase = diff_alloc(n + 2, sizeof(*side->chgbase));
	side->changed = side->chgbase + 1;
	n = 0;
	for (cur = data; cur < end; n++) {
		nl = memchr(cur, '\n', end - cur);
		side->off[n] = cur - data;
		side->len[n] = (nl != NULL ? nl + 1 : end) - cur;
		cur += side->len[n];
	}
}

static uint64_t
diff_hash(uint64_t seed, const char *line, long len)
{
	uint64_t hash = seed ^ 14695981039346656037ULL;

	for (long i = 0; i < len; i++)
		hash = (hash ^ (unsigned char)line[i]) * 1099511628211ULL;
	return (hash);
}

/* Give each line of side the class of the lines equal to it */
static void
diff_classify(struct diff_classes *classes, struct diff_side *side, int which)
{
	const char *line;
	size_t pos, mask = classes->cap - 1;
	long cls;

	for (long x = 0; x < side->nlines; x++) {
		line = side->data + side->off[x];
		pos = diff_hash(classes->seed, line, side->len[x]) & mask;
		for (; (cls = classes->slot[pos]) != 0; pos = (pos + 1) & mask)
			if (classes->len[cls - 1] == side->len[x] &&
			    memcmp(classes->line[cls - 1], line,
			    side->len[x]) == 0)
				break;
		if (cls == 0) {
			cls = ++classes->nclasses;
			classes->slot[pos] = cls;
			classes->line[cls - 1] = line;
			classes->len[cls - 1] = side->len[x];
		}
		side->cls[x] = cls - 1;
		classes->count[which][cls - 1]++;
	}
}

/*
 * Whether a line with many matches should be set aside: it is, when the
 * lines around it are mostly ones set aside or with many matches too
 */
static bool
diff_clean_mmatch(const char *dis, long line, long start, long end)
{
	long r, rdis0, rpdis0, rdis1, rpdis1;

	if (line - start > DIFF_SIMSCAN_WINDOW)
		start = line - DIFF_SIMSCAN_WINDOW;
	if (end - line > DIFF_SIMSCAN_WINDOW)
		end = line + DIFF_SIMSCAN_WINDOW;

	/* The run before the line of lines with no match or many matches */
	rdis0 = 0;
	rpdis0 = 1;
	for (r = 1; line - r >= start; r++) {
		if (dis[line - r] == 0)
			rdis0++;
		else if (dis[line - r] == 2)
			rpdis0++;
		else
			break;
	}
	if (rdis0 == 0)
		return (false);

	/* And the run after it */
	rdis1 = 0;
	rpdis1 = 1;
	for (r = 1; line + r <= end; r++) {
		if (dis[line + r] == 0)
			rdis1++;
		else if (dis[line + r] == 2)
			rpdis1++;
		else
			break;
	}
	if (rdis1 == 0)
		return (false);
	rdis1 += rdis0;
	rpdis1 += rpdis0;
	return (rpdis1 * DIFF_KPDIS_RUN < rpdis1 + rdis1);
}

/*
 * Choose the lines of side the search looks at. A line with no match in the
 * other text is changed already. One with many matches may be set aside.
 */
static void
diff_cleanup(struct diff_side *side, const long *other_count)
{
	long mlim, nm, nsearch;
	char *dis;

	mlim = diff_bogosqrt(side->nlines);
	if (mlim > DIFF_MAX_EQLIMIT)
		mlim = DIFF_MAX_EQLIMIT;
	dis = diff_alloc(side->nlines, 1);
	for (long i = side->dstart; i <= side->dend; i++) {
		nm = other_count[side->cls[i]];
		dis[i] = nm == 0 ? 0 : nm >= mlim ? 2 : 1;
	}
	nsearch = side->dend - side->dstart + 1;
	side->rindex = diff_alloc(nsearch, sizeof(*side->rindex));
	side->rcls = diff_alloc(nsearch, sizeof(*side->rcls));
	side->nreff = 0;
	for (long i = side->dstart; i <= side->dend; i++) {
		if (dis[i] == 1 || (dis[i] == 2 &&
		    !diff_clean_mmatch(dis, i, side->dstart, side->dend))) {
			side->rindex[side->nreff] = i;
			side->rcls[side->nreff] = side->cls[i];
			side->nreff++;
		} else
			side->changed[i] = true;
	}
	free(dis);
}

/*
 * Find where to split the box, from both of its ends at once: Myers'
 * middle snake. Past some cost, settle for a good split instead.
 */
static void
diff_find_split(struct diff_search *se, long off1, long lim1, long off2,
    long lim2, bool need_min, struct diff_split *spl)
{
	const long *ha1 = se->ha1, *ha2 = se->ha2;
	long *kvdf = se->kvdf, *kvdb = se->kvdb;
	long dmin = off1 - lim2, dmax = lim1 - off2;
	long fmid = off1 - off2, bmid = lim1 - lim2;
	bool odd = ((fmid - bmid) & 1) != 0;
	long fmin = fmid, fmax = fmid, bmin = bmid, bmax = bmid;
	long ec, d, i1, i2, prev1, best, dd, value, k;
	long fbest, fbest1, bbest, bbest1;
	bool got_snake;

	kvdf[fmid] = off1;
	kvdb[bmid] = lim1;

	for (ec = 1;; ec++) {
		got_snake = false;

		/* One more step from the start */
		if (fmin > dmin)
			kvdf[--fmin - 1] = -1;
		else
			++fmin;
		if (fmax < dmax)
			kvdf[++fmax + 1] = -1;
		else
			--fmax;
		for (d = fmax; d >= fmin; d -= 2) {
			if (kvdf[d - 1] >= kvdf[d + 1])
				i1 = kvdf[d - 1] + 1;
			else
				i1 = kvdf[d + 1];
			prev1 = i1;
			i2 = i1 - d;
			while (i1 < lim1 && i2 < lim2 && ha1[i1] == ha2[i2]) {
				i1++;
				i2++;
			}
			if (i1 - prev1 > DIFF_SNAKE_CNT)
				got_snake = true;
			kvdf[d] = i1;
			if (odd && bmin <= d && d <= bmax && kvdb[d] <= i1) {
				spl->i1 = i1;
				spl->i2 = i2;
				spl->min_lo = spl->min_hi = true;
				return;
			}
		}

		/* One more step from the end */
		if (bmin > dmin)
			kvdb[--bmin - 1] = LONG_MAX;
		else
			++bmin;
		if (bmax < dmax)
			kvdb[++bmax + 1] = LONG_MAX;
		else
			--bmax;
		for (d = bmax; d >= bmin; d -= 2) {
			if (kvdb[d - 1] < kvdb[d + 1])
				i1 = kvdb[d - 1];
			else
				i1 = kvdb[d + 1] - 1;
			prev1 = i1;
			i2 = i1 - d;
			while (i1 > off1 && i2 > off2 &&
			    ha1[i1 - 1] == ha2[i2 - 1]) {
				i1--;
				i2--;
			}
			if (prev1 - i1 > DIFF_SNAKE_CNT)
				got_snake = true;
			kvdb[d] = i1;
			if (!odd && fmin <= d && d <= fmax && i1 <= kvdf[d]) {
				spl->i1 = i1;
				spl->i2 = i2;
				spl->min_lo = spl->min_hi = true;
				return;
			}
		}

		if (need_min)
			continue;

		/* Costly so far: take a long run of matches as the split */
		if (got_snake && ec > DIFF_HEUR_MIN_COST) {
			best = 0;
			for (d = fmax; d >= fmin; d -= 2) {
				dd = d > fmid ? d - fmid : fmid - d;
				i1 = kvdf[d];
				i2 = i1 - d;
				value = (i1 - off1) + (i2 - off2) - dd;
				if (value <= DIFF_K_HEUR * ec ||
				    value <= best ||
				    i1 < off1 + DIFF_SNAKE_CNT || i1 >= lim1 ||
				    i2 < off2 + DIFF_SNAKE_CNT || i2 >= lim2)
					continue;
				for (k = 1; ha1[i1 - k] == ha2[i2 - k]; k++)
					if (k == DIFF_SNAKE_CNT) {
						best = value;
						spl->i1 = i1;
						spl->i2 = i2;
						break;
					}
			}
			if (best > 0) {
				spl->min_lo = true;
				spl->min_hi = false;
				return;
			}

			best = 0;
			for (d = bmax; d >= bmin; d -= 2) {
				dd = d > bmid ? d - bmid : bmid - d;
				i1 = kvdb[d];
				i2 = i1 - d;
				value = (lim1 - i1) + (lim2 - i2) - dd;
				if (value <= DIFF_K_HEUR * ec ||
				    value <= best ||
				    i1 <= off1 || i1 > lim1 - DIFF_SNAKE_CNT ||
				    i2 <= off2 || i2 > lim2 - DIFF_SNAKE_CNT)
					continue;
				for (k = 0; ha1[i1 + k] == ha2[i2 + k]; k++)
					if (k == DIFF_SNAKE_CNT - 1) {
						best = value;
						spl->i1 = i1;
						spl->i2 = i2;
						break;
					}
			}
			if (best > 0) {
				spl->min_lo = false;
				spl->min_hi = true;
				return;
			}
		}

		/* Too costly: split where either end got furthest */
		if (ec >= se->mxcost) {
			fbest = fbest1 = -1;
			for (d = fmax; d >= fmin; d -= 2) {
				i1 = kvdf[d] < lim1 ? kvdf[d] : lim1;
				i2 = i1 - d;
				if (lim2 < i2) {
					i1 = lim2 + d;
					i2 = lim2;
				}
				if (fbest < i1 + i2) {
					fbest = i1 + i2;
					fbest1 = i1;
				}
			}
			bbest = bbest1 = LONG_MAX;
			for (d = bmax; d >= bmin; d -= 2) {
				i1 = kvdb[d] > off1 ? kvdb[d] : off1;
				i2 = i1 - d;
				if (i2 < off2) {
					i1 = off2 + d;
					i2 = off2;
				}
				if (i1 + i2 < bbest) {
					bbest = i1 + i2;
					bbest1 = i1;
				}
			}
			if ((lim1 + lim2) - bbest < fbest - (off1 + off2)) {
				spl->i1 = fbest1;
				spl->i2 = fbest - fbest1;
				spl->min_lo = true;
				spl->min_hi = false;
			} else {
				spl->i1 = bbest1;
				spl->i2 = bbest - bbest1;
				spl->min_lo = false;
				spl->min_hi = true;
			}
			return;
		}
	}
}

/* Mark the lines no match was found for, splitting boxes until none is left */
static void
diff_search(struct diff_result *dr)
{
	struct diff_side *old = &dr->old, *new = &dr->new;
	struct diff_search se;
	struct diff_box *stack, box;
	struct diff_split spl;
	long ndiags, *kvdf, *kvdb;
	size_t nstack = 0, capstack = 64;

	ndiags = old->nreff + new->nreff + 3;
	se.ha1 = old->rcls;
	se.ha2 = new->rcls;
	kvdf = diff_alloc(ndiags, sizeof(*kvdf));
	kvdb = diff_alloc(ndiags, sizeof(*kvdb));
	/* Diagonals run from -(b's lines + 1) to a's lines + 1 */
	se.kvdf = kvdf + new->nreff + 1;
	se.kvdb = kvdb + new->nreff + 1;
	se.mxcost = diff_bogosqrt(ndiags);
	if (se.mxcost < DIFF_MAX_COST_MIN)
		se.mxcost = DIFF_MAX_COST_MIN;

	/* A stack, not recursion: a hostile text cannot exhaust the C stack */
	stack = diff_alloc(capstack, sizeof(*stack));
	stack[nstack++] = (struct diff_box){ 0, old->nreff, 0, new->nreff,
	    false };
	while (nstack > 0) {
		box = stack[--nstack];

		/* Shrink the box past the lines matching at either end */
		while (box.off1 < box.lim1 && box.off2 < box.lim2 &&
		    se.ha1[box.off1] == se.ha2[box.off2]) {
			box.off1++;
			box.off2++;
		}
		while (box.off1 < box.lim1 && box.off2 < box.lim2 &&
		    se.ha1[box.lim1 - 1] == se.ha2[box.lim2 - 1]) {
			box.lim1--;
			box.lim2--;
		}

		if (box.off1 == box.lim1) {
			for (long i = box.off2; i < box.lim2; i++)
				new->changed[new->rindex[i]] = true;
			continue;
		}
		if (box.off2 == box.lim2) {
			for (long i = box.off1; i < box.lim1; i++)
				old->changed[old->rindex[i]] = true;
			continue;
		}

		diff_find_split(&se, box.off1, box.lim1, box.off2, box.lim2,
		    box.need_min, &spl);
		if (nstack + 2 > capstack) {
			capstack *= 2;
			stack = reallocarray(stack, capstack, sizeof(*stack));
			if (stack == NULL) {
				fprintf(stderr, "Unable to allocate memory\n");
				exit(ENOMEM);
			}
		}
		stack[nstack++] = (struct diff_box){ spl.i1, box.lim1, spl.i2,
		    box.lim2, spl.min_hi };
		stack[nstack++] = (struct diff_box){ box.off1, spl.i1,
		    box.off2, spl.i2, spl.min_lo };
	}
	free(stack);
	free(kvdf);
	free(kvdb);
}

static void
diff_group_init(const struct diff_side *side, struct diff_group *group)
{
	group->start = group->end = 0;
	while (side->changed[group->end])
		group->end++;
}

/* Move to the next run of changes. Return false at the end of the text */
static bool
diff_group_next(const struct diff_side *side, struct diff_group *group)
{
	if (group->end == side->nlines)
		return (false);
	group->start = group->end + 1;
	for (group->end = group->start; side->changed[group->end]; group->end++)
		;
	return (true);
}

/* Move to the run before. Return false at the start of the text */
static bool
diff_group_previous(const struct diff_side *side, struct diff_group *group)
{
	if (group->start == 0)
		return (false);
	group->end = group->start - 1;
	group->start = group->end;
	while (side->changed[group->start - 1])
		group->start--;
	return (true);
}

/* Slide the run one line down, if the line after it equals its first */
static bool
diff_group_slide_down(struct diff_side *side, struct diff_group *group)
{
	if (group->end < side->nlines &&
	    side->cls[group->start] == side->cls[group->end]) {
		side->changed[group->start++] = false;
		side->changed[group->end++] = true;
		while (side->changed[group->end])
			group->end++;
		return (true);
	}
	return (false);
}

/* Slide the run one line up, if the line before it equals its last */
static bool
diff_group_slide_up(struct diff_side *side, struct diff_group *group)
{
	if (group->start > 0 &&
	    side->cls[group->start - 1] == side->cls[group->end - 1]) {
		side->changed[--group->start] = true;
		side->changed[--group->end] = false;
		while (side->changed[group->start - 1])
			group->start--;
		return (true);
	}
	return (false);
}

/* A line's indent, tabs to the next multiple of 8, -1 if it is blank */
static int
diff_get_indent(const struct diff_side *side, long line)
{
	const char *text = side->data + side->off[line];
	int ret = 0;

	for (long i = 0; i < side->len[line]; i++) {
		if (text[i] != ' ' && text[i] != '\t' && text[i] != '\n' &&
		    text[i] != '\r')
			return (ret);
		if (text[i] == ' ')
			ret += 1;
		else if (text[i] == '\t')
			ret += 8 - ret % 8;
		if (ret >= DIFF_MAX_INDENT)
			return (DIFF_MAX_INDENT);
	}
	return (-1);
}

/* Look at what is around a split before line split */
static void
diff_measure_split(const struct diff_side *side, long split,
    struct diff_measure *meas)
{
	long i;

	if (split >= side->nlines) {
		meas->end_of_file = true;
		meas->indent = -1;
	} else {
		meas->end_of_file = false;
		meas->indent = diff_get_indent(side, split);
	}

	meas->pre_blank = 0;
	meas->pre_indent = -1;
	for (i = split - 1; i >= 0; i--) {
		meas->pre_indent = diff_get_indent(side, i);
		if (meas->pre_indent != -1)
			break;
		meas->pre_blank += 1;
		if (meas->pre_blank == DIFF_MAX_BLANKS) {
			meas->pre_indent = 0;
			break;
		}
	}

	meas->post_blank = 0;
	meas->post_indent = -1;
	for (i = split + 1; i < side->nlines; i++) {
		meas->post_indent = diff_get_indent(side, i);
		if (meas->post_indent != -1)
			break;
		meas->post_blank += 1;
		if (meas->post_blank == DIFF_MAX_BLANKS) {
			meas->post_indent = 0;
			break;
		}
	}
}

/* Add how bad a split looks: splits at blank lines and outdents look best */
static void
diff_score_add_split(const struct diff_measure *meas, struct diff_score *score)
{
	int post_blank, total_blank, indent;
	bool any_blanks;

	if (meas->pre_indent == -1 && meas->pre_blank == 0)
		score->penalty += DIFF_START_OF_FILE_PENALTY;
	if (meas->end_of_file)
		score->penalty += DIFF_END_OF_FILE_PENALTY;

	/* A blank line at the split counts as one after it */
	post_blank = meas->indent == -1 ? 1 + meas->post_blank : 0;
	total_blank = meas->pre_blank + post_blank;
	score->penalty += DIFF_TOTAL_BLANK_WEIGHT * total_blank;
	score->penalty += DIFF_POST_BLANK_WEIGHT * post_blank;

	indent = meas->indent != -1 ? meas->indent : meas->post_indent;
	any_blanks = total_blank != 0;
	score->effective_indent += indent;

	if (indent == -1 || meas->pre_indent == -1)
		return;
	if (indent > meas->pre_indent)
		score->penalty += any_blanks ?
		    DIFF_RELATIVE_INDENT_WITH_BLANK_PENALTY :
		    DIFF_RELATIVE_INDENT_PENALTY;
	else if (indent == meas->pre_indent)
		return;
	else if (meas->post_indent != -1 && meas->post_indent > indent)
		score->penalty += any_blanks ?
		    DIFF_RELATIVE_OUTDENT_WITH_BLANK_PENALTY :
		    DIFF_RELATIVE_OUTDENT_PENALTY;
	else
		score->penalty += any_blanks ?
		    DIFF_RELATIVE_DEDENT_WITH_BLANK_PENALTY :
		    DIFF_RELATIVE_DEDENT_PENALTY;
}

/* Negative if s1 is better, less indented first, then a lower penalty */
static int
diff_score_cmp(const struct diff_score *s1, const struct diff_score *s2)
{
	int cmp_indents;

	cmp_indents = (s1->effective_indent > s2->effective_indent) -
	    (s1->effective_indent < s2->effective_indent);
	return (DIFF_INDENT_WEIGHT * cmp_indents + (s1->penalty - s2->penalty));
}

/*
 * Slide each run of changes in side to where git shows it: lined up with a
 * change in other if it can be, else where the indent heuristic likes best
 */
static void
diff_compact(struct diff_side *side, struct diff_side *other)
{
	struct diff_group group, go;
	struct diff_measure meas;
	struct diff_score score, best_score;
	long groupsize, end_matching_other, earliest_end, shift, best_shift;

	diff_group_init(side, &group);
	diff_group_init(other, &go);
	for (;;) {
		if (group.end == group.start)
			goto next;

		/* Sliding can join runs, so repeat until it does not */
		do {
			groupsize = group.end - group.start;
			end_matching_other = -1;

			while (diff_group_slide_up(side, &group))
				if (!diff_group_previous(other, &go))
					diff_bug("group sync broken sliding "
					    "up");
			earliest_end = group.end;
			if (go.end > go.start)
				end_matching_other = group.end;

			while (diff_group_slide_down(side, &group)) {
				if (!diff_group_next(other, &go))
					diff_bug("group sync broken sliding "
					    "down");
				if (go.end > go.start)
					end_matching_other = group.end;
			}
		} while (groupsize != group.end - group.start);

		if (group.end == earliest_end) {
			/* It cannot move */
		} else if (end_matching_other != -1) {
			/* Line it up with the other text's change */
			while (go.end == go.start) {
				if (!diff_group_slide_up(side, &group))
					diff_bug("match disappeared");
				if (!diff_group_previous(other, &go))
					diff_bug("group sync broken sliding to "
					    "match");
			}
		} else {
			/* Score each place it can go, keep the last best */
			best_shift = -1;
			shift = earliest_end;
			if (group.end - groupsize - 1 > shift)
				shift = group.end - groupsize - 1;
			if (group.end - DIFF_INDENT_MAX_SLIDING > shift)
				shift = group.end - DIFF_INDENT_MAX_SLIDING;
			for (; shift <= group.end; shift++) {
				score.effective_indent = 0;
				score.penalty = 0;
				diff_measure_split(side, shift, &meas);
				diff_score_add_split(&meas, &score);
				diff_measure_split(side, shift - groupsize,
				    &meas);
				diff_score_add_split(&meas, &score);
				if (best_shift == -1 ||
				    diff_score_cmp(&score, &best_score) <= 0) {
					best_score = score;
					best_shift = shift;
				}
			}
			while (group.end > best_shift) {
				if (!diff_group_slide_up(side, &group))
					diff_bug("best shift unreached");
				if (!diff_group_previous(other, &go))
					diff_bug("group sync broken sliding to "
					    "blank line");
			}
		}

next:
		if (!diff_group_next(side, &group))
			break;
		if (!diff_group_next(other, &go))
			diff_bug("group sync broken moving to next group");
	}
	if (diff_group_next(other, &go))
		diff_bug("group sync broken at end of file");
}

/*
 * Diff oldtext, oldlen bytes, against newtext. On return each side's changed
 * array says which of its lines were removed or added.
 */
void
diff_texts(struct diff_result *res, const char *oldtext, size_t oldlen,
    const char *newtext, size_t newlen)
{
	struct diff_classes classes;
	long lim, i, total;

	memset(res, 0, sizeof(*res));
	/* An absent text is an empty one */
	if (oldtext == NULL || oldlen == 0)
		oldtext = "";
	if (newtext == NULL || newlen == 0)
		newtext = "";
	diff_split_lines(&res->old, oldtext, oldlen);
	diff_split_lines(&res->new, newtext, newlen);

	/* Classes of equal lines, so lines compare as numbers */
	total = res->old.nlines + res->new.nlines;
	memset(&classes, 0, sizeof(classes));
	classes.cap = 16;
	while (classes.cap < (size_t)total * 2)
		classes.cap <<= 1;
	classes.slot = diff_alloc(classes.cap, sizeof(*classes.slot));
	classes.line = diff_alloc(total, sizeof(*classes.line));
	classes.len = diff_alloc(total, sizeof(*classes.len));
	classes.count[0] = diff_alloc(total, sizeof(*classes.count[0]));
	classes.count[1] = diff_alloc(total, sizeof(*classes.count[1]));
	/* A seed per run, so no text can be made to collide on purpose */
	classes.seed = ((uint64_t)arc4random() << 32) | arc4random();
	diff_classify(&classes, &res->old, 0);
	diff_classify(&classes, &res->new, 1);

	/* Cut the lines both texts start and end with */
	lim = MIN(res->old.nlines, res->new.nlines);
	for (i = 0; i < lim && res->old.cls[i] == res->new.cls[i]; i++)
		;
	res->old.dstart = res->new.dstart = i;
	for (lim -= i, i = 0; i < lim &&
	    res->old.cls[res->old.nlines - 1 - i] ==
	    res->new.cls[res->new.nlines - 1 - i]; i++)
		;
	res->old.dend = res->old.nlines - i - 1;
	res->new.dend = res->new.nlines - i - 1;

	diff_cleanup(&res->old, classes.count[1]);
	diff_cleanup(&res->new, classes.count[0]);
	free(classes.slot);
	free(classes.line);
	free(classes.len);
	free(classes.count[0]);
	free(classes.count[1]);

	diff_search(res);
	diff_compact(&res->old, &res->new);
	diff_compact(&res->new, &res->old);
}

static void
diff_side_free(struct diff_side *side)
{
	free(side->off);
	free(side->len);
	free(side->cls);
	free(side->chgbase);
	free(side->rindex);
	free(side->rcls);
}

void
diff_free(struct diff_result *res)
{
	diff_side_free(&res->old);
	diff_side_free(&res->new);
	memset(res, 0, sizeof(*res));
}

/*
 * The line git shows after @@ if line is one: one starting with a letter,
 * '_' or '$', cut to DIFF_FUNC_MAX bytes and stripped of trailing spaces
 */
static bool
diff_func_line(const struct diff_side *side, long line, struct diff_hunk *hunk)
{
	const char *text = side->data + side->off[line];
	size_t len = side->len[line];

	if (len == 0 || !((text[0] >= 'a' && text[0] <= 'z') ||
	    (text[0] >= 'A' && text[0] <= 'Z') || text[0] == '_' ||
	    text[0] == '$'))
		return (false);
	if (len > DIFF_FUNC_MAX)
		len = DIFF_FUNC_MAX;
	while (len > 0 && (text[len - 1] == ' ' || text[len - 1] == '\t' ||
	    text[len - 1] == '\n' || text[len - 1] == '\r'))
		len--;
	hunk->func = text;
	hunk->funclen = len;
	return (true);
}

/*
 * Group the changes into hunks with context lines around them, as git does:
 * changes closer than twice the context share a hunk. The caller frees
 * hunks. Return how many there are.
 */
size_t
diff_hunks(const struct diff_result *res, long context,
    struct diff_hunk **hunks)
{
	const struct diff_side *old = &res->old, *new = &res->new;
	struct diff_hunk *out = NULL, *hunk;
	size_t nhunks = 0, cap = 0;
	long i = 0, j = 0, end1 = 0, end2 = 0, lctx, searched = -1;
	const char *func = NULL;
	size_t funclen = 0;
	bool open = false;

	/* More context than lines changes nothing, and cannot overflow */
	if (context < 0)
		context = 0;
	if (context > old->nlines + new->nlines)
		context = old->nlines + new->nlines;

	while (i < old->nlines || j < new->nlines) {
		if (!old->changed[i] && !new->changed[j]) {
			if (i >= old->nlines || j >= new->nlines)
				diff_bug("unchanged lines run out unevenly");
			i++;
			j++;
			continue;
		}

		/* Join the open hunk if close enough, else start one */
		if (!open || i - end1 > 2 * context) {
			if (nhunks == cap) {
				cap = cap == 0 ? 16 : cap * 2;
				out = reallocarray(out, cap, sizeof(*out));
				if (out == NULL) {
					fprintf(stderr, "Unable to allocate "
					    "memory\n");
					exit(ENOMEM);
				}
			}
			hunk = &out[nhunks++];
			hunk->old_start = i - context > 0 ? i - context : 0;
			hunk->new_start = j - context > 0 ? j - context : 0;

			/* The nearest line above, past the last search */
			for (long l = hunk->old_start - 1; l > searched; l--)
				if (diff_func_line(old, l, hunk)) {
					func = hunk->func;
					funclen = hunk->funclen;
					break;
				}
			if (hunk->old_start - 1 > searched)
				searched = hunk->old_start - 1;
			hunk->func = func;
			hunk->funclen = funclen;
			open = true;
		}
		while (i < old->nlines && old->changed[i])
			i++;
		while (j < new->nlines && new->changed[j])
			j++;
		end1 = i;
		end2 = j;

		/* Context after, as far as the shorter text allows */
		lctx = context;
		if (lctx > old->nlines - end1)
			lctx = old->nlines - end1;
		if (lctx > new->nlines - end2)
			lctx = new->nlines - end2;
		hunk->old_count = end1 + lctx - hunk->old_start;
		hunk->new_count = end2 + lctx - hunk->new_start;
	}
	*hunks = out;
	return (nhunks);
}

/* The text of a line and its length. Return whether it ends with a newline */
bool
diff_line(const struct diff_side *side, long line, const char **text,
    size_t *len)
{
	*text = side->data + side->off[line];
	*len = side->len[line];
	return (*len > 0 && (*text)[*len - 1] == '\n');
}

/* Whether git calls the text binary: a NUL in its first bytes */
bool
diff_is_binary(const char *data, size_t size)
{
	return (memchr(data, '\0', MIN(size, DIFF_BINARY_CHECK)) != NULL);
}
