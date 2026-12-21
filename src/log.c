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
#include "pager.h"

/* -n <n>, --max-count=<n> or -<n>. Negative means no limit, as in git */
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
	fprintf(stderr, "usage: ogit log [<options>] [<revision-range>] [[--] <path>...]\n");
	fprintf(stderr, "   or: ogit show [<options>] <object>...\n\n");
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

struct log_alias {
	char	*match_name;
	char	*match_email;
	char	*name;
	char	*email;
	size_t	 line;		/* Its place in the file */
};

/* Sorted by match_email, then match_name, one record for each */
static struct log_alias *aliases;
static size_t naliases;


static char *
log_trimdup(const char *str, size_t len)
{
	char *out;

	while (len > 0 && isspace((unsigned char)*str)) {
		str++;
		len--;
	}
	while (len > 0 && isspace((unsigned char)str[len - 1]))
		len--;
	if (len == 0)
		return (NULL);
	if ((out = strndup(str, len)) == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	return (out);
}

/* Copy len bytes of str as a string */
static char *
log_strndup(const char *str, size_t len)
{
	char *out;

	if ((out = strndup(str, len)) == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	return (out);
}

/*
 * Split up to two "[name] <email>" identities off a mailmap line. Only the
 * second, as found in commits, may have an empty email. Return how many.
 */
static int
log_mailmap_idents(const char *text, char *names[2], char *emails[2])
{
	const char *lt, *gt;
	int n;

	for (n = 0; n < 2; n++) {
		if ((lt = strchr(text, '<')) == NULL ||
		    (gt = strchr(lt + 1, '>')) == NULL ||
		    (n == 0 && gt == lt + 1))
			break;
		names[n] = log_trimdup(text, lt - text);
		emails[n] = log_strndup(lt + 1, gt - lt - 1);
		text = gt + 1;
	}
	return (n);
}

/* Order by email, then name with no name first, ignoring case */
static int
log_alias_cmp(const void *first, const void *second)
{
	const struct log_alias *left = first, *right = second;
	int cmp;

	if ((cmp = strcasecmp(left->match_email, right->match_email)) != 0)
		return (cmp);
	if (left->match_name == NULL || right->match_name == NULL)
		return ((left->match_name != NULL) -
		    (right->match_name != NULL));
	return (strcasecmp(left->match_name, right->match_name));
}

/* The same, keeping lines for one identity in file order */
static int
log_alias_line_cmp(const void *first, const void *second)
{
	const struct log_alias *left = first, *right = second;
	int cmp;

	if ((cmp = log_alias_cmp(first, second)) != 0)
		return (cmp);
	return ((left->line > right->line) - (left->line < right->line));
}

/* Replace *field with value if there is one, else free value */
static void
log_alias_take(char **field, char *value)
{
	if (value == NULL)
		return;
	free(*field);
	*field = value;
}

/*
 * Sort the lines and fold those for one identity into one record, a later
 * line's name or email replacing an earlier one's
 */
static void
log_mailmap_index(void)
{
	struct log_alias *out = aliases, *alias;
	size_t nkept = 0;

	qsort(aliases, naliases, sizeof(*aliases), log_alias_line_cmp);
	for (size_t i = 0; i < naliases; i++) {
		alias = &aliases[i];
		if (nkept > 0 && log_alias_cmp(&out[nkept - 1], alias) == 0) {
			log_alias_take(&out[nkept - 1].name, alias->name);
			log_alias_take(&out[nkept - 1].email, alias->email);
			free(alias->match_name);
			free(alias->match_email);
		} else
			out[nkept++] = *alias;
	}
	naliases = nkept;
}

/* Reads the .mailmap at the top of the work tree, if there is one */
static void
log_read_mailmap(void)
{
	char path[PATH_MAX], *names[2], *emails[2], *line = NULL;
	size_t linecap = 0, len, cap = 0, lineno = 0;
	struct log_alias *alias;
	FILE *fp;
	int nidents;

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
	while (getline(&line, &linecap, fp) != -1) {
		lineno++;
		line[strcspn(line, "\r\n")] = '\0';
		if (line[0] == '#')
			continue;
		if ((nidents = log_mailmap_idents(line, names, emails)) == 0)
			continue;
		if (naliases == cap) {
			cap = cap > 0 ? cap * 2 : 64;
			aliases = reallocarray(aliases, cap, sizeof(*aliases));
			if (aliases == NULL) {
				fprintf(stderr, "Unable to allocate memory\n");
				exit(ENOMEM);
			}
		}
		alias = &aliases[naliases++];
		alias->line = lineno;
		if (nidents == 1) {
			/* "Name <email>": that email's commits get the name */
			alias->match_name = NULL;
			alias->match_email = emails[0];
			alias->name = names[0];
			alias->email = NULL;
		} else {
			alias->match_name = names[1];
			alias->match_email = emails[1];
			alias->name = names[0];
			alias->email = emails[0];
		}
	}
	fclose(fp);
	free(line);
	log_mailmap_index();
}

/* The record for name, or for any name if NULL, with email */
static const struct log_alias *
log_mailmap_find(const char *name, const char *email)
{
	struct log_alias key;

	key.match_name = (char *)name;
	key.match_email = (char *)email;
	return (bsearch(&key, aliases, naliases, sizeof(*aliases),
	    log_alias_cmp));
}

/*
 * Map *name and *email through the mailmap: a record for both first, else
 * one for the email alone. Do not free the results.
 */
static void
log_map_author(const char **name, const char **email)
{
	const struct log_alias *alias;

	if (naliases == 0)
		return;
	if ((alias = log_mailmap_find(*name, *email)) == NULL &&
	    (alias = log_mailmap_find(NULL, *email)) == NULL)
		return;
	if (alias->email != NULL)
		*email = alias->email;
	if (alias->name != NULL)
		*name = alias->name;
}

/* Abbreviated names, lengthened until unique, at least 7 like git */
static unsigned char *packed_shas;	/* Sorted, 20 bytes each */
static size_t npacked_shas;
static int abbrev_min = 7;

static int
log_sha_cmp(const void *first, const void *second)
{
	return (memcmp(first, second, HASH_BIN_SIZE));
}

static void
log_load_object_names(void)
{
	char packdir[PATH_MAX], path[PATH_MAX];
	struct dirent *de;
	unsigned long count = 0;
	uint32_t fan[256];
	int msb, len;
	DIR *dirp;

	snprintf(packdir, sizeof(packdir), "%s/objects/pack", dotgitpath);
	dirp = opendir(packdir);
	if (dirp == NULL)
		return;
	while ((de = readdir(dirp)) != NULL) {
		const char *ext = strrchr(de->d_name, '.');
		uint32_t nobjects;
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
		nobjects = ntohl(fan[255]);
		packed_shas = realloc(packed_shas, (npacked_shas + nobjects) * HASH_BIN_SIZE);
		if (packed_shas == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			exit(ENOMEM);
		}
		if (fread(packed_shas + (npacked_shas * HASH_BIN_SIZE),
		    HASH_BIN_SIZE, nobjects, fp) == nobjects) {
			npacked_shas += nobjects;
			count += nobjects;
		}
		fclose(fp);
	}
	closedir(dirp);
	qsort(packed_shas, npacked_shas, HASH_BIN_SIZE, log_sha_cmp);

	/* git: about 2^len objects expect a collision at 2^(len/2) */
	for (msb = -1; count; count >>= 1)
		msb++;
	len = (msb + 1 + 1) / 2;
	abbrev_min = len < 7 ? 7 : len;
}

/* Number of leading hexadecimal digits two names have in common */
static int
log_common_hex(const unsigned char *left, const unsigned char *right)
{
	int i;

	for (i = 0; i < HASH_BIN_SIZE && left[i] == right[i]; i++)
		;
	if (i == HASH_BIN_SIZE)
		return (40);
	return ((i * 2) + ((left[i] >> 4) == (right[i] >> 4) ? 1 : 0));
}

static int
log_abbrev_len(const char *sha)
{
	char dir[PATH_MAX];
	unsigned char bin[HASH_BIN_SIZE];
	struct dirent *de;
	size_t lo = 0, hi = npacked_shas;
	int common = 0, c;
	DIR *dirp;

	sha_str_to_bin_network((char *)sha, bin);

	/* Neighbors in the sorted list share the longest prefixes */
	while (lo < hi) {
		size_t mid = (lo + hi) / 2;

		if (memcmp(packed_shas + (mid * HASH_BIN_SIZE), bin,
		    HASH_BIN_SIZE) < 0)
			lo = mid + 1;
		else
			hi = mid;
	}
	for (size_t i = lo; i > 0; i--) {
		if (memcmp(packed_shas + ((i - 1) * HASH_BIN_SIZE), bin,
		    HASH_BIN_SIZE) != 0) {
			common = log_common_hex(packed_shas +
			    ((i - 1) * HASH_BIN_SIZE), bin);
			break;
		}
	}
	for (size_t i = lo; i < npacked_shas; i++) {
		if (memcmp(packed_shas + (i * HASH_BIN_SIZE), bin,
		    HASH_BIN_SIZE) != 0) {
			c = log_common_hex(packed_shas + (i * HASH_BIN_SIZE),
			    bin);
			if (c > common)
				common = c;
			break;
		}
	}

	/* Loose objects: objects/xx/<38 hex digits> */
	snprintf(dir, sizeof(dir), "%s/objects/%.2s", dotgitpath, sha);
	dirp = opendir(dir);
	if (dirp != NULL) {
		while ((de = readdir(dirp)) != NULL) {
			if (strlen(de->d_name) != HASH_SIZE - 2 ||
			    strcmp(de->d_name, sha + 2) == 0)
				continue;
			for (c = 0; c < HASH_SIZE - 2 &&
			    de->d_name[c] == sha[c + 2]; c++)
				;
			if (c + 2 > common)
				common = c + 2;
		}
		closedir(dirp);
	}

	c = common + 1;
	if (c < abbrev_min)
		c = abbrev_min;
	return (c > HASH_SIZE ? HASH_SIZE : c);
}

/* Date in git's default format, in the author's time zone */
static void
log_format_date(time_t when, const char *tz, char *buf, size_t bufsize)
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
	off = ((labs(tzval) / 100) * 3600) + ((labs(tzval) % 100) * 60);
	local = when + (tzval < 0 ? -off : off);
	gmtime_r(&local, &tm);

	snprintf(buf, bufsize, "%s %s %d %02d:%02d:%02d %d %c%04ld",
	    wday[tm.tm_wday], mon[tm.tm_mon], tm.tm_mday, tm.tm_hour,
	    tm.tm_min, tm.tm_sec, tm.tm_year + 1900,
	    tzval < 0 ? '-' : '+', labs(tzval));
}

/* Display width of UTF-8 text, or -1 if invalid or with control characters */
static int
log_utf8_width(const char *str, size_t len)
{
	mbstate_t mbs;
	int width = 0, charwidth;
	wchar_t wc;
	size_t seqlen;

	memset(&mbs, 0, sizeof(mbs));
	while (len > 0) {
		seqlen = mbrtowc(&wc, str, len, &mbs);
		if (seqlen == (size_t)-1 || seqlen == (size_t)-2 || seqlen == 0)
			return (-1);
		charwidth = wcwidth(wc);
		if (charwidth < 0)
			return (-1);
		width += charwidth;
		str += seqlen;
		len -= seqlen;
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
log_rtrim_len(const char *str)
{
	size_t len = strlen(str);

	while (len > 0 && isspace((unsigned char)str[len - 1]))
		len--;
	return (len);
}

/* Prints the message as git log does, indented by 4 spaces */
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

	/* git's color for the commit line is yellow, reset with \e[m */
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

/* Reads a small file such as HEAD into buf, without its newline */
static bool
log_read_line(const char *path, char *buf, size_t bufsize)
{
	ssize_t nread;
	int fd;

	fd = open(path, O_RDONLY);
	if (fd == -1)
		return (false);
	nread = read(fd, buf, bufsize - 1);
	close(fd);
	if (nread < 0)
		return (false);
	buf[nread] = '\0';
	buf[strcspn(buf, "\r\n")] = '\0';
	return (true);
}

/* Looks ref up in packed-refs, used when there is no loose ref file */
static bool
log_packed_ref(const char *ref, char *sha)
{
	char path[PATH_MAX];
	char *line = NULL;
	size_t linecap = 0;
	size_t reflen = strlen(ref);
	FILE *fp;
	bool found = false;

	snprintf(path, sizeof(path), "%s/packed-refs", dotgitpath);
	fp = fopen(path, "r");
	if (fp == NULL)
		return (false);
	/* Lines are "<sha> <ref>", '#' starts a comment and '^' a peeled tag */
	while (getline(&line, &linecap, fp) != -1) {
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
	free(line);
	return (found);
}

static void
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

/* Commit queue: newest committer date first, as git log walks */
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
log_seen_cmp(struct log_seen *left, struct log_seen *right)
{
	return (strcmp(left->sha, right->sha));
}

RB_HEAD(log_seen_tree, log_seen);
RB_GENERATE_STATIC(log_seen_tree, log_seen, entry, log_seen_cmp);

static struct log_seen_tree seen = RB_INITIALIZER(&seen);

/* Returns true the first time sha is passed */
static bool
log_mark_seen(const char *sha)
{
	struct log_seen *node;

	node = malloc(sizeof(*node));
	if (node == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	strlcpy(node->sha, sha, sizeof(node->sha));
	if (RB_INSERT(log_seen_tree, &seen, node) != NULL) {
		free(node);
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

	/* Packs first, as in CONTENT_HANDLER */
	if (pack_object_exists(lc->sha) ||
	    loose_content_handler(lc->sha, buffer_cb, &dobj))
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

static void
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
	long count;

	errno = 0;
	count = strtol(arg, &end, 10);
	if (errno != 0 || end == arg || *end != '\0') {
		fprintf(stderr, "fatal: '%s': not an integer\n", arg);
		exit(128);
	}
	return (count);
}

int
log_main(int argc, char *argv[])
{
	int ret = 0;
	int ch, i, j;
	const char *term;

	argc--; argv++;

	/* git's default color is "auto": only on a terminal, never for dumb */
	term = getenv("TERM");
	color = isatty(STDOUT_FILENO) && !(term && strcmp(term, "dumb") == 0);

	/* Take out "-<n>" counts, which getopt_long(3) cannot parse */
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

	pager_start();
	log_display_commits();

	return (ret);
}
