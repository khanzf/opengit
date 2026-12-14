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


#include <sys/types.h>
#include <sys/queue.h>
#include <sys/tree.h>
#include <netinet/in.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <locale.h>
#include <stdio.h>
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <getopt.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <wchar.h>
#include "lib/zlib-handler.h"
#include "lib/common.h"
#include "lib/loose.h"
#include "lib/pack.h"
#include "lib/ini.h"
#include "log.h"
#include "ogit.h"

/* -n <n>, --max-count=<n> or -<n>; negative means no limit, as in git */
static long limit = -1;

#define OPT_NO_COLOR	256

static struct option long_options[] =
{
	{"color", optional_argument, NULL, 'c'},
	{"no-color", no_argument, NULL, OPT_NO_COLOR},
	{"max-count", required_argument, NULL, 'n'},
	{NULL, 0, NULL, 0}
};

void
log_usage(int type)
{
	fprintf(stderr, "usage: git log [<options>] [<revision-range>] [[--] <path>...]\n");
	fprintf(stderr, "   or: git show [<options>] <object>...\n\n");
	fprintf(stderr, "    -q, --quiet           suppress diff output\n");
	fprintf(stderr, "    --source              show source\n");
	fprintf(stderr, "    --use-mailmap         Use mail map file\n");
	fprintf(stderr, "    --decorate-refs <pattern>\n");
	fprintf(stderr, "                          only decorate refs that match <pattern>\n");
	fprintf(stderr, "    --decorate-refs-exclude <pattern>\n");
	fprintf(stderr, "                          do not decorate refs that match <pattern>\n");
	fprintf(stderr, "    --decorate[=...]      decorate options\n");
	fprintf(stderr, "    -L <n,m:file>         Process line range n,m in file, counting from 1\n\n");
	exit(128);
}

/*
 * .mailmap support. git log applies the mailmap by default (log.mailmap),
 * so the author shown is the mapped one. Entries are kept as read; see
 * gitmailmap(5) for the four line forms.
 */
struct mailmap_entry {
	char	*old_name;	/* NULL: any name with old_email */
	char	*old_email;
	char	*new_name;	/* NULL: keep the commit's name */
	char	*new_email;	/* NULL: keep the commit's email */
};

static struct mailmap_entry *mailmap;
static int mailmap_count;

static char *
log_trimdup(const char *s, size_t len)
{
	while (len > 0 && isspace((unsigned char)*s)) {
		s++;
		len--;
	}
	while (len > 0 && isspace((unsigned char)s[len - 1]))
		len--;
	return (len > 0 ? strndup(s, len) : NULL);
}

/*
 * Parses "[name] <email>" at *p, advancing *p past the '>'.
 * Returns false if there is no <email>.
 */
static bool
log_mailmap_ident(const char **p, char **name, char **email, bool allow_empty)
{
	const char *left, *right;

	left = strchr(*p, '<');
	if (left == NULL)
		return (false);
	right = strchr(left + 1, '>');
	if (right == NULL)
		return (false);
	if (!allow_empty && right == left + 1)
		return (false);
	*name = log_trimdup(*p, left - *p);
	*email = strndup(left + 1, right - left - 1);
	*p = right + 1;
	return (true);
}

static struct mailmap_entry *
log_mailmap_find(const char *old_name, const char *old_email)
{
	for (int i = 0; i < mailmap_count; i++) {
		struct mailmap_entry *e = &mailmap[i];

		if (strcasecmp(e->old_email, old_email) != 0)
			continue;
		if (old_name == NULL && e->old_name == NULL)
			return (e);
		if (old_name != NULL && e->old_name != NULL &&
		    strcasecmp(e->old_name, old_name) == 0)
			return (e);
	}
	return (NULL);
}

static void
log_mailmap_add(char *new_name, char *new_email, char *old_name, char *old_email)
{
	struct mailmap_entry *e;

	/* "Name <email>" alone maps the name of that email */
	if (old_email == NULL) {
		old_email = new_email;
		new_email = NULL;
	}

	e = log_mailmap_find(old_name, old_email);
	if (e == NULL) {
		mailmap = realloc(mailmap, sizeof(*mailmap) * (mailmap_count + 1));
		if (mailmap == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			exit(ENOMEM);
		}
		e = &mailmap[mailmap_count++];
		e->old_name = old_name;
		e->old_email = old_email;
		e->new_name = NULL;
		e->new_email = NULL;
	} else {
		free(old_name);
		if (old_email != e->old_email)
			free(old_email);
	}
	/* Later lines for the same identity add to or override earlier ones */
	if (new_name) {
		free(e->new_name);
		e->new_name = new_name;
	}
	if (new_email) {
		free(e->new_email);
		e->new_email = new_email;
	}
}

/* Reads the .mailmap at the top of the work tree, if there is one */
static void
log_read_mailmap(void)
{
	char path[PATH_MAX];
	char line[2048];
	size_t len;
	FILE *fp;

	/* dotgitpath is <work tree>/.git */
	strlcpy(path, dotgitpath, sizeof(path));
	len = strlen(path);
	while (len > 0 && path[len - 1] == '/')
		path[--len] = '\0';
	if (len < 4 || strcmp(path + len - 4, ".git") != 0)
		return;		/* Bare repository: no work tree */
	path[len - 4] = '\0';
	strlcat(path, ".mailmap", sizeof(path));

	fp = fopen(path, "r");
	if (fp == NULL)
		return;
	while (fgets(line, sizeof(line), fp) != NULL) {
		char *name1 = NULL, *email1 = NULL, *name2 = NULL, *email2 = NULL;
		const char *p = line;

		line[strcspn(line, "\r\n")] = '\0';
		if (line[0] == '#')
			continue;
		if (!log_mailmap_ident(&p, &name1, &email1, false))
			continue;
		/* Optional second identity: the one found in commits */
		if (*p != '\0' && !log_mailmap_ident(&p, &name2, &email2, true)) {
			free(name2);
			name2 = NULL;
		}
		log_mailmap_add(name1, email1, name2, email2);
	}
	fclose(fp);
}

/* Maps *name and *email through the mailmap; the results are not to be freed */
static void
log_map_author(const char **name, const char **email)
{
	struct mailmap_entry *e;

	e = log_mailmap_find(*name, *email);
	if (e == NULL)
		e = log_mailmap_find(NULL, *email);
	if (e == NULL)
		return;
	if (e->new_email)
		*email = e->new_email;
	if (e->new_name)
		*name = e->new_name;
}

/*
 * Abbreviated object names, as in "Merge: 85debd7 a249cdc". Like git, the
 * minimum length grows with the number of packed objects (at least 7), and
 * a name is lengthened until no other object shares its prefix.
 */
static unsigned char *packed_shas;	/* Sorted, 20 bytes each */
static size_t npacked_shas;
static int abbrev_min = 7;

static int
log_sha_cmp(const void *a, const void *b)
{
	return (memcmp(a, b, 20));
}

static void
log_load_object_names(void)
{
	char packdir[PATH_MAX], path[PATH_MAX];
	struct dirent *de;
	unsigned long count = 0;
	uint32_t fan[256];
	int msb, len;
	DIR *d;

	snprintf(packdir, sizeof(packdir), "%s/objects/pack", dotgitpath);
	d = opendir(packdir);
	if (d == NULL)
		return;
	while ((de = readdir(d)) != NULL) {
		const char *ext = strrchr(de->d_name, '.');
		uint32_t n;
		FILE *fp;

		if (ext == NULL || strcmp(ext, ".idx") != 0)
			continue;
		snprintf(path, sizeof(path), "%s/%s", packdir, de->d_name);
		fp = fopen(path, "r");
		if (fp == NULL)
			continue;
		/* Version 2 index: header, fan-out table, then sorted names */
		if (fseek(fp, 8, SEEK_SET) != 0 ||
		    fread(fan, 4, 256, fp) != 256) {
			fclose(fp);
			continue;
		}
		n = ntohl(fan[255]);
		packed_shas = realloc(packed_shas, (npacked_shas + n) * 20);
		if (packed_shas == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			exit(ENOMEM);
		}
		if (fread(packed_shas + npacked_shas * 20, 20, n, fp) == n) {
			npacked_shas += n;
			count += n;
		}
		fclose(fp);
	}
	closedir(d);
	qsort(packed_shas, npacked_shas, 20, log_sha_cmp);

	/* git: about 2^len objects expect a collision at 2^(len/2) */
	for (msb = -1; count; count >>= 1)
		msb++;
	len = (msb + 1 + 1) / 2;
	abbrev_min = len < 7 ? 7 : len;
}

/* Number of leading hexadecimal digits two names have in common */
static int
log_common_hex(const unsigned char *a, const unsigned char *b)
{
	int i;

	for (i = 0; i < 20 && a[i] == b[i]; i++)
		;
	if (i == 20)
		return (40);
	return (i * 2 + ((a[i] >> 4) == (b[i] >> 4) ? 1 : 0));
}

static int
log_abbrev_len(const char *sha)
{
	char dir[PATH_MAX];
	unsigned char bin[20];
	struct dirent *de;
	size_t lo = 0, hi = npacked_shas;
	int common = 0, c;
	DIR *d;

	sha_str_to_bin_network((char *)sha, bin);

	/* Neighbours in the sorted list share the longest prefixes */
	while (lo < hi) {
		size_t mid = (lo + hi) / 2;

		if (memcmp(packed_shas + mid * 20, bin, 20) < 0)
			lo = mid + 1;
		else
			hi = mid;
	}
	for (size_t i = lo; i > 0; i--) {
		if (memcmp(packed_shas + (i - 1) * 20, bin, 20) != 0) {
			common = log_common_hex(packed_shas + (i - 1) * 20, bin);
			break;
		}
	}
	for (size_t i = lo; i < npacked_shas; i++) {
		if (memcmp(packed_shas + i * 20, bin, 20) != 0) {
			c = log_common_hex(packed_shas + i * 20, bin);
			if (c > common)
				common = c;
			break;
		}
	}

	/* Loose objects: objects/xx/<38 hex digits> */
	snprintf(dir, sizeof(dir), "%s/objects/%.2s", dotgitpath, sha);
	d = opendir(dir);
	if (d != NULL) {
		while ((de = readdir(d)) != NULL) {
			if (strlen(de->d_name) != HASH_SIZE - 2 ||
			    strcmp(de->d_name, sha + 2) == 0)
				continue;
			for (c = 0; c < HASH_SIZE - 2 &&
			    de->d_name[c] == sha[c + 2]; c++)
				;
			if (c + 2 > common)
				common = c + 2;
		}
		closedir(d);
	}

	c = common + 1;
	if (c < abbrev_min)
		c = abbrev_min;
	return (c > HASH_SIZE ? HASH_SIZE : c);
}

/*
 * Date in git's default format, in the author's own time zone:
 * "Fri Jan 19 04:26:13 2024 -0500"
 */
static void
log_format_date(time_t t, const char *tz, char *buf, size_t bufsize)
{
	static const char *wday[] = { "Sun", "Mon", "Tue", "Wed", "Thu",
	    "Fri", "Sat" };
	static const char *mon[] = { "Jan", "Feb", "Mar", "Apr", "May",
	    "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
	long tzval = 0, off;
	struct tm tm;
	time_t local;

	if (tz != NULL)
		tzval = strtol(tz, NULL, 10);	/* e.g. -0500 or +0530 */
	off = (labs(tzval) / 100) * 3600 + (labs(tzval) % 100) * 60;
	local = t + (tzval < 0 ? -off : off);
	gmtime_r(&local, &tm);

	snprintf(buf, bufsize, "%s %s %d %02d:%02d:%02d %d %c%04ld",
	    wday[tm.tm_wday], mon[tm.tm_mon], tm.tm_mday, tm.tm_hour,
	    tm.tm_min, tm.tm_sec, tm.tm_year + 1900,
	    tzval < 0 ? '-' : '+', labs(tzval));
}

/*
 * Display width of len bytes of UTF-8, or -1 if they are not valid UTF-8
 * or hold control characters (git then stops expanding tabs on the line).
 */
static int
log_utf8_width(const char *s, size_t len)
{
	mbstate_t mbs;
	int width = 0, w;
	wchar_t wc;
	size_t n;

	memset(&mbs, 0, sizeof(mbs));
	while (len > 0) {
		n = mbrtowc(&wc, s, len, &mbs);
		if (n == (size_t)-1 || n == (size_t)-2 || n == 0)
			return (-1);
		w = wcwidth(wc);
		if (w < 0)
			return (-1);
		width += w;
		s += n;
		len -= n;
	}
	return (width);
}

/* Writes a message line, tabs expanded to 8 columns as git log does */
static void
log_print_expanded(const char *line, size_t len)
{
	const char *tab;
	int width;

	while ((tab = memchr(line, '\t', len)) != NULL) {
		width = log_utf8_width(line, tab - line);
		if (width < 0)
			break;
		fwrite(line, 1, tab - line, stdout);
		printf("%*s", 8 - (width % 8), "");
		len -= tab + 1 - line;
		line = tab + 1;
	}
	fwrite(line, 1, len, stdout);
}

static size_t
log_rtrim_len(const char *s)
{
	size_t len = strlen(s);

	while (len > 0 && isspace((unsigned char)s[len - 1]))
		len--;
	return (len);
}

/*
 * The message as git log prints it: leading and trailing blank lines
 * dropped, trailing whitespace trimmed, every line indented by 4 spaces
 * (blank ones too), and nothing at all for an empty message.
 */
static void
log_print_message(struct commitcontent *commitcontent)
{
	int first, last;

	for (first = 0; first < commitcontent->lines &&
	    log_rtrim_len(commitcontent->message[first]) == 0; first++)
		;
	for (last = commitcontent->lines - 1; last >= first &&
	    log_rtrim_len(commitcontent->message[last]) == 0; last--)
		;
	if (first > last)
		return;

	printf("\n");
	for (int x = first; x <= last; x++) {
		printf("    ");
		log_print_expanded(commitcontent->message[x],
		    log_rtrim_len(commitcontent->message[x]));
		printf("\n");
	}
}

static void
log_print_commit(struct commitcontent *commitcontent)
{
	const char *name = commitcontent->author_name;
	const char *email = commitcontent->author_email;
	char datestr[64];

	/* git's colour for the commit line is yellow, reset with \e[m */
	printf("%scommit %s%s\n", color ? "\033[33m" : "",
	    commitcontent->commitsha, color ? "\033[m" : "");

	if (commitcontent->numparent > 1) {
		printf("Merge:");
		for (int x = 0; x < commitcontent->numparent; x++)
			printf(" %.*s", log_abbrev_len(commitcontent->parent[x]),
			    commitcontent->parent[x]);
		printf("\n");
	}

	if (name == NULL)
		name = "";
	if (email == NULL)
		email = "";
	log_map_author(&name, &email);
	printf("Author: %s <%s>\n", name, email);

	log_format_date(commitcontent->author_time, commitcontent->author_tz,
	    datestr, sizeof(datestr));
	printf("Date:   %s\n", datestr);

	log_print_message(commitcontent);
}

/* Returns true if str starts with a 40-character hexadecimal object name */
static bool
log_is_sha(const char *str)
{
	return (strspn(str, "0123456789abcdef") >= HASH_SIZE);
}

/*
 * Reads a small file such as HEAD or a loose ref into buf, NUL-terminated
 * with the trailing newline removed. Returns false if it cannot be read.
 */
static bool
log_read_line(const char *path, char *buf, size_t bufsize)
{
	ssize_t r;
	int fd;

	fd = open(path, O_RDONLY);
	if (fd == -1)
		return (false);
	r = read(fd, buf, bufsize - 1);
	close(fd);
	if (r < 0)
		return (false);
	buf[r] = '\0';
	buf[strcspn(buf, "\r\n")] = '\0';
	return (true);
}

/* Looks ref up in packed-refs, used when there is no loose ref file */
static bool
log_packed_ref(const char *ref, char *sha)
{
	char path[PATH_MAX];
	char line[PATH_MAX + HASH_SIZE + 2];
	size_t reflen = strlen(ref);
	FILE *fp;
	bool found = false;

	snprintf(path, sizeof(path), "%s/packed-refs", dotgitpath);
	fp = fopen(path, "r");
	if (fp == NULL)
		return (false);
	/* Lines are "<sha> <ref>"; '#' starts a comment, '^' a peeled tag */
	while (fgets(line, sizeof(line), fp) != NULL) {
		line[strcspn(line, "\r\n")] = '\0';
		if (!log_is_sha(line) || line[HASH_SIZE] != ' ')
			continue;
		if (strlen(line + HASH_SIZE + 1) == reflen &&
		    strcmp(line + HASH_SIZE + 1, ref) == 0) {
			memcpy(sha, line, HASH_SIZE);
			sha[HASH_SIZE] = '\0';
			found = true;
			break;
		}
	}
	fclose(fp);
	return (found);
}

void
log_get_start_sha(struct logarg *logarg)
{
	char headfile[PATH_MAX];
	char refpath[PATH_MAX];
	char head[PATH_MAX];
	char value[PATH_MAX];
	const char *ref;

	snprintf(headfile, sizeof(headfile), "%s/HEAD", dotgitpath);
	if (!log_read_line(headfile, head, sizeof(head))) {
		fprintf(stderr, "Error, no HEAD file found. This may not be a git directory\n");
		exit(128);
	}

	/* Detached HEAD holds the commit itself */
	if (strncmp(head, "ref: ", 5) != 0) {
		if (!log_is_sha(head)) {
			fprintf(stderr, "fatal: HEAD is not a valid commit\n");
			exit(128);
		}
		strlcpy(logarg->sha, head, HASH_SIZE + 1);
		return;
	}

	/* Symbolic ref: try the loose ref file, then packed-refs */
	ref = head + 5;
	snprintf(refpath, sizeof(refpath), "%s/%s", dotgitpath, ref);
	if (log_read_line(refpath, value, sizeof(value)) && log_is_sha(value)) {
		strlcpy(logarg->sha, value, HASH_SIZE + 1);
		return;
	}
	if (log_packed_ref(ref, logarg->sha))
		return;

	fprintf(stderr, "fatal: your current branch '%s' does not have any "
	    "commits yet\n", strncmp(ref, "refs/heads/", 11) == 0 ?
	    ref + 11 : ref);
	exit(128);
}

/*
 * The walk. Like git log without other options: start at HEAD, always show
 * the queued commit with the newest committer date, and queue each parent
 * the first time it is seen. Commits with equal dates keep queue order.
 */
struct log_commit {
	char			 sha[HASH_SIZE + 1];
	time_t			 date;		/* Committer date */
	struct commitcontent	 cc;
	TAILQ_ENTRY(log_commit)	 link;
};
TAILQ_HEAD(log_queue, log_commit);

struct log_seen {
	RB_ENTRY(log_seen)	 entry;
	char			 sha[HASH_SIZE + 1];
};

static int
log_seen_cmp(struct log_seen *a, struct log_seen *b)
{
	return (strcmp(a->sha, b->sha));
}

RB_HEAD(log_seen_tree, log_seen);
RB_GENERATE_STATIC(log_seen_tree, log_seen, entry, log_seen_cmp);

static struct log_seen_tree seen = RB_INITIALIZER(&seen);

/* Returns true the first time sha is passed */
static bool
log_mark_seen(const char *sha)
{
	struct log_seen *s;

	s = malloc(sizeof(*s));
	if (s == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	strlcpy(s->sha, sha, sizeof(s->sha));
	if (RB_INSERT(log_seen_tree, &seen, s) != NULL) {
		free(s);
		return (false);
	}
	return (true);
}

/* Reads and parses a commit, loose or packed */
static struct log_commit *
log_load_commit(const char *sha)
{
	struct decompressed_object dobj = { NULL, 0, 0 };
	struct log_commit *lc;
	int hdr_offset = 0;

	lc = calloc(1, sizeof(*lc));
	if (lc == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	strlcpy(lc->sha, sha, sizeof(lc->sha));

	if (loose_content_handler(lc->sha, buffer_cb, &dobj))
		pack_content_handler(lc->sha, pack_buffer_cb, &dobj);
	else {
		/* A loose object starts with its "commit <size>\0" header */
		struct loosearg loosearg;

		hdr_offset = loose_get_headers(dobj.data, dobj.size, &loosearg);
		if (loosearg.type != OBJ_COMMIT) {
			fprintf(stderr, "fatal: object %s is not a commit\n", sha);
			exit(128);
		}
	}

	parse_commitcontent(&lc->cc, (char *)dobj.data + hdr_offset,
	    dobj.size - hdr_offset);
	lc->cc.commitsha = lc->sha;
	lc->date = lc->cc.committer_time;
	free(dobj.data);

	return (lc);
}

static void
log_insert_by_date(struct log_queue *queue, struct log_commit *lc)
{
	struct log_commit *p;

	/* After every commit that is as new or newer, as git does */
	TAILQ_FOREACH(p, queue, link) {
		if (p->date < lc->date) {
			TAILQ_INSERT_BEFORE(p, lc, link);
			return;
		}
	}
	TAILQ_INSERT_TAIL(queue, lc, link);
}

void
log_display_commits()
{
	struct log_queue queue = TAILQ_HEAD_INITIALIZER(queue);
	struct log_commit *lc;
	struct logarg logarg;
	long shown = 0;

	bzero(&logarg, sizeof(struct logarg));
	log_get_start_sha(&logarg);

	/* For tab expansion of UTF-8 messages */
	setlocale(LC_CTYPE, "C.UTF-8");
	log_read_mailmap();
	log_load_object_names();

	log_mark_seen(logarg.sha);
	log_insert_by_date(&queue, log_load_commit(logarg.sha));

	while (!TAILQ_EMPTY(&queue) && (limit < 0 || shown < limit)) {
		lc = TAILQ_FIRST(&queue);
		TAILQ_REMOVE(&queue, lc, link);

		for (int x = 0; x < lc->cc.numparent; x++) {
			if (log_mark_seen(lc->cc.parent[x]))
				log_insert_by_date(&queue,
				    log_load_commit(lc->cc.parent[x]));
		}

		/* Commits are separated by an empty line */
		if (shown > 0)
			printf("\n");
		log_print_commit(&lc->cc);
		shown++;

		free_commitcontent(&lc->cc);
		free(lc);
	}
	fflush(stdout);
	exit(0);
}

/* Parses the argument of -n / --max-count */
static long
log_parse_count(const char *arg)
{
	char *end;
	long n;

	errno = 0;
	n = strtol(arg, &end, 10);
	if (errno != 0 || end == arg || *end != '\0') {
		fprintf(stderr, "fatal: '%s': not an integer\n", arg);
		exit(128);
	}
	return (n);
}

int
log_main(int argc, char *argv[])
{
	int ret = 0;
	int ch, i, j;
	const char *term;

	argc--; argv++;

	/* git's default colour is "auto": only on a terminal, never for dumb */
	term = getenv("TERM");
	color = isatty(STDOUT_FILENO) && !(term && strcmp(term, "dumb") == 0);

	/*
	 * "-<n>" (e.g. -3) is a count, which getopt_long(3) cannot express:
	 * take those out first. Stop at "--".
	 */
	for (i = j = 1; i < argc; i++) {
		if (strcmp(argv[i], "--") == 0) {
			while (i < argc)
				argv[j++] = argv[i++];
			break;
		}
		if (argv[i][0] == '-' && argv[i][1] != '\0' &&
		    strspn(argv[i] + 1, "0123456789") == strlen(argv[i] + 1)) {
			limit = log_parse_count(argv[i] + 1);
			continue;
		}
		argv[j++] = argv[i];
	}
	argc = j;
	argv[argc] = NULL;

	while((ch = getopt_long(argc, argv, "n:", long_options, NULL)) != -1) {
		switch(ch) {
		case 'n':
			limit = log_parse_count(optarg);
			break;
		case 'c':
			parse_color_opt(optarg);
			break;
		case OPT_NO_COLOR:
			color = false;
			break;
		default:
			printf("Currently not implemented\n");
			return (EXIT_INVALID_COMMAND);
		}
	}

	/* Only HEAD is supported: say so rather than show the wrong commits */
	if (optind < argc) {
		fprintf(stderr, "ogit log: revision and path arguments are "
		    "currently not implemented\n");
		return (EXIT_INVALID_COMMAND);
	}

	if (git_repository_path() != 0) {
		fprintf(stderr, "fatal: not a git repository (or any of the parent directories): .git\n");
		exit(128);
	}
	config_parser();

	log_display_commits();

	return (ret);
}
