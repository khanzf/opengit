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
 * Refs: loose, packed and symbolic, read as git reads them. Also turns
 * the names git accepts for an object into its full object ID: a full or
 * short object ID, or a ref.
 */

#include <sys/stat.h>
#include <dirent.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "zlib-handler.h"
#include "common.h"
#include "loose.h"
#include "pack.h"
#include "ref.h"

/* Shortest short object ID git accepts */
#define REF_MIN_ABBREV		4
/* git's default abbreviation for small repositories */
#define REF_DEFAULT_ABBREV	7
/* Symbolic refs followed before giving up, as git does */
#define REF_SYMREF_MAXDEPTH	5
/* Largest packed-refs read, far above what a clone can write */
#define REF_PACKED_MAX		(1L << 30)

#define REF_ISSYMREF	0x01
#define REF_ISBROKEN	0x02

/* Objects whose names share a prefix, 20 bytes each */
struct ref_matches {
	unsigned char	*shas;
	size_t		 n;
	size_t		 cap;
};

static char *ref_packed;	/* packed-refs, NUL-terminated */
static bool ref_packed_read;

/* Copy 40 hexadecimal digits of str, in either case, to sha in lowercase */
static bool
ref_parse_hex(const char *str, char *sha)
{
	for (int i = 0; i < HASH_SIZE; i++) {
		if (!isxdigit((unsigned char)str[i]))
			return (false);
		sha[i] = tolower((unsigned char)str[i]);
	}
	sha[HASH_SIZE] = '\0';
	return (true);
}

/* Whether name is a valid ref name, a one-level name included, as in git */
static bool
ref_refname_valid(const char *name)
{
	char full[PATH_MAX];

	if (strncmp(name, "refs/", 5) == 0)
		return (common_ref_name_valid(name));
	/* Checked as if under refs/, which applies the same rules */
	if (strcmp(name, "@") == 0 ||
	    snprintf(full, sizeof(full), "refs/%s", name) >= (int)sizeof(full))
		return (false);
	return (common_ref_name_valid(full));
}

/* Read packed-refs once, if there is one */
static void
ref_read_packed(void)
{
	char path[PATH_MAX];
	struct stat sb;
	size_t off = 0;
	ssize_t nread;
	int fd;

	ref_packed_read = true;
	snprintf(path, sizeof(path), "%s/packed-refs", dotgitpath);
	fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd == -1)
		return;
	if (fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode)) {
		close(fd);
		return;
	}
	if (sb.st_size > REF_PACKED_MAX) {
		fprintf(stderr, "fatal: %s is too large\n", path);
		exit(128);
	}
	ref_packed = malloc(sb.st_size + 1);
	if (ref_packed == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	while (off < (size_t)sb.st_size) {
		nread = read(fd, ref_packed + off, sb.st_size - off);
		if (nread <= 0)
			break;
		off += nread;
	}
	ref_packed[off] = '\0';
	close(fd);
}

/* Find name in packed-refs. '#' and '^' lines never match */
static bool
ref_packed_ref(const char *name, char *sha)
{
	size_t nlen = strlen(name);
	const char *line, *end;

	if (!ref_packed_read)
		ref_read_packed();
	if (ref_packed == NULL)
		return (false);
	/* Lines are "<sha> <name>" */
	for (line = ref_packed; *line != '\0'; line = *end ? end + 1 : end) {
		end = strchr(line, '\n');
		if (end == NULL)
			end = line + strlen(line);
		if ((size_t)(end - line) == HASH_SIZE + 1 + nlen &&
		    line[HASH_SIZE] == ' ' &&
		    memcmp(line + HASH_SIZE + 1, name, nlen) == 0 &&
		    ref_parse_hex(line, sha))
			return (true);
	}
	return (false);
}

/*
 * Resolve the ref name to sha, following symbolic refs, as git does. Set
 * REF_ISSYMREF or REF_ISBROKEN in *flags for git's warnings.
 */
static bool
ref_read_ref(const char *name, char *sha, int *flags)
{
	char path[PATH_MAX], target[PATH_MAX], buf[4096];
	struct stat sb;
	const char *p;
	ssize_t nread;
	size_t len;
	int fd;

	*flags = 0;
	strlcpy(target, name, sizeof(target));
	for (int depth = 0; depth < REF_SYMREF_MAXDEPTH; depth++) {
		/* The name becomes a path, so it must be a valid ref name */
		if (!ref_refname_valid(target) ||
		    snprintf(path, sizeof(path), "%s/%s", dotgitpath,
		    target) >= (int)sizeof(path))
			return (false);

		/* Without a loose ref, packed-refs may have it */
		if (lstat(path, &sb) == -1 || S_ISDIR(sb.st_mode))
			return (ref_packed_ref(target, sha));

		/* Old symbolic refs are symlinks, only followed into refs/ */
		if (S_ISLNK(sb.st_mode)) {
			nread = readlink(path, buf, sizeof(buf) - 1);
			if (nread <= 0) {
				*flags |= REF_ISBROKEN;
				return (false);
			}
			buf[nread] = '\0';
			if (strncmp(buf, "refs/", 5) != 0) {
				*flags |= REF_ISBROKEN;
				return (false);
			}
			*flags |= REF_ISSYMREF;
			strlcpy(target, buf, sizeof(target));
			continue;
		}

		fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
		if (fd == -1 || fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode)) {
			if (fd != -1)
				close(fd);
			*flags |= REF_ISBROKEN;
			return (false);
		}
		nread = read(fd, buf, sizeof(buf) - 1);
		close(fd);
		if (nread < 0) {
			*flags |= REF_ISBROKEN;
			return (false);
		}
		buf[nread] = '\0';

		/* "ref: <name>" names another ref */
		if (strncmp(buf, "ref:", 4) == 0) {
			for (p = buf + 4; isspace((unsigned char)*p); p++)
				;
			len = strlen(p);
			while (len > 0 && isspace((unsigned char)p[len - 1]))
				len--;
			*flags |= REF_ISSYMREF;
			if (len >= sizeof(target))
				return (false);
			memcpy(target, p, len);
			target[len] = '\0';
			continue;
		}

		/* Else 40 hexadecimal digits, then the end or whitespace */
		if (ref_parse_hex(buf, sha) && (buf[HASH_SIZE] == '\0' ||
		    isspace((unsigned char)buf[HASH_SIZE])))
			return (true);
		*flags |= REF_ISBROKEN;
		return (false);
	}
	/* Too deep, most likely a loop */
	return (false);
}

/* Try name with each of git's rules in order. Return how many refs match */
static int
ref_dwim_ref(const char *name, char *sha)
{
	static const struct {
		const char	*pre;
		const char	*post;
	} rules[] = {
		{ "", "" },
		{ "refs/", "" },
		{ "refs/tags/", "" },
		{ "refs/heads/", "" },
		{ "refs/remotes/", "" },
		{ "refs/remotes/", "/HEAD" },
	};
	char full[PATH_MAX], found[HASH_SIZE + 1];
	int count = 0, flags;

	for (size_t i = 0; i < sizeof(rules) / sizeof(rules[0]); i++) {
		if (snprintf(full, sizeof(full), "%s%s%s", rules[i].pre, name,
		    rules[i].post) >= (int)sizeof(full))
			continue;
		if (ref_read_ref(full, found, &flags)) {
			/* The first match wins */
			if (count++ == 0)
				strlcpy(sha, found, HASH_SIZE + 1);
		} else if ((flags & REF_ISSYMREF) && strcmp(full, "HEAD") != 0)
			fprintf(stderr, "warning: ignoring dangling symref "
			    "%s\n", full);
		else if ((flags & REF_ISBROKEN) && strchr(full, '/') != NULL)
			fprintf(stderr, "warning: ignoring broken ref %s\n",
			    full);
	}
	return (count);
}

static void
ref_add_match(const unsigned char *sha, void *arg)
{
	struct ref_matches *matches = arg;
	unsigned char *grown;

	if (matches->n == matches->cap) {
		matches->cap = matches->cap > 0 ? matches->cap * 2 : 16;
		grown = reallocarray(matches->shas, matches->cap,
		    HASH_BIN_SIZE);
		if (grown == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			exit(ENOMEM);
		}
		matches->shas = grown;
	}
	memcpy(matches->shas + matches->n * HASH_BIN_SIZE, sha, HASH_BIN_SIZE);
	matches->n++;
}

static int
ref_sha_cmp(const void *first, const void *second)
{
	return (memcmp(first, second, HASH_BIN_SIZE));
}

/* Find every object whose name starts with hex, each once and sorted */
static void
ref_find_prefix(const char *hex, size_t len, struct ref_matches *matches)
{
	size_t nfound = 0;

	matches->n = 0;
	loose_find_prefix(hex, len, ref_add_match, matches);
	pack_find_prefix(hex, len, ref_add_match, matches);

	/* An object may be both loose and packed, or in two packs */
	qsort(matches->shas, matches->n, HASH_BIN_SIZE, ref_sha_cmp);
	for (size_t i = 0; i < matches->n; i++)
		if (nfound == 0 ||
		    memcmp(matches->shas + (nfound - 1) * HASH_BIN_SIZE,
		    matches->shas + i * HASH_BIN_SIZE, HASH_BIN_SIZE) != 0)
			memmove(matches->shas + nfound++ * HASH_BIN_SIZE, matches->shas + i * HASH_BIN_SIZE, HASH_BIN_SIZE);
	matches->n = nfound;
}

/* Lowercase name into hex if it can be a short object ID */
static bool
ref_short_hex(const char *name, size_t len, char *hex)
{
	if (len < REF_MIN_ABBREV || len >= HASH_SIZE)
		return (false);
	for (size_t i = 0; i < len; i++) {
		if (!isxdigit((unsigned char)name[i]))
			return (false);
		hex[i] = tolower((unsigned char)name[i]);
	}
	hex[len] = '\0';
	return (true);
}

/* git's default abbreviation, from the number of packed objects */
static int
ref_default_abbrev(void)
{
	unsigned long count = pack_count_objects();
	int msb = 0, len;

	while (count >>= 1)
		msb++;
	/* About 2^n objects expect a collision at 2^(n/2), 4 bits a digit */
	len = (msb + 1 + 1) / 2;
	return (len < REF_DEFAULT_ABBREV ? REF_DEFAULT_ABBREV : len);
}

/* Return the shortest unique abbreviation of sha, at least min long */
static int
ref_abbrev_len(const unsigned char *sha, int min)
{
	struct ref_matches matches = { NULL, 0, 0 };
	char hex[HASH_SIZE + 1];
	int len;

	sha_bin_to_str((uint8_t *)sha, hex);
	hex[HASH_SIZE] = '\0';
	for (len = min; len < HASH_SIZE; len++) {
		ref_find_prefix(hex, len, &matches);
		if (matches.n <= 1)
			break;
	}
	free(matches.shas);
	return (len);
}

/* The type of object hex, OBJ_UNKNOWN if it cannot be read */
int
ref_object_type(const char *hex)
{
	uint8_t type = OBJ_UNKNOWN;

	CONTENT_HANDLER((char *)hex, get_type_loose_cb, get_type_pack_cb, &type);
	return (type);
}

/* Read an object without a loose object's header, NUL-terminated */
char *
ref_object_content(const char *hex, size_t *size)
{
	struct decompressed_object dobj = { NULL, 0, 0 };
	struct loosearg loosearg;
	size_t hdr = 0;
	char *content;

	if (loose_content_handler((char *)hex, buffer_cb, &dobj))
		pack_content_handler((char *)hex, pack_buffer_cb, &dobj);
	else
		hdr = loose_get_headers(dobj.data, dobj.size, &loosearg);
	*size = dobj.size - hdr;
	content = malloc(*size + 1);
	if (content == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	memcpy(content, (char *)dobj.data + hdr, *size);
	content[*size] = '\0';
	free(dobj.data);
	return (content);
}

/* Format when as YYYY-MM-DD in zone tz such as "-0500", git's short date */
static void
ref_short_date(time_t when, const char *tz, char *buf, size_t bufsize)
{
	long tzval = tz != NULL ? strtol(tz, NULL, 10) : 0, off;
	struct tm tm;

	off = (labs(tzval) / 100) * 3600 + (labs(tzval) % 100) * 60;
	when += tzval < 0 ? -off : off;
	if (gmtime_r(&when, &tm) == NULL ||
	    strftime(buf, bufsize, "%Y-%m-%d", &tm) == 0)
		buf[0] = '\0';
}

/* Whether a message line holds only whitespace */
static bool
ref_blank(const char *str)
{
	for (; *str != '\0'; str++)
		if (!isspace((unsigned char)*str))
			return (false);
	return (true);
}

/* A commit's hint: "commit <author date> - <subject>", as git prints it */
static char *
ref_describe_commit(char *hex)
{
	struct commitcontent cc;
	char date[32], *content, *desc, *subject = NULL, *grown;
	const char *line;
	size_t size, slen = 0, len;
	int i = 0;

	content = ref_object_content(hex, &size);
	parse_commitcontent(&cc, content, size);
	free(content);

	/* The subject is the first paragraph, its lines joined by spaces */
	while (i < cc.lines && ref_blank(cc.message[i]))
		i++;
	for (; i < cc.lines && !ref_blank(cc.message[i]); i++) {
		line = cc.message[i];
		len = strlen(line);
		while (len > 0 && isspace((unsigned char)line[len - 1]))
			len--;
		grown = realloc(subject, slen + len + 2);
		if (grown == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			exit(ENOMEM);
		}
		subject = grown;
		if (slen > 0)
			subject[slen++] = ' ';
		memcpy(subject + slen, line, len);
		slen += len;
		subject[slen] = '\0';
	}

	ref_short_date(cc.author_time, cc.author_tz, date, sizeof(date));
	if (asprintf(&desc, "commit %s - %s", date,
	    subject != NULL ? subject : "") == -1) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	free(subject);
	free_commitcontent(&cc);
	return (desc);
}

/*
 * A tag's hint: "tag <tagger date> - <name>", the date in UTC as git
 * prints it. A tag git cannot parse is just "tag".
 */
static char *
ref_describe_tag(char *hex)
{
	char date[32], *content, *desc, *name, *nl, *cursor;
	time_t when = 0;
	size_t size;

	content = ref_object_content(hex, &size);
	cursor = content;
	/* "object", "type" and "tag" lines come first, in that order */
	if (strncmp(cursor, "object ", 7) != 0 || (cursor = strchr(cursor,
	    '\n')) == NULL ||
	    strncmp(++cursor, "type ", 5) != 0 || (cursor = strchr(cursor,
	    '\n')) == NULL ||
	    strncmp(++cursor, "tag ", 4) != 0 || (nl = strchr(cursor,
	    '\n')) == NULL) {
		free(content);
		return (strdup("tag"));
	}
	name = cursor + 4;
	*nl = '\0';
	cursor = nl + 1;
	/* The date follows the tagger's first '>' */
	if (strncmp(cursor, "tagger ", 7) == 0 && (nl = strchr(cursor,
	    '\n')) != NULL) {
		*nl = '\0';
		if ((cursor = strchr(cursor, '>')) != NULL)
			when = strtoll(cursor + 1, NULL, 10);
	}
	ref_short_date(when, NULL, date, sizeof(date));
	if (asprintf(&desc, "tag %s - %s", date, name) == -1) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	free(content);
	return (desc);
}

struct ref_candidate {
	unsigned char	 sha[HASH_BIN_SIZE];
	int		 type;
};

/* git lists tags, then commits, trees and blobs, each sorted by name */
static int
ref_candidate_cmp(const void *first, const void *second)
{
	const struct ref_candidate *left = first, *right = second;

	if (left->type != right->type)
		return (left->type % 4 < right->type % 4 ? -1 : 1);
	return (memcmp(left->sha, right->sha, HASH_BIN_SIZE));
}

/* Print git's error for an ambiguous short object ID, with its candidates */
static void
ref_print_ambiguous(const char *hex, struct ref_matches *matches)
{
	struct ref_candidate *cand;
	char sha[HASH_SIZE + 1], *desc;
	int min;

	cand = reallocarray(NULL, matches->n, sizeof(*cand));
	if (cand == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	for (size_t i = 0; i < matches->n; i++) {
		memcpy(cand[i].sha, matches->shas + i * HASH_BIN_SIZE,
		    HASH_BIN_SIZE);
		sha_bin_to_str(cand[i].sha, sha);
		sha[HASH_SIZE] = '\0';
		cand[i].type = ref_object_type(sha);
	}
	qsort(cand, matches->n, sizeof(*cand), ref_candidate_cmp);

	fprintf(stderr, "error: short object ID %s is ambiguous\n", hex);
	fprintf(stderr, "hint: The candidates are:\n");
	min = ref_default_abbrev();
	for (size_t i = 0; i < matches->n; i++) {
		sha_bin_to_str(cand[i].sha, sha);
		sha[HASH_SIZE] = '\0';
		switch (cand[i].type) {
		case OBJ_COMMIT:
			desc = ref_describe_commit(sha);
			break;
		case OBJ_TAG:
			desc = ref_describe_tag(sha);
			break;
		case OBJ_TREE:
			desc = strdup("tree");
			break;
		case OBJ_BLOB:
			desc = strdup("blob");
			break;
		default:
			desc = strdup("[bad object]");
		}
		if (desc == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			exit(ENOMEM);
		}
		fprintf(stderr, "hint:   %.*s %s\n", ref_abbrev_len(cand[i].sha,
		    min), sha, desc);
		free(desc);
	}
	free(cand);
}

/*
 * Resolve name as a short object ID. With verbose, an ambiguous one
 * prints git's error and its candidates.
 */
static bool
ref_short(const char *name, char *sha, bool verbose)
{
	struct ref_matches matches = { NULL, 0, 0 };
	char hex[HASH_SIZE + 1];
	bool found = false;

	if (!ref_short_hex(name, strlen(name), hex))
		return (false);
	ref_find_prefix(hex, strlen(hex), &matches);
	if (matches.n == 1) {
		sha_bin_to_str(matches.shas, sha);
		sha[HASH_SIZE] = '\0';
		found = true;
	} else if (matches.n > 1 && verbose)
		ref_print_ambiguous(hex, &matches);
	free(matches.shas);
	return (found);
}

/* Whether the object with the full object ID sha exists, loose or packed */
bool
ref_object_exists(const char *sha)
{
	return (loose_object_exists(sha) || pack_object_exists(sha));
}

/*
 * Resolve name, a full or short object ID or a ref, to a full object ID
 * in sha, as git does. Print git's warnings, return false if no object
 * has that name. A full object ID is not checked to exist.
 */
bool
ref_resolve(const char *name, char *sha)
{
	char other[HASH_SIZE + 1];
	int refs;

	/* A full object ID wins, with a warning if a ref has its name */
	if (strlen(name) == HASH_SIZE && ref_parse_hex(name, sha)) {
		if (ref_dwim_ref(name, other) > 0)
			fprintf(stderr, "warning: refname '%s' is ambiguous.\n",
			    name);
		return (true);
	}

	/* Then refs, with a warning if the name also means something else */
	refs = ref_dwim_ref(name, sha);
	if (refs > 0) {
		if (refs > 1 || ref_short(name, other, false))
			fprintf(stderr, "warning: refname '%s' is ambiguous.\n",
			    name);
		return (true);
	}

	return (ref_short(name, sha, true));
}

/* Resolve the ref name, following symbolic refs, to sha */
bool
ref_read(const char *name, char *sha)
{
	int flags;

	return (ref_read_ref(name, sha, &flags));
}

/* If the ref name is symbolic, "ref: <target>", copy its target */
bool
ref_read_symref(const char *name, char *target, size_t size)
{
	char path[PATH_MAX], buf[4096];
	const char *p;
	ssize_t nread;
	size_t len;
	int fd;

	if (!ref_refname_valid(name) || snprintf(path, sizeof(path), "%s/%s",
	    dotgitpath, name) >= (int)sizeof(path))
		return (false);
	fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (fd == -1)
		return (false);
	nread = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (nread < 4 || strncmp(buf, "ref:", 4) != 0)
		return (false);
	buf[nread] = '\0';
	for (p = buf + 4; isspace((unsigned char)*p); p++)
		;
	len = strlen(p);
	while (len > 0 && isspace((unsigned char)p[len - 1]))
		len--;
	if (len == 0 || len >= size)
		return (false);
	memcpy(target, p, len);
	target[len] = '\0';
	return (true);
}

/* Whether name is HEAD or a pseudo-ref such as ORIG_HEAD: capitals and '_' */
static bool
ref_pseudo_name(const char *name)
{
	size_t len = strlen(name);

	if (len < 4 || strcmp(name + len - 4, "HEAD") != 0)
		return (false);
	for (const char *p = name; *p != '\0'; p++)
		if ((*p < 'A' || *p > 'Z') && *p != '_')
			return (false);
	return (true);
}

/*
 * Write content as the ref name, as git does: to <name>.lock, then renamed
 * into place. Print git's error and return false if it cannot be written.
 */
static bool
ref_write_file(const char *name, const char *content)
{
	char path[PATH_MAX], lock[PATH_MAX];
	size_t base, len = strlen(content);
	struct stat sb;
	char *slash;
	int fd;

	if (((strncmp(name, "refs/", 5) != 0 || !common_ref_name_valid(name)) &&
	    !ref_pseudo_name(name)) ||
	    snprintf(path, sizeof(path), "%s/%s", dotgitpath, name) >=
	    (int)sizeof(path) ||
	    snprintf(lock, sizeof(lock), "%s.lock", path) >= (int)sizeof(lock)) {
		fprintf(stderr, "error: cannot lock ref '%s': invalid name\n",
		    name);
		return (false);
	}

	/* Names may contain '/': each directory under .git must be a real one */
	base = strlen(dotgitpath) + 1;
	for (slash = strchr(path + base, '/'); slash != NULL;
	    slash = strchr(slash + 1, '/')) {
		*slash = '\0';
		if (mkdir(path, 0777) != 0 && (errno != EEXIST ||
		    lstat(path, &sb) != 0 || !S_ISDIR(sb.st_mode))) {
			fprintf(stderr, "error: cannot lock ref '%s': unable to "
			    "create directory for '%s'\n", name, lock);
			return (false);
		}
		*slash = '/';
	}

	fd = open(lock, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
	    0666);
	if (fd == -1) {
		if (errno == EEXIST)
			fprintf(stderr, "error: cannot lock ref '%s': Unable to "
			    "create '%s': File exists.\n\nAnother git process "
			    "seems to be running in this repository, or the lock "
			    "file may be stale\n", name, lock);
		else
			fprintf(stderr, "error: cannot lock ref '%s': Unable to "
			    "create '%s': %s\n", name, lock, strerror(errno));
		return (false);
	}
	if (write(fd, content, len) != (ssize_t)len || close(fd) != 0) {
		fprintf(stderr, "error: cannot update ref '%s': %s\n", name,
		    strerror(errno));
		unlink(lock);
		return (false);
	}
	if (rename(lock, path) != 0) {
		fprintf(stderr, "error: cannot update ref '%s': %s\n", name,
		    strerror(errno));
		unlink(lock);
		return (false);
	}
	return (true);
}

/* Set the ref name, under refs/, to sha */
bool
ref_write(const char *name, const char *sha)
{
	char content[HASH_SIZE + 2];

	if (!common_sha_hex_valid(sha))
		return (false);
	snprintf(content, sizeof(content), "%s\n", sha);
	return (ref_write_file(name, content));
}

/* Make the ref name, under refs/, a symbolic ref to target */
bool
ref_write_symref(const char *name, const char *target)
{
	char content[PATH_MAX];

	if (strncmp(target, "refs/", 5) != 0 || !common_ref_name_valid(target) ||
	    snprintf(content, sizeof(content), "ref: %s\n", target) >=
	    (int)sizeof(content))
		return (false);
	return (ref_write_file(name, content));
}

/* Pass each loose ref under the directory path, named name, to cb */
static void
ref_foreach_loose(char *path, size_t plen, char *name, size_t nlen,
    ref_foreach_cb cb, void *arg)
{
	char sha[HASH_SIZE + 1];
	struct dirent *de;
	struct stat sb;
	size_t len;
	DIR *dirp;

	dirp = opendir(path);
	if (dirp == NULL)
		return;
	while ((de = readdir(dirp)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		len = strlen(de->d_name);
		if (plen + 1 + len >= PATH_MAX || nlen + 1 + len >= PATH_MAX)
			continue;
		snprintf(path + plen, PATH_MAX - plen, "/%s", de->d_name);
		snprintf(name + nlen, PATH_MAX - nlen, "/%s", de->d_name);
		if (lstat(path, &sb) == 0 && S_ISDIR(sb.st_mode))
			ref_foreach_loose(path, plen + 1 + len, name,
			    nlen + 1 + len, cb, arg);
		else if (ref_refname_valid(name) && ref_read(name, sha))
			cb(name, sha, arg);
	}
	path[plen] = '\0';
	name[nlen] = '\0';
	closedir(dirp);
}

/* Pass every ref under refs/ to cb: loose ones, then packed ones */
void
ref_foreach(ref_foreach_cb cb, void *arg)
{
	char path[PATH_MAX], name[PATH_MAX], sha[HASH_SIZE + 1];
	const char *line, *end;
	struct stat sb;
	size_t len;

	snprintf(path, sizeof(path), "%s/refs", dotgitpath);
	strlcpy(name, "refs", sizeof(name));
	ref_foreach_loose(path, strlen(path), name, strlen(name), cb, arg);

	if (!ref_packed_read)
		ref_read_packed();
	if (ref_packed == NULL)
		return;
	/* Lines are "<sha> <name>". A loose ref hides a packed one */
	for (line = ref_packed; *line != '\0'; line = *end ? end + 1 : end) {
		end = strchr(line, '\n');
		if (end == NULL)
			end = line + strlen(line);
		len = end - line;
		if (len <= HASH_SIZE + 1 || len - HASH_SIZE - 1 >= sizeof(name) ||
		    line[HASH_SIZE] != ' ' || !ref_parse_hex(line, sha))
			continue;
		memcpy(name, line + HASH_SIZE + 1, len - HASH_SIZE - 1);
		name[len - HASH_SIZE - 1] = '\0';
		if (!ref_refname_valid(name) ||
		    snprintf(path, sizeof(path), "%s/%s", dotgitpath, name) >=
		    (int)sizeof(path) || lstat(path, &sb) == 0)
			continue;
		cb(name, sha, arg);
	}
}

/* Length of git's unique abbreviation of the object ID sha */
int
ref_abbrev(const char *sha)
{
	static int min = 0;
	uint8_t bin[HASH_BIN_SIZE];

	if (min == 0)
		min = ref_default_abbrev();
	sha_str_to_bin_network((char *)sha, bin);
	return (ref_abbrev_len(bin, min));
}
