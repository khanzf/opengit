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
 * diff_bisect() is based on Apache License 2.0 code from:
 * https://github.com/google/diff-match-patch/blob/master/cpp/diff_match_patch.cpp
 */

#include <sys/param.h>
#include <sys/endian.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "diff.h"

/* Regions with at least this many lines look for unique lines first */
#define DIFF_ANCHOR_MIN		256
/* Work the search may do on one region before settling for less */
#define DIFF_WORK		(1 << 16)

/* Lines that are equal share a class */
struct diff_class {
	uint64_t	 hash;
	uint32_t	 line;		/* A line of the class, on side */
	uint32_t	 side;
	uint32_t	 count[2];	/* How many in each text */
};

/* A region of the lines the search looks at, lo inclusive, hi exclusive */
struct diff_box {
	uint32_t	 lo1, hi1;
	uint32_t	 lo2, hi2;
};

/* How often a class appears in each text of a region */
struct diff_boxcount {
	uint32_t	 count[2];
	uint32_t	 pos;		/* Where it is in the new text */
};

/* A line unique in both texts within a region */
struct diff_anchor {
	uint32_t	 i, j;
	int32_t		 prev;		/* The anchor before it in a chain */
};

struct diff_work {
	uint64_t		 key[2];	/* For SipHash */

	struct diff_class	*classes;
	size_t			 nclasses, classcap;
	uint32_t		*slots;		/* Class + 1 by hash, 0 empty */
	size_t			 slotcap;

	/* Per side: middle line classes, then the lines searched */
	uint32_t		*mcls[2];
	size_t			 mclscap[2];
	uint32_t		*cls[2];
	size_t			 clscap[2];
	uint32_t		*line[2];
	size_t			 linecap[2];

	/* Looking for unique lines in a region */
	struct diff_boxcount	*boxcount;
	size_t			 boxcap;
	struct diff_anchor	*anchors;
	size_t			 anchorcap;
	uint32_t		*tails;
	size_t			 tailcap;

	int32_t			*v1, *v2;	/* Myers' furthest reaches */
	size_t			 v1cap, v2cap;
	struct diff_box		*stack;
	size_t			 stackcap;
};

static _Noreturn void
diff_bug(const char *what)
{
	fprintf(stderr, "fatal: diff: %s\n", what);
	exit(128);
}

/* Make room for count elements of size in *pp, keeping what is there */
static void
diff_reserve(void **pp, size_t *cap, size_t count, size_t size)
{
	size_t newcap;
	void *grown;

	if (count <= *cap)
		return;
	newcap = *cap * 2 > count ? *cap * 2 : count;
	if (newcap < 16)
		newcap = 16;
	grown = reallocarray(*pp, newcap, size);
	if (grown == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	*pp = grown;
	*cap = newcap;
}

#define DIFF_RESERVE(p, cap, n) \
	diff_reserve((void **)&(p), &(cap), (n), sizeof(*(p)))

#define DIFF_ROTL(x, b)	(((x) << (b)) | ((x) >> (64 - (b))))
#define DIFF_SIPROUND do {						\
	v0 += v1; v1 = DIFF_ROTL(v1, 13); v1 ^= v0; v0 = DIFF_ROTL(v0, 32); \
	v2 += v3; v3 = DIFF_ROTL(v3, 16); v3 ^= v2;			\
	v0 += v3; v3 = DIFF_ROTL(v3, 21); v3 ^= v0;			\
	v2 += v1; v1 = DIFF_ROTL(v1, 17); v1 ^= v2; v2 = DIFF_ROTL(v2, 32); \
} while (0)

/*
 * SipHash-1-3 of data, keyed with a secret chosen per run, so no text can be
 * made to collide on purpose
 */
static uint64_t
diff_hash(const uint64_t *key, const char *data, size_t len)
{
	uint64_t v0 = 0x736f6d6570736575ULL ^ key[0];
	uint64_t v1 = 0x646f72616e646f6dULL ^ key[1];
	uint64_t v2 = 0x6c7967656e657261ULL ^ key[0];
	uint64_t v3 = 0x7465646279746573ULL ^ key[1];
	uint64_t word;
	uint8_t last[8];
	size_t left = len;

	for (; left >= 8; data += 8, left -= 8) {
		word = le64dec(data);
		v3 ^= word;
		DIFF_SIPROUND;
		v0 ^= word;
	}
	memset(last, 0, sizeof(last));
	memcpy(last, data, left);
	last[7] = (uint8_t)len;
	word = le64dec(last);
	v3 ^= word;
	DIFF_SIPROUND;
	v0 ^= word;
	v2 ^= 0xff;
	DIFF_SIPROUND;
	DIFF_SIPROUND;
	DIFF_SIPROUND;
	return (v0 ^ v1 ^ v2 ^ v3);
}

static size_t
diff_len(const struct diff_side *side, long line)
{
	return (side->off[line + 1] - side->off[line]);
}

static bool
diff_lines_equal(const struct diff_side *side1, long line1,
    const struct diff_side *side2,
    long line2)
{
	size_t len = diff_len(side1, line1);

	return (len == diff_len(side2, line2) &&
	    memcmp(side1->data + side1->off[line1],
	    side2->data + side2->off[line2], len) == 0);
}

/* Note where each line of data starts, all marked unchanged */
static void
diff_index(struct diff_side *side, const char *data, size_t size)
{
	const char *cur = data, *end = data + size, *nl;
	long nlines = 0;

	side->data = data;
	while (cur < end) {
		DIFF_RESERVE(side->off, side->offcap, (size_t)nlines + 2);
		side->off[nlines++] = cur - data;
		nl = memchr(cur, '\n', end - cur);
		cur = nl != NULL ? nl + 1 : end;
	}
	DIFF_RESERVE(side->off, side->offcap, (size_t)nlines + 1);
	side->off[nlines] = size;
	side->nlines = nlines;

	/* changed[-1] and changed[nlines] stay false for walks past the ends */
	DIFF_RESERVE(side->chgbase, side->chgcap, (size_t)nlines + 2);
	memset(side->chgbase, 0, nlines + 2);
	side->changed = side->chgbase + 1;
}

/*
 * Count the lines both texts start with and end with, comparing bytes, the
 * two runs not overlapping
 */
static void
diff_trim(const struct diff_side *old, const struct diff_side *new, long *pre,
    long *suf)
{
	size_t alen = old->off[old->nlines], blen = new->off[new->nlines];
	size_t shorter = MIN(alen, blen), same = 0;
	long lines = MIN(old->nlines, new->nlines), prefix = 0, suffix = 0;

	while (same + 64 <= shorter && memcmp(old->data + same,
	    new->data + same,
	    64) == 0)
		same += 64;
	while (same < shorter && old->data[same] == new->data[same])
		same++;
	/* Whole lines inside the common bytes, ending at the same place */
	while (prefix < lines && old->off[prefix + 1] <= same &&
	    old->off[prefix + 1] == new->off[prefix + 1])
		prefix++;

	/* The same from the end, stopping short of the lines kept above */
	shorter = MIN(alen - old->off[prefix], blen - new->off[prefix]);
	same = 0;
	while (same + 64 <= shorter && memcmp(old->data + alen - same - 64,
	    new->data + blen - same - 64, 64) == 0)
		same += 64;
	while (same < shorter && old->data[alen - same - 1] ==
	    new->data[blen - same - 1])
		same++;
	while (suffix < lines - prefix &&
	    alen - old->off[old->nlines - suffix - 1] <= same &&
	    alen - old->off[old->nlines - suffix - 1] ==
	    blen - new->off[new->nlines - suffix - 1])
		suffix++;
	*pre = prefix;
	*suf = suffix;
}

/*
 * Sort the middle lines of both texts into classes of equal lines
 * Inspired by GNU git, xdl_classify_record() in xdiff/xprepare.c:
 * https://github.com/git/git/blob/master/xdiff/xprepare.c
 */
static void
diff_classify(struct diff_result *res, long pre, long suf)
{
	struct diff_work *w = res->work;
	struct diff_side *sides[2] = { &res->old, &res->new };
	struct diff_class *cl;
	size_t total, mask, pos;
	uint64_t hash;
	uint32_t slot;
	long mid;

	total = (res->old.nlines - pre - suf) + (res->new.nlines - pre - suf);
	for (w->slotcap = 16; w->slotcap < total * 2; w->slotcap <<= 1)
		;
	free(w->slots);
	w->slots = calloc(w->slotcap, sizeof(*w->slots));
	if (w->slots == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	mask = w->slotcap - 1;
	DIFF_RESERVE(w->classes, w->classcap, total);
	w->nclasses = 0;

	for (int s = 0; s < 2; s++) {
		mid = sides[s]->nlines - pre - suf;
		DIFF_RESERVE(w->mcls[s], w->mclscap[s], (size_t)mid);
		for (long x = 0; x < mid; x++) {
			long line = pre + x;

			hash = diff_hash(w->key, sides[s]->data +
			    sides[s]->off[line], diff_len(sides[s], line));
			for (pos = hash & mask; (slot = w->slots[pos]) != 0;
			    pos = (pos + 1) & mask) {
				cl = &w->classes[slot - 1];
				if (cl->hash == hash && diff_lines_equal(
				    sides[cl->side], cl->line, sides[s], line))
					break;
			}
			if (slot == 0) {
				slot = ++w->nclasses;
				w->slots[pos] = slot;
				cl = &w->classes[slot - 1];
				cl->hash = hash;
				cl->line = line;
				cl->side = s;
				cl->count[0] = cl->count[1] = 0;
			}
			w->classes[slot - 1].count[s]++;
			w->mcls[s][x] = slot - 1;
		}
	}
}

/*
 * Mark the middle lines with no equal in the other text changed, and list
 * the others for the search
 * Inspired by GNU git, xdl_cleanup_records() in xdiff/xprepare.c:
 * https://github.com/git/git/blob/master/xdiff/xprepare.c
 */
static void
diff_candidates(struct diff_result *res, long pre, long suf, size_t *ncand)
{
	struct diff_work *work = res->work;
	struct diff_side *sides[2] = { &res->old, &res->new };
	long mid;
	uint32_t cls;

	for (int s = 0; s < 2; s++) {
		mid = sides[s]->nlines - pre - suf;
		DIFF_RESERVE(work->cls[s], work->clscap[s], (size_t)mid);
		DIFF_RESERVE(work->line[s], work->linecap[s], (size_t)mid);
		ncand[s] = 0;
		for (long x = 0; x < mid; x++) {
			cls = work->mcls[s][x];
			if (work->classes[cls].count[1 - s] == 0) {
				sides[s]->changed[pre + x] = true;
				continue;
			}
			work->cls[s][ncand[s]] = cls;
			work->line[s][ncand[s]] = pre + x;
			ncand[s]++;
		}
	}
}

static void
diff_push(struct diff_work *work, size_t *depth, uint32_t lo1, uint32_t hi1,
    uint32_t lo2, uint32_t hi2)
{
	if (lo1 == hi1 && lo2 == hi2)
		return;
	DIFF_RESERVE(work->stack, work->stackcap, *depth + 1);
	work->stack[(*depth)++] = (struct diff_box){ lo1, hi1, lo2, hi2 };
}

/* Mark every searched line in the region changed */
static void
diff_mark(struct diff_result *res, const struct diff_box *box)
{
	struct diff_work *work = res->work;

	for (uint32_t i = box->lo1; i < box->hi1; i++)
		res->old.changed[work->line[0][i]] = true;
	for (uint32_t j = box->lo2; j < box->hi2; j++)
		res->new.changed[work->line[1][j]] = true;
}

/*
 * Split a region at the lines unique to it in both texts, keeping the
 * longest run of them in the same order in both. Return false if there are
 * none.
 */
static bool
diff_anchor(struct diff_work *w, const struct diff_box *box, size_t *nstack)
{
	const uint32_t *oldcls = w->cls[0], *newcls = w->cls[1];
	struct diff_boxcount *bc;
	struct diff_anchor *an;
	uint32_t cls, lo1, lo2;
	size_t nanchors = 0, len = 0, lo, hi, mid;
	int32_t t;

	DIFF_RESERVE(w->boxcount, w->boxcap, w->nclasses);
	bc = w->boxcount;
	for (uint32_t i = box->lo1; i < box->hi1; i++)
		bc[oldcls[i]].count[0] = bc[oldcls[i]].count[1] = 0;
	for (uint32_t j = box->lo2; j < box->hi2; j++)
		bc[newcls[j]].count[0] = bc[newcls[j]].count[1] = 0;
	for (uint32_t i = box->lo1; i < box->hi1; i++)
		bc[oldcls[i]].count[0]++;
	for (uint32_t j = box->lo2; j < box->hi2; j++) {
		bc[newcls[j]].count[1]++;
		bc[newcls[j]].pos = j;
	}

	DIFF_RESERVE(w->anchors, w->anchorcap, box->hi1 - box->lo1);
	for (uint32_t i = box->lo1; i < box->hi1; i++) {
		cls = oldcls[i];
		if (bc[cls].count[0] == 1 && bc[cls].count[1] == 1)
			w->anchors[nanchors++] = (struct diff_anchor){ i,
			    bc[cls].pos,
			    -1 };
	}
	/* Unique lines must be common, as in source code, to be worth it */
	if (nanchors == 0 || nanchors * 4 < MIN(box->hi1 - box->lo1,
	    box->hi2 - box->lo2))
		return (false);

	/* Longest increasing run of j, by patience sorting */
	DIFF_RESERVE(w->tails, w->tailcap, nanchors);
	for (size_t x = 0; x < nanchors; x++) {
		lo = 0;
		hi = len;
		while (lo < hi) {
			mid = lo + ((hi - lo) / 2);
			if (w->anchors[w->tails[mid]].j < w->anchors[x].j)
				lo = mid + 1;
			else
				hi = mid;
		}
		w->anchors[x].prev = lo > 0 ? (int32_t)w->tails[lo - 1] : -1;
		w->tails[lo] = x;
		if (lo == len)
			len++;
	}

	/* The regions between the chosen anchors, last to first */
	lo1 = box->hi1;
	lo2 = box->hi2;
	for (t = w->tails[len - 1]; t != -1; t = an->prev) {
		an = &w->anchors[t];
		diff_push(w, nstack, an->i + 1, lo1, an->j + 1, lo2);
		lo1 = an->i;
		lo2 = an->j;
	}
	diff_push(w, nstack, box->lo1, lo1, box->lo2, lo2);
	return (true);
}

/*
 * Find a point on a shortest edit path through text1 and text2, searching
 * from both ends until the two searches meet. If the work allowed runs out
 * first, give the point either search got furthest toward the other end.
 *
 * From diff-match-patch from Google, diff_match_patch::diff_bisect()
 * The fallback to the furthest point is inspired by GNU git, xdl_split() in
 * xdiff/xdiffi.c:
 * https://github.com/git/git/blob/master/xdiff/xdiffi.c
 */
static void
diff_bisect(struct diff_work *work, const uint32_t *text1, long text1_length,
    const uint32_t *text2, long text2_length, long *px, long *py)
{
	long max_d = (text1_length + text2_length + 1) / 2;
	long v_offset = max_d + 1, v_length = (2 * max_d) + 3;
	long delta = text1_length - text2_length, cost = 0;
	long k1start = 0, k1end = 0, k2start = 0, k2end = 0;
	long k1_offset, k2_offset, x1, y1, x2, y2, start;
	long best1 = -1, best2 = -1, bx1 = 0, by1 = 0, bx2 = 0, by2 = 0;
	/* With an odd delta the front path meets the reverse one */
	bool front = (delta & 1) != 0;
	int32_t *v1, *v2;

	DIFF_RESERVE(work->v1, work->v1cap, (size_t)v_length);
	DIFF_RESERVE(work->v2, work->v2cap, (size_t)v_length);
	v1 = work->v1;
	v2 = work->v2;
	/* Unset, as far as step 0 reads, with the start of both searches */
	v1[v_offset - 1] = v1[v_offset] = -1;
	v2[v_offset - 1] = v2[v_offset] = -1;
	v1[v_offset + 1] = 0;
	v2[v_offset + 1] = 0;

	for (long d = 0; d <= max_d; d++) {
		/* Unset the two diagonals this step can first read */
		if (d > 0) {
			v1[v_offset - d - 1] = v2[v_offset - d - 1] = -1;
			v1[v_offset + d + 1] = v2[v_offset + d + 1] = -1;
		}

		/* Walk the front path one step */
		for (long k1 = -d + k1start; k1 <= d - k1end; k1 += 2) {
			k1_offset = v_offset + k1;
			if (k1 == -d || (k1 != d &&
			    v1[k1_offset - 1] < v1[k1_offset + 1]))
				x1 = v1[k1_offset + 1];
			else
				x1 = v1[k1_offset - 1] + 1;
			y1 = x1 - k1;
			start = x1;
			while (x1 < text1_length && y1 < text2_length &&
			    text1[x1] == text2[y1]) {
				x1++;
				y1++;
			}
			cost += 1 + x1 - start;
			v1[k1_offset] = x1;
			if (x1 > text1_length)
				k1end += 2;
			else if (y1 > text2_length)
				k1start += 2;
			else if (x1 + y1 > best1) {
				best1 = x1 + y1;
				bx1 = x1;
				by1 = y1;
			}
			/* Only diagonals the reverse path has reached so far */
			if (x1 > text1_length || y1 > text2_length || !front ||
			    d == 0 || labs(delta - k1) > d - 1)
				continue;
			k2_offset = v_offset + delta - k1;
			if (k2_offset < 0 || k2_offset >= v_length ||
			    v2[k2_offset] < 0)
				continue;
			/* Mirror x2 onto top-left coordinates */
			x2 = text1_length - v2[k2_offset];
			y2 = x2 - k1;
			if (x2 >= 0 && y2 >= 0 && y2 <= text2_length &&
			    x1 >= x2) {
				*px = x1;
				*py = y1;
				return;
			}
		}

		/* Walk the reverse path one step */
		for (long k2 = -d + k2start; k2 <= d - k2end; k2 += 2) {
			k2_offset = v_offset + k2;
			if (k2 == -d || (k2 != d &&
			    v2[k2_offset - 1] < v2[k2_offset + 1]))
				x2 = v2[k2_offset + 1];
			else
				x2 = v2[k2_offset - 1] + 1;
			y2 = x2 - k2;
			start = x2;
			while (x2 < text1_length && y2 < text2_length &&
			    text1[text1_length - x2 - 1] ==
			    text2[text2_length - y2 - 1]) {
				x2++;
				y2++;
			}
			cost += 1 + x2 - start;
			v2[k2_offset] = x2;
			if (x2 > text1_length)
				k2end += 2;
			else if (y2 > text2_length)
				k2start += 2;
			else if (x2 + y2 > best2) {
				best2 = x2 + y2;
				bx2 = text1_length - x2;
				by2 = text2_length - y2;
			}
			if (x2 > text1_length || y2 > text2_length || front ||
			    labs(delta - k2) > d)
				continue;
			k1_offset = v_offset + delta - k2;
			if (k1_offset < 0 || k1_offset >= v_length ||
			    v1[k1_offset] < 0)
				continue;
			x1 = v1[k1_offset];
			y1 = v_offset + x1 - k1_offset;
			/* Mirror x2 onto top-left coordinates */
			x2 = text1_length - x2;
			if (x1 <= text1_length && y1 >= 0 &&
			    y1 <= text2_length && x1 >= x2) {
				*px = x1;
				*py = y1;
				return;
			}
		}
		if (cost > DIFF_WORK)
			break;
	}

	/* Out of work: the furthest either search got */
	if (best1 >= best2) {
		*px = bx1;
		*py = by1;
	} else {
		*px = bx2;
		*py = by2;
	}
}

/* Find the changed lines among the searched ones, region by region */
static void
diff_search(struct diff_result *res, const size_t *ncand)
{
	struct diff_work *work = res->work;
	const uint32_t *oldcls = work->cls[0], *newcls = work->cls[1];
	struct diff_box box;
	size_t nstack = 0;
	uint32_t oldlen, newlen;
	long splitold, splitnew;

	/* A stack, not recursion: a hostile text cannot exhaust the C stack */
	diff_push(work, &nstack, 0, ncand[0], 0, ncand[1]);
	while (nstack > 0) {
		box = work->stack[--nstack];

		/* Lines equal at either end match */
		while (box.lo1 < box.hi1 && box.lo2 < box.hi2 &&
		    oldcls[box.lo1] == newcls[box.lo2]) {
			box.lo1++;
			box.lo2++;
		}
		while (box.lo1 < box.hi1 && box.lo2 < box.hi2 &&
		    oldcls[box.hi1 - 1] == newcls[box.hi2 - 1]) {
			box.hi1--;
			box.hi2--;
		}
		oldlen = box.hi1 - box.lo1;
		newlen = box.hi2 - box.lo2;
		if (oldlen == 0 || newlen == 0) {
			diff_mark(res, &box);
			continue;
		}
		if (oldlen + newlen >= DIFF_ANCHOR_MIN && diff_anchor(work,
		    &box, &nstack))
			continue;
		diff_bisect(work, oldcls + box.lo1, oldlen, newcls + box.lo2,
		    newlen, &splitold, &splitnew);
		if (!(splitold == 0 && splitnew == 0) && !(splitold == oldlen &&
		    splitnew == newlen)) {
			diff_push(work, &nstack, box.lo1 + splitold, box.hi1,
			    box.lo2 + splitnew, box.hi2);
			diff_push(work, &nstack, box.lo1, box.lo1 + splitold,
			    box.lo2,
			    box.lo2 + splitnew);
		} else if (oldlen >= 2 && newlen >= 2) {
			/* No progress either way: split it down the middle */
			diff_push(work, &nstack, box.lo1 + (oldlen / 2),
			    box.hi1, box.lo2 + (newlen / 2), box.hi2);
			diff_push(work, &nstack, box.lo1,
			    box.lo1 + (oldlen / 2), box.lo2,
			    box.lo2 + (newlen / 2));
		} else
			diff_mark(res, &box);
	}
}

static bool
diff_blank(const struct diff_side *side, long line)
{
	const char *text = side->data + side->off[line];
	size_t len = diff_len(side, line);

	for (size_t i = 0; i < len; i++)
		if (text[i] != ' ' && text[i] != '\t' && text[i] != '\r' &&
		    text[i] != '\n' && text[i] != '\f' && text[i] != '\v')
			return (false);
	return (true);
}

/*
 * Move a run of changed lines [*start, *end) of side, facing the gap at
 * *gap of other, to the lowest place it can equally go, or the lowest that
 * ends on a blank line
 * Inspired by GNU git, xdl_change_compact() in xdiff/xdiffi.c:
 * https://github.com/git/git/blob/master/xdiff/xdiffi.c
 */
static void
diff_slide_run(struct diff_side *side, struct diff_side *other, long *start,
    long *end,
    long *gap)
{
	long down = 0, best;

	/* Up as far as it goes */
	while (*start > 0 && !side->changed[*start - 1] && *gap > 0 &&
	    !other->changed[*gap - 1] && diff_lines_equal(side, *start - 1,
	    side, *end - 1)) {
		side->changed[--*start] = true;
		side->changed[--*end] = false;
		(*gap)--;
	}

	/* How far down it could go from there */
	while (*end + down < side->nlines && !side->changed[*end + down] &&
	    *gap + down < other->nlines && !other->changed[*gap + down] &&
	    diff_lines_equal(side, *start + down, side, *end + down))
		down++;

	best = down;
	for (long t = down; t >= 0; t--)
		if (diff_blank(side, *end - 1 + t)) {
			best = t;
			break;
		}
	for (long t = 0; t < best; t++) {
		side->changed[(*start)++] = false;
		side->changed[(*end)++] = true;
	}
	*gap += best;
}

/*
 * Place each pure insertion or deletion where diff_slide_run says
 * Inspired by GNU git, xdl_change_compact() in xdiff/xdiffi.c:
 * https://github.com/git/git/blob/master/xdiff/xdiffi.c
 */
static void
diff_slide(struct diff_result *res)
{
	struct diff_side *old = &res->old, *new = &res->new;
	long oldline = 0, newline = 0, i0, j0;

	while (oldline < old->nlines || newline < new->nlines) {
		if (!old->changed[oldline] && !new->changed[newline]) {
			if (oldline >= old->nlines || newline >= new->nlines)
				diff_bug("unchanged lines run out unevenly");
			oldline++;
			newline++;
			continue;
		}
		i0 = oldline;
		j0 = newline;
		while (oldline < old->nlines && old->changed[oldline])
			oldline++;
		while (newline < new->nlines && new->changed[newline])
			newline++;
		if (i0 == oldline)
			diff_slide_run(new, old, &j0, &newline, &oldline);
		else if (j0 == newline)
			diff_slide_run(old, new, &i0, &oldline, &newline);
	}
}

/*
 * Diff oldtext, oldlen bytes, against newtext. On return each side's changed
 * array says which of its lines were removed or added. res must be zeroed
 * before the first call and may be reused. Return false if a text is longer
 * than DIFF_MAX_SIZE.
 */
bool
diff_texts(struct diff_result *res, const char *oldtext, size_t oldlen,
    const char *newtext, size_t newlen)
{
	size_t ncand[2];
	long pre, suf;

	if (oldlen > DIFF_MAX_SIZE || newlen > DIFF_MAX_SIZE)
		return (false);
	/* An absent text is an empty one */
	if (oldtext == NULL || oldlen == 0)
		oldtext = "";
	if (newtext == NULL || newlen == 0)
		newtext = "";
	if (res->work == NULL) {
		res->work = calloc(1, sizeof(*res->work));
		if (res->work == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			exit(ENOMEM);
		}
		arc4random_buf(res->work->key, sizeof(res->work->key));
	}

	diff_index(&res->old, oldtext, oldlen);
	diff_index(&res->new, newtext, newlen);
	diff_trim(&res->old, &res->new, &pre, &suf);
	diff_classify(res, pre, suf);
	diff_candidates(res, pre, suf, ncand);
	diff_search(res, ncand);
	diff_slide(res);
	return (true);
}

static void
diff_side_free(struct diff_side *side)
{
	free(side->off);
	free(side->chgbase);
}

void
diff_free(struct diff_result *res)
{
	struct diff_work *work = res->work;

	diff_side_free(&res->old);
	diff_side_free(&res->new);
	if (work != NULL) {
		free(work->classes);
		free(work->slots);
		for (int s = 0; s < 2; s++) {
			free(work->mcls[s]);
			free(work->cls[s]);
			free(work->line[s]);
		}
		free(work->boxcount);
		free(work->anchors);
		free(work->tails);
		free(work->v1);
		free(work->v2);
		free(work->stack);
		free(work);
	}
	memset(res, 0, sizeof(*res));
}

/*
 * The line git shows after @@ if line is one: one starting with a letter,
 * '_' or '$', cut to DIFF_FUNC_MAX bytes and stripped of trailing spaces
 * Inspired by GNU git, def_ff() in xdiff/xemit.c:
 * https://github.com/git/git/blob/master/xdiff/xemit.c
 */
static bool
diff_func_line(const struct diff_side *side, long line, struct diff_hunk *hunk)
{
	const char *text = side->data + side->off[line];
	size_t len = diff_len(side, line);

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
 * Group the changes into hunks with context lines around them: changes
 * closer than twice the context share a hunk. The caller frees hunks.
 * Return how many there are.
 * Inspired by GNU git, xdl_get_hunk() in xdiff/xemit.c:
 * https://github.com/git/git/blob/master/xdiff/xemit.c
 */
size_t
diff_hunks(const struct diff_result *res, long context,
    struct diff_hunk **hunks)
{
	const struct diff_side *old = &res->old, *new = &res->new;
	struct diff_hunk *out = NULL, *hunk = NULL;
	size_t nhunks = 0, cap = 0, funclen = 0;
	long oldline = 0, newline = 0, end1 = 0, end2 = 0, lctx, searched = -1;
	const char *func = NULL;

	/* More context than lines changes nothing, and cannot overflow */
	if (context < 0)
		context = 0;
	if (context > old->nlines + new->nlines)
		context = old->nlines + new->nlines;

	while (oldline < old->nlines || newline < new->nlines) {
		if (!old->changed[oldline] && !new->changed[newline]) {
			if (oldline >= old->nlines || newline >= new->nlines)
				diff_bug("unchanged lines run out unevenly");
			oldline++;
			newline++;
			continue;
		}

		/* Join the open hunk if close enough, else start one */
		if (hunk == NULL || oldline - end1 > 2 * context) {
			DIFF_RESERVE(out, cap, nhunks + 1);
			hunk = &out[nhunks++];
			hunk->old_start = oldline - context > 0 ?
			    oldline - context : 0;
			hunk->new_start = newline - context > 0 ?
			    newline - context : 0;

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
		}
		while (oldline < old->nlines && old->changed[oldline])
			oldline++;
		while (newline < new->nlines && new->changed[newline])
			newline++;
		end1 = oldline;
		end2 = newline;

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
	*len = diff_len(side, line);
	return (*len > 0 && (*text)[*len - 1] == '\n');
}

/*
 * Whether git calls the text binary: a NUL in its first bytes
 * Inspired by GNU git, buffer_is_binary() in xdiff-interface.c:
 * https://github.com/git/git/blob/master/xdiff-interface.c
 */
bool
diff_is_binary(const char *data, size_t size)
{
	return (memchr(data, '\0', MIN(size, DIFF_BINARY_CHECK)) != NULL);
}
